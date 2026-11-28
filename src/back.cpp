//===----------------------------------------------------------------------===//
// back.cpp - Linear-scan register allocation and x86-64 (GAS) emission.
//===----------------------------------------------------------------------===//

#include "smlc/back.hpp"

#include <algorithm>
#include <iomanip>
#include <set>
#include <sstream>

namespace smlc {

namespace {

// Allocatable GPR pool (9 registers). rax/rdx/rcx/r10/r11 are reserved as
// scratch, rbp/rsp are frame/stack pointers.
const char* kGpr[] = {"rdi", "rsi", "r8", "r9", "rbx", "r12", "r13", "r14", "r15"};
constexpr int kNumGpr = 9;
// Caller-saved entries in the pool are indices 0..3 (rdi, rsi, r8, r9).
constexpr int kNumGprCallerSaved = 4;
// Allocatable SSE pool (14 registers); xmm14/xmm15 are reserved as scratch.
const char* kSse[] = {"xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
                      "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13"};
constexpr int kNumSse = 14;
const char* kAbiGpr[] = {"rdi", "rsi", "rdx", "rcx", "r8", "r9"};

std::string abiGpr(int i) { return i < 6 ? kAbiGpr[i] : std::string(); }
std::string abiSse(int i) { return "xmm" + std::to_string(i); }
bool isCallerSaved(RegClass c, int reg) {
  if (reg < 0) return false;
  if (c == RegClass::SSE) return true;  // SysV has no callee-saved XMM regs
  return reg < kNumGprCallerSaved;
}

std::string hexBits(double v) {
  uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  std::ostringstream os;
  os << "0x" << std::hex << std::setw(16) << std::setfill('0') << bits;
  return os.str();
}

}  // namespace

RegClass regClassOf(const Type* ty) {
  return (ty && ty->kind == TK::F64) ? RegClass::SSE : RegClass::GPR;
}

//===----------------------------------------------------------------------===//
// Register allocation
//===----------------------------------------------------------------------===//

RegAllocResult allocateRegisters(Function& fn) {
  RegAllocResult ra;
  fn.rebuildCFG();
  fn.rebuildUses();
  fn.linearize();
  uint32_t maxOrder = 0;
  for (BasicBlock* bb : fn.blocks)
    for (Inst* i : bb->insts) maxOrder = std::max(maxOrder, i->order + 1);

  // Values participating in phis are pinned to distinct home slots. This makes
  // the out-of-SSA parallel copies trivially safe (no register-location cycles).
  std::unordered_set<Value*> pinned;
  for (BasicBlock* bb : fn.blocks)
    for (Inst* i : bb->insts)
      if (i->op == Op::Phi) {
        pinned.insert(i);
        for (Value* a : i->args)
          if (a->vk == VK::Inst || a->vk == VK::Arg) pinned.insert(a);
      }

  // Collect values that need a home slot: function arguments plus every
  // instruction with a result (except frame Slot instructions, whose address
  // is a compile-time constant).
  std::vector<Value*> homeValues;
  for (Argument* a : fn.args) homeValues.push_back(a);
  for (BasicBlock* bb : fn.blocks)
    for (Inst* i : bb->insts)
      if (i->op != Op::Slot && i->ty && !i->ty->isVoid()) homeValues.push_back(i);

  // `off` counts bytes below rbp. The prologue already consumes 8 bytes for
  // the saved rbp plus 40 bytes for the five pushed callee-saved GPRs
  // (rbx, r12..r15). Locals MUST start below that 40-byte save region: with
  // the old `off = 0` layout the first five home slots aliased the saved
  // registers, so every function returned with a corrupted rbx (F1).
  constexpr uint32_t kSaveArea = 40u;
  uint32_t off = kSaveArea;
  for (Value* v : homeValues) {
    off += 8;
    ra.home[v] = off;  // stored below rbp as -off
  }
  for (BasicBlock* bb : fn.blocks)
    for (Inst* i : bb->insts)
      if (i->op == Op::Slot) {
        off += uint32_t(std::max<int64_t>(8, i->imm));
        ra.slotOffset[i] = -int64_t(off);
      }

  // Recompute call arity from the IR instead of trusting Function::maxCallArgs.
  // The inliner clones Call instructions directly through Region::make and
  // never updates that bookkeeping field (F16); under-sizing the temp area
  // would overflow the frame once the frame layout is otherwise correct.
  uint32_t maxCallArgs = 1;
  uint32_t maxStackArgs = 0;
  for (BasicBlock* bb : fn.blocks) {
    for (Inst* i : bb->insts) {
      if (i->op != Op::Call) continue;
      maxCallArgs = std::max<uint32_t>(maxCallArgs, uint32_t(i->args.size()));
      uint32_t gi = 0, si = 0, st = 0;
      for (Value* a : i->args) {
        if (regClassOf(a->ty) == RegClass::SSE) {
          if (si < 8) ++si;
          else ++st;
        } else {
          if (gi < 6) ++gi;
          else ++st;
        }
      }
      maxStackArgs = std::max(maxStackArgs, st);
    }
  }
  ra.maxCallArgs = maxCallArgs;
  ra.maxStackArgs = maxStackArgs;

  ra.argTempBase = off;
  off += 8u * maxCallArgs;

  // SysV places stack-passed arguments at [rsp+0], [rsp+8], ... at the call
  // site, i.e. at the very bottom of the frame. Reserve that region below all
  // staged temps so the two areas never alias (F2). rsp = rbp - aligned must
  // be 16-byte aligned; since the pushes consumed 40 bytes (40 % 16 == 8),
  // frameSize = aligned - 40 restores that invariant.
  const uint32_t outgoingBytes = 8u * maxStackArgs;
  const uint32_t aligned = ((off + outgoingBytes + 15u) / 16u) * 16u;
  ra.frameSize = aligned - kSaveArea;

  // Build live intervals. A single conservative [start, end] range is used;
  // phi-related values are pinned, so loop-carried ranges never need holes.
  std::unordered_map<Value*, uint32_t> lastUse;
  for (BasicBlock* bb : fn.blocks)
    for (Inst* i : bb->insts)
      for (Value* a : i->args)
        if (a) lastUse[a] = std::max(lastUse[a], i->order);

  std::vector<LiveInterval> intervals;
  for (BasicBlock* bb : fn.blocks) {
    for (Inst* i : bb->insts) {
      if (i->op == Op::Slot || i->ty->isVoid() || pinned.count(i)) continue;
      LiveInterval iv;
      iv.value = i;
      iv.start = i->order;
      iv.end = std::max(i->order + 1, lastUse.count(i) ? lastUse[i] : i->order + 1);
      if (iv.end < iv.start) iv.end = maxOrder;
      iv.cls = regClassOf(i->ty);
      iv.home = ra.home[i];
      intervals.push_back(iv);
    }
  }

  auto scan = [&](RegClass cls, int count) {
    std::vector<LiveInterval*> list;
    for (LiveInterval& iv : intervals)
      if (iv.cls == cls) list.push_back(&iv);
    std::sort(list.begin(), list.end(), [](const LiveInterval* a, const LiveInterval* b) {
      return a->start < b->start;
    });
    std::vector<LiveInterval*> active;
    std::set<int> freeRegs;
    for (int r = 0; r < count; ++r) freeRegs.insert(r);
    for (LiveInterval* iv : list) {
      for (auto it = active.begin(); it != active.end();) {
        if ((*it)->end <= iv->start) {
          freeRegs.insert((*it)->reg);
          it = active.erase(it);
        } else {
          ++it;
        }
      }
      if (freeRegs.empty()) {
        auto victim = std::max_element(
            active.begin(), active.end(),
            [](const LiveInterval* a, const LiveInterval* b) {
              return a->end < b->end;
            });
        if (victim != active.end() && (*victim)->end > iv->end) {
          iv->reg = (*victim)->reg;
          (*victim)->reg = -1;
          (*victim)->spilled = true;
          active.erase(victim);
          active.push_back(iv);
          iv->spilled = false;
        } else {
          iv->reg = -1;
          iv->spilled = true;
        }
      } else {
        iv->reg = *freeRegs.begin();
        freeRegs.erase(freeRegs.begin());
        iv->spilled = false;
        active.push_back(iv);
      }
    }
  };
  scan(RegClass::GPR, kNumGpr);
  scan(RegClass::SSE, kNumSse);

  for (const LiveInterval& iv : intervals) {
    ra.phys[iv.value] = iv.reg;
    if (iv.reg < 0) ++ra.spills;
  }
  for (Value* v : pinned)
    if (!ra.phys.count(v) && v->vk == VK::Inst) ra.phys[v] = -1;
  for (Argument* a : fn.args) ra.phys[a] = -1;
  // Pinned homes are counted as spills for reporting purposes.
  ra.spills += uint32_t(pinned.size() + fn.args.size());
  ra.intervals = std::move(intervals);
  return ra;
}

//===----------------------------------------------------------------------===//
// Emitter
//===----------------------------------------------------------------------===//

namespace {

class Emitter {
 public:
  Emitter(Module& m, std::ostringstream& os, CodegenStats& stats,
          const std::unordered_map<const Value*, std::string>& fpLabels)
      : m_(m), os_(os), stats_(stats), fpLabels_(fpLabels) {}

  void emitFunction(Function& fn, uint32_t fnIndex) {
    ra_ = allocateRegisters(fn);
    fn_ = &fn;
    fnIndex_ = fnIndex;
    intervalOf_.clear();
    for (const LiveInterval& iv : ra_.intervals) intervalOf_[iv.value] = &iv;
    ++stats_.functions;
    stats_.spills += ra_.spills;
    stats_.frameBytes = std::max(stats_.frameBytes, ra_.frameSize);

    os_ << "\n# ---- function " << fn.linkageName << " ----\n";
    if (fn.exported) os_ << ".globl " << fn.linkageName << "\n";
    os_ << ".type " << fn.linkageName << ", @function\n";
    os_ << fn.linkageName << ":\n";
    emitPrologue();
    for (BasicBlock* bb : fn.blocks) emitBlock(bb);
    os_ << ".size " << fn.linkageName << ", .-" << fn.linkageName << "\n";
  }

 private:
  void line(const std::string& s) { os_ << "  " << s << "\n"; }
  std::string offStr(Value* v) {
    auto it = ra_.home.find(v);
    const uint32_t o = it == ra_.home.end() ? 8u : it->second;
    return "[rbp-" + std::to_string(o) + "]";
  }
  std::string regOf(Value* v, RegClass cls) {
    auto it = ra_.phys.find(v);
    if (it == ra_.phys.end() || it->second < 0) return {};
    const int r = it->second;
    if (cls == RegClass::SSE) {
      if (r >= kNumSse) return {};
      return kSse[r];
    }
    if (r >= kNumGpr) return {};
    return kGpr[r];
  }
  std::string label(BasicBlock* bb) {
    return ".LBB_" + std::to_string(fnIndex_) + "_" + std::to_string(bb->id);
  }
  std::string uniqueLabel(const char* tag) {
    return ".L" + std::string(tag) + "_" + std::to_string(fnIndex_) + "_" +
           std::to_string(labelCounter_++);
  }

  /// Materialise a virtual value into a physical operand string. Constants,
  /// globals, frame slots and spilled values are loaded into the caller-chosen
  /// scratch register; register-resident values are returned directly.
  std::string prep(Value* v, RegClass cls, const std::string& scratch,
                   uint32_t /*order*/) {
    if (!v) {
      line((cls == RegClass::SSE ? "xorpd " : "xor ") + scratch + ", " + scratch);
      return scratch;
    }
    if (v->isConstant()) {
      if (v->isUndef) {
        line((cls == RegClass::SSE ? "xorpd " : "xor ") + scratch + ", " + scratch);
        return scratch;
      }
      if (cls == RegClass::SSE) {
        auto it = fpLabels_.find(v);
        const std::string lbl = it == fpLabels_.end() ? ".LCPI_0" : it->second;
        line("movsd " + scratch + ", QWORD PTR [rip+" + lbl + "]");
      } else {
        if (v->ival > 2147483647 || v->ival < -2147483648)
          line("movabs " + scratch + ", " + std::to_string(v->ival));
        else
          line("mov " + scratch + ", " + std::to_string(v->ival));
      }
      return scratch;
    }
    if (v->vk == VK::Global) {
      line("lea " + scratch + ", [rip+" + v->symbol + "]");
      return scratch;
    }
    if (v->vk == VK::Inst && static_cast<Inst*>(v)->op == Op::Slot) {
      auto it = ra_.slotOffset.find(static_cast<Inst*>(v));
      const int64_t o = it == ra_.slotOffset.end() ? -8 : it->second;
      line("lea " + scratch + ", [rbp" + (o < 0 ? "-" + std::to_string(-o)
                                               : "+" + std::to_string(o)) + "]");
      return scratch;
    }
    const std::string r = regOf(v, cls);
    if (!r.empty()) return r;
    if (cls == RegClass::SSE)
      line("movsd " + scratch + ", QWORD PTR " + offStr(v));
    else
      line("mov " + scratch + ", QWORD PTR " + offStr(v));
    return scratch;
  }

  void writeResult(Inst* i, const std::string& src, RegClass cls) {
    if (!i->ty || i->ty->isVoid() || i->op == Op::Slot) return;
    const std::string r = regOf(i, cls);
    if (!r.empty()) {
      if (r != src) line((cls == RegClass::SSE ? "movsd " : "mov ") + r + ", " + src);
      return;
    }
    line((cls == RegClass::SSE ? "movsd QWORD PTR " : "mov QWORD PTR ") +
         offStr(i) + ", " + src);
  }

  void emitPrologue() {
    line("push rbp");
    line("mov rbp, rsp");
    line("push rbx");
    line("push r12");
    line("push r13");
    line("push r14");
    line("push r15");
    if (ra_.frameSize) line("sub rsp, " + std::to_string(ra_.frameSize));
    // Register arguments occupy rdi..r9 / xmm0..xmm7 independently. Every
    // argument that exhausts its own class gets an 8-byte stack slot, and
    // those slots are numbered in ORIGINAL argument order (SysV AMD64).
    // The first stack slot is at [rbp+16]: [rbp] is the saved rbp and
    // [rbp+8] is the return address.
    uint32_t gi = 0, si = 0, st = 0;
    for (Argument* a : fn_->args) {
      const std::string home = offStr(a);
      const std::string slot =
          "[rbp+" + std::to_string(16u + 8u * st) + "]";
      if (regClassOf(a->ty) == RegClass::SSE) {
        if (si < 8) {
          line("movsd QWORD PTR " + home + ", " + abiSse(int(si)));
          ++si;
        } else {
          line("movsd xmm14, QWORD PTR " + slot);
          line("movsd QWORD PTR " + home + ", xmm14");
          ++st;
        }
      } else {
        if (gi < 6) {
          line("mov QWORD PTR " + home + ", " + abiGpr(int(gi)));
          ++gi;
        } else {
          line("mov rax, QWORD PTR " + slot);
          line("mov QWORD PTR " + home + ", rax");
          ++st;
        }
      }
    }
  }

  void emitEpilogue() {
    if (ra_.frameSize) line("add rsp, " + std::to_string(ra_.frameSize));
    line("pop r15");
    line("pop r14");
    line("pop r13");
    line("pop r12");
    line("pop rbx");
    line("pop rbp");
    line("ret");
  }

  void emitCopy(Value* src, Inst* dstPhi) {
    const RegClass cls = regClassOf(dstPhi->ty);
    const std::string scratch = cls == RegClass::SSE ? "xmm14" : "r10";
    const std::string s = prep(src, cls, scratch, dstPhi->order);
    line((cls == RegClass::SSE ? "movsd QWORD PTR " : "mov QWORD PTR ") +
         offStr(dstPhi) + ", " + s);
    ++stats_.phiCopies;
  }

  void emitPhiCopies(BasicBlock* bb) {
    for (BasicBlock* succ : bb->succs) {
      for (Inst* i : succ->insts) {
        if (i->op != Op::Phi) break;
        for (std::size_t k = 0; k < i->phiPreds.size() && k < i->args.size(); ++k) {
          if (i->phiPreds[k] == bb) {
            emitCopy(i->args[k], i);
            break;
          }
        }
      }
    }
  }

  void emitCall(Inst* i) {
    const uint32_t c = i->order;
    std::vector<Value*> save;
    for (auto& kv : ra_.phys) {
      if (kv.second < 0) continue;
      Value* v = kv.first;
      const RegClass cls = regClassOf(v->ty);
      if (!isCallerSaved(cls, kv.second)) continue;
      auto iit = intervalOf_.find(v);
      if (iit == intervalOf_.end()) continue;
      if (iit->second->start < c && iit->second->end > c) save.push_back(v);
    }
    for (Value* v : save) {
      const RegClass cls = regClassOf(v->ty);
      const std::string r = cls == RegClass::SSE
                                ? (kvSafeSse(ra_.phys[v]))
                                : (kvSafeGpr(ra_.phys[v]));
      line((cls == RegClass::SSE ? "movsd QWORD PTR " : "mov QWORD PTR ") +
           offStr(v) + ", " + r);
    }
    // Stage every argument in dedicated frame temporaries so that writing an
    // ABI register can never clobber a still-needed argument value.
    for (std::size_t k = 0; k < i->args.size(); ++k) {
      Value* a = i->args[k];
      const RegClass cls = regClassOf(a->ty);
      const std::string scratch = cls == RegClass::SSE ? "xmm14" : "r10";
      const std::string s = prep(a, cls, scratch, c);
      const std::string tmp = "[rbp-" +
          std::to_string(ra_.argTempBase + 8u * uint32_t(k + 1)) + "]";
      line((cls == RegClass::SSE ? "movsd QWORD PTR " : "mov QWORD PTR ") +
           tmp + ", " + s);
    }
    // Every argument has already been staged into its own frame temporary,
    // which lives strictly ABOVE the reserved outgoing-argument area. We can
    // therefore materialise registers and stack slots in any order without
    // clobbering a temp. `st` is a single counter over all stack-passed args
    // in original order, shared by the GPR and SSE classes (F2/F3).
    uint32_t gi = 0, si = 0, st = 0;
    for (std::size_t k = 0; k < i->args.size(); ++k) {
      const RegClass cls = regClassOf(i->args[k]->ty);
      const std::string tmp = "[rbp-" +
          std::to_string(ra_.argTempBase + 8u * uint32_t(k + 1)) + "]";
      const std::string slot =
          "[rsp+" + std::to_string(8u * st) + "]";
      if (cls == RegClass::SSE) {
        if (si < 8) {
          line("movsd " + abiSse(int(si)) + ", QWORD PTR " + tmp);
          ++si;
        } else {
          line("movsd xmm14, QWORD PTR " + tmp);
          line("movsd QWORD PTR " + slot + ", xmm14");
          ++st;
        }
      } else {
        if (gi < 6) {
          line("mov " + abiGpr(int(gi)) + ", QWORD PTR " + tmp);
          ++gi;
        } else {
          line("mov rax, QWORD PTR " + tmp);
          line("mov QWORD PTR " + slot + ", rax");
          ++st;
        }
      }
    }
    line("call " + i->callee);
    ++stats_.calls;

    // Capture the return value before restoring caller-saved registers, since
    // xmm0 may itself be an allocated register of a live-across value.
    const RegClass rc = regClassOf(i->ty);
    const bool hasResult = i->ty && !i->ty->isVoid();
    if (hasResult && rc == RegClass::SSE) line("movsd xmm15, xmm0");

    for (Value* v : save) {
      const RegClass cls = regClassOf(v->ty);
      const std::string r = cls == RegClass::SSE ? kvSafeSse(ra_.phys[v])
                                                 : kvSafeGpr(ra_.phys[v]);
      line((cls == RegClass::SSE ? "movsd " : "mov ") + r +
           ", QWORD PTR " + offStr(v));
    }
    if (hasResult)
      writeResult(i, rc == RegClass::SSE ? "xmm15" : "rax", rc);
  }

  std::string kvSafeGpr(int r) { return r >= 0 && r < kNumGpr ? kGpr[r] : "r10"; }
  std::string kvSafeSse(int r) { return r >= 0 && r < kNumSse ? kSse[r] : "xmm14"; }

  void emitCompare(Inst* i, bool fp) {
    std::string a, b;
    if (fp) {
      a = prep(i->args[0], RegClass::SSE, "xmm14", i->order);
      b = prep(i->args[1], RegClass::SSE, "xmm15", i->order);
      line("ucomisd " + a + ", " + b);
    } else {
      a = prep(i->args[0], RegClass::GPR, "r10", i->order);
      b = prep(i->args[1], RegClass::GPR, "r11", i->order);
      line("cmp " + a + ", " + b);
    }
    const char* cc = nullptr;
    bool unorderedOr = false;
    switch (i->op) {
      case Op::ICmpEQ: case Op::FCmpEQ: cc = "sete"; break;
      case Op::ICmpNE: case Op::FCmpNE: cc = "setne"; unorderedOr = true; break;
      case Op::ICmpLT: case Op::FCmpLT: cc = fp ? "setb" : "setl"; break;
      case Op::ICmpLE: case Op::FCmpLE: cc = fp ? "setbe" : "setle"; break;
      case Op::ICmpGT: case Op::FCmpGT: cc = fp ? "seta" : "setg"; break;
      case Op::ICmpGE: case Op::FCmpGE: cc = fp ? "setae" : "setge"; break;
      default: cc = "sete"; break;
    }
    if (fp) {
      line("setp r11b");
      line(std::string(cc) + " al");
      if (unorderedOr) line("or al, r11b");
      else { line("not r11b"); line("and al, r11b"); }
    } else {
      line(std::string(cc) + " al");
    }
    line("movzx rax, al");
    writeResult(i, "rax", RegClass::GPR);
  }

  void emitSelect(Inst* i) {
    const RegClass cls = regClassOf(i->ty);
    if (cls == RegClass::GPR) {
      const std::string t = prep(i->args[1], RegClass::GPR, "r10", i->order);
      const std::string f = prep(i->args[2], RegClass::GPR, "r11", i->order);
      const std::string c = prep(i->args[0], RegClass::GPR, "rdx", i->order);
      line("mov rax, " + t);
      line("test " + c + ", " + c);
      line("cmovz rax, " + f);
      writeResult(i, "rax", RegClass::GPR);
    } else {
      const std::string t = prep(i->args[1], RegClass::SSE, "xmm14", i->order);
      const std::string f = prep(i->args[2], RegClass::SSE, "xmm15", i->order);
      const std::string c = prep(i->args[0], RegClass::GPR, "rdx", i->order);
      const std::string lf = uniqueLabel("self");
      const std::string ld = uniqueLabel("seld");
      line("movsd xmm14, " + t);
      line("test " + c + ", " + c);
      line("jz " + lf);
      line("jmp " + ld);
      os_ << lf << ":\n";
      line("movsd xmm14, " + f);
      os_ << ld << ":\n";
      writeResult(i, "xmm14", RegClass::SSE);
    }
  }

  void emitInst(Inst* i) {
    ++stats_.instructions;
    switch (i->op) {
      case Op::Undef: case Op::Slot: case Op::Phi: return;
      case Op::Load: {
        const std::string p = prep(i->args[0], RegClass::GPR, "r10", i->order);
        if (regClassOf(i->ty) == RegClass::SSE) {
          line("movsd xmm14, QWORD PTR [" + p + "]");
          writeResult(i, "xmm14", RegClass::SSE);
        } else {
          line("mov rax, QWORD PTR [" + p + "]");
          writeResult(i, "rax", RegClass::GPR);
        }
        return;
      }
      case Op::Store: {
        const std::string p = prep(i->args[0], RegClass::GPR, "r10", i->order);
        const RegClass c = regClassOf(i->args[1]->ty);
        const std::string v = prep(i->args[1], c,
                                   c == RegClass::SSE ? "xmm15" : "r11", i->order);
        line((c == RegClass::SSE ? "movsd QWORD PTR [" : "mov QWORD PTR [") +
             p + "], " + v);
        return;
      }
      case Op::GEP: {
        const std::string a = prep(i->args[0], RegClass::GPR, "r10", i->order);
        const std::string b = prep(i->args[1], RegClass::GPR, "r11", i->order);
        const std::string scaled =
            i->imm == 1 ? b : b + "*" + std::to_string(i->imm);
        line("lea rax, [" + a + "+" + scaled + "]");
        writeResult(i, "rax", RegClass::GPR);
        return;
      }
      case Op::Copy: {
        const std::string d = prep(i->args[0], RegClass::GPR, "r10", i->order);
        const std::string s = prep(i->args[1], RegClass::GPR, "r11", i->order);
        const uint32_t words = uint32_t(std::max<int64_t>(0, i->imm) / 8);
        for (uint32_t k = 0; k < words; ++k) {
          const std::string off = std::to_string(8 * k);
          line("mov rax, QWORD PTR [" + s + "+" + off + "]");
          line("mov QWORD PTR [" + d + "+" + off + "], rax");
        }
        return;
      }
      case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Rem:
      case Op::Shl: case Op::Shr: case Op::And: case Op::Or: case Op::Xor: {
        const std::string a = prep(i->args[0], RegClass::GPR, "r10", i->order);
        const std::string b = prep(i->args[1], RegClass::GPR, "r11", i->order);
        line("mov rax, " + a);
        switch (i->op) {
          case Op::Add: line("add rax, " + b); break;
          case Op::Sub: line("sub rax, " + b); break;
          case Op::Mul: line("imul rax, " + b); break;
          case Op::And: line("and rax, " + b); break;
          case Op::Or: line("or rax, " + b); break;
          case Op::Xor: line("xor rax, " + b); break;
          case Op::Div: case Op::Rem:
            line("cqo");
            line("idiv " + b);
            break;
          case Op::Shl: case Op::Shr:
            line("mov rcx, " + b);
            line(i->op == Op::Shl ? "shl rax, cl" : "sar rax, cl");
            break;
          default: break;
        }
        writeResult(i, i->op == Op::Rem ? "rdx" : "rax", RegClass::GPR);
        return;
      }
      case Op::Neg: case Op::Not: {
        const std::string a = prep(i->args[0], RegClass::GPR, "r10", i->order);
        line("mov rax, " + a);
        line(i->op == Op::Neg ? "neg rax" : "not rax");
        writeResult(i, "rax", RegClass::GPR);
        return;
      }
      case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv: {
        const std::string a = prep(i->args[0], RegClass::SSE, "xmm14", i->order);
        const std::string b = prep(i->args[1], RegClass::SSE, "xmm15", i->order);
        line("movsd xmm14, " + a);
        switch (i->op) {
          case Op::FAdd: line("addsd xmm14, " + b); break;
          case Op::FSub: line("subsd xmm14, " + b); break;
          case Op::FMul: line("mulsd xmm14, " + b); break;
          case Op::FDiv: line("divsd xmm14, " + b); break;
          default: break;
        }
        writeResult(i, "xmm14", RegClass::SSE);
        return;
      }
      case Op::FNeg: {
        const std::string a = prep(i->args[0], RegClass::SSE, "xmm15", i->order);
        line("xorpd xmm14, xmm14");
        line("subsd xmm14, " + a);
        writeResult(i, "xmm14", RegClass::SSE);
        return;
      }
      case Op::I2F: {
        const std::string a = prep(i->args[0], RegClass::GPR, "r10", i->order);
        line("cvtsi2sd xmm14, " + a);
        writeResult(i, "xmm14", RegClass::SSE);
        return;
      }
      case Op::F2I: {
        const std::string a = prep(i->args[0], RegClass::SSE, "xmm14", i->order);
        line("cvttsd2si rax, " + a);
        writeResult(i, "rax", RegClass::GPR);
        return;
      }
      case Op::ICmpEQ: case Op::ICmpNE: case Op::ICmpLT: case Op::ICmpLE:
      case Op::ICmpGT: case Op::ICmpGE:
        emitCompare(i, false);
        return;
      case Op::FCmpEQ: case Op::FCmpNE: case Op::FCmpLT: case Op::FCmpLE:
      case Op::FCmpGT: case Op::FCmpGE:
        emitCompare(i, true);
        return;
      case Op::Select: emitSelect(i); return;
      case Op::Call: emitCall(i); return;
      case Op::Br:
        line("jmp " + label(i->targets[0]));
        return;
      case Op::CondBr: {
        const std::string c = prep(i->args[0], RegClass::GPR, "r10", i->order);
        line("test " + c + ", " + c);
        line("jnz " + label(i->targets[0]));
        line("jmp " + label(i->targets[1]));
        return;
      }
      case Op::Ret: {
        if (!i->args.empty()) {
          const RegClass c = regClassOf(i->args[0]->ty);
          const std::string v = prep(i->args[0], c,
                                     c == RegClass::SSE ? "xmm14" : "r10", i->order);
          if (c == RegClass::SSE) line("movsd xmm0, " + v);
          else line("mov rax, " + v);
        }
        // SysV AMD64 returns the hidden sret pointer in rax. Generated
        // callers ignore it, but C/foreign callers are entitled to it (F18).
        if (fn_->hasSret && !fn_->args.empty())
          line("mov rax, QWORD PTR " + offStr(fn_->args[0]));
        emitEpilogue();
        return;
      }
    }
  }

  void emitBlock(BasicBlock* bb) {
    os_ << label(bb) << ":\n";
    for (std::size_t k = 0; k < bb->insts.size(); ++k) {
      Inst* i = bb->insts[k];
      if (i->isTerminator()) {
        emitPhiCopies(bb);
        emitInst(i);
      } else {
        emitInst(i);
      }
    }
  }

  Module& m_;
  std::ostringstream& os_;
  CodegenStats& stats_;
  const std::unordered_map<const Value*, std::string>& fpLabels_;
  Function* fn_ = nullptr;
  RegAllocResult ra_;
  std::unordered_map<Value*, const LiveInterval*> intervalOf_;
  uint32_t fnIndex_ = 0;
  uint32_t labelCounter_ = 0;
};

}  // namespace

//===----------------------------------------------------------------------===//
// Module-level emission
//===----------------------------------------------------------------------===//

CodegenResult emitX86_64(Module& m, CompileStats* stats) {
  (void)stats;
  CodegenResult result;
  std::ostringstream os;
  os << ".intel_syntax noprefix\n"
     << ".file \"spatial-ml-generated.s\"\n\n";

  // Floating-point constant pool.
  std::unordered_map<const Value*, std::string> fpLabels;
  std::vector<const Value*> fpConsts;
  for (Value* v : m.constPool)
    if (v->ty && v->ty->kind == TK::F64 && !v->isUndef && !v->isString) {
      fpLabels[v] = ".LCPI_" + std::to_string(fpConsts.size());
      fpConsts.push_back(v);
    }
  result.stats.floatConstants = uint32_t(fpConsts.size());

  os << ".section .rodata\n.align 8\n";
  for (std::size_t k = 0; k < fpConsts.size(); ++k)
    os << fpLabels[fpConsts[k]] << ":\n  .quad " << hexBits(fpConsts[k]->fval)
       << "\n";
  if (fpConsts.empty()) os << ".LCPI_unused:\n  .quad 0\n";

  // Data section: space descriptors, string literals, specialised Morton
  // key tables. All are private to this translation unit.
  os << "\n.section .data\n.align 8\n";
  for (Global* g : m.globals) {
    os << g->symbol << ":\n";
    if (!g->data.empty()) {
      os << "  .byte ";
      for (std::size_t k = 0; k < g->data.size(); ++k) {
        if (k) os << ", ";
        os << "0x" << std::hex << std::setw(2) << std::setfill('0')
           << (unsigned)(unsigned char)g->data[k] << std::dec;
      }
      os << "\n";
    }
    for (int64_t w : g->words) os << "  .quad " << w << "\n";
    if (g->data.empty() && g->words.empty()) os << "  .quad 0\n";
    ++result.stats.globals;
  }
  if (m.globals.empty()) os << "sml_null_global:\n  .quad 0\n";

  os << "\n.text\n";
  uint32_t idx = 0;
  for (Function* f : m.functions) {
    Emitter e(m, os, result.stats, fpLabels);
    e.emitFunction(*f, idx++);
  }
  os << "\n.section .note.GNU-stack,\"\",@progbits\n";
  result.asmText = os.str();
  return result;
}

}  // namespace smlc
