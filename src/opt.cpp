//===----------------------------------------------------------------------===//
// opt.cpp - SSA optimization passes and the pass manager.
//===----------------------------------------------------------------------===//

#include "smlc/opt.hpp"

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>

namespace smlc {

namespace {

void normalize(Module& m) {
  for (Function* f : m.functions) {
    f->rebuildCFG();
    f->rebuildUses();
    f->linearize();
  }
}

/// Re-derive phi predecessor lists from the CFG, preserving known incoming
/// values. Required after any pass that removes blocks or redirects edges.
void normalizePhis(Function& f) {
  f.rebuildCFG();
  for (BasicBlock* bb : f.blocks) {
    for (Inst* i : bb->insts) {
      if (i->op != Op::Phi) continue;
      const std::vector<BasicBlock*> oldPreds = i->phiPreds;
      const std::vector<Value*> oldArgs = i->args;
      i->phiPreds = bb->preds;
      i->args.assign(bb->preds.size(), f.module->undef(i->ty));
      for (std::size_t k = 0; k < oldPreds.size(); ++k) {
        auto it = std::find(i->phiPreds.begin(), i->phiPreds.end(), oldPreds[k]);
        if (it != i->phiPreds.end() && k < oldArgs.size())
          i->args[std::size_t(it - i->phiPreds.begin())] = oldArgs[k];
      }
    }
  }
}

bool isPureValueOp(Op op) {
  switch (op) {
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Rem:
    case Op::Neg: case Op::Shl: case Op::Shr: case Op::And: case Op::Or:
    case Op::Xor: case Op::Not:
    case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
    case Op::FNeg: case Op::I2F: case Op::F2I:
    case Op::ICmpEQ: case Op::ICmpNE: case Op::ICmpLT: case Op::ICmpLE:
    case Op::ICmpGT: case Op::ICmpGE:
    case Op::FCmpEQ: case Op::FCmpNE: case Op::FCmpLT: case Op::FCmpLE:
    case Op::FCmpGT: case Op::FCmpGE:
    case Op::Select: case Op::GEP:
      return true;
    default: return false;
  }
}

/// Hoisting a potentially trapping / rounding-sensitive operation into a
/// preheader can execute it on a zero-trip loop or on the non-loop edge of a
/// conditional preheader, introducing a fault that did not exist (F15).
bool isSafeToHoist(Op op) {
  if (!isPureValueOp(op)) return false;
  switch (op) {
    case Op::Div: case Op::Rem: case Op::FDiv:  // SIGFPE / FP exceptions
    case Op::I2F: case Op::F2I:                // rounding & NaN edge cases
    case Op::GEP: case Op::Select:             // address / control dependent
      return false;
    default:
      return true;
  }
}

bool isTrivialPhi(Inst* phi, Value*& replacement) {
  // A phi is trivial iff every operand other than a self-reference denotes
  // the same value. Constants are not privileged: a phi merging a constant
  // with a loop-carried definition must be preserved.
  replacement = nullptr;
  if (phi->args.empty()) return false;
  for (Value* a : phi->args) {
    if (a == phi) continue;
    if (!replacement) replacement = a;
    else if (replacement != a) return false;
  }
  return replacement != nullptr;
}

}  // namespace

//===----------------------------------------------------------------------===//
// LoopInfo
//===----------------------------------------------------------------------===//

LoopInfo::LoopInfo(Function& fn) {
  fn.rebuildCFG();
  DominatorTree dt(fn);
  for (BasicBlock* bb : fn.blocks) {
    for (BasicBlock* s : bb->succs) {
      if (!dt.dominates(s, bb)) continue;  // s must dominate bb (back edge)
      Loop L;
      L.header = s;
      L.latch = bb;
      std::unordered_set<BasicBlock*> body{s, bb};
      std::vector<BasicBlock*> stack{bb};
      while (!stack.empty()) {
        BasicBlock* x = stack.back();
        stack.pop_back();
        for (BasicBlock* p : x->preds) {
          if (body.count(p)) continue;
          // A back-edge walk must stay inside the natural loop: only blocks
          // dominated by the header belong to it. Without this filter an
          // irreducible CFG can pull unrelated blocks into the loop body.
          if (!dt.dominates(s, p)) continue;
          body.insert(p);
          stack.push_back(p);
        }
      }
      for (BasicBlock* b : fn.blocks)
        if (body.count(b)) L.blocks.push_back(b);
      std::vector<BasicBlock*> outside;
      for (BasicBlock* p : s->preds)
        if (!body.count(p)) outside.push_back(p);
      // A unique outside predecessor is not a preheader unless its only
      // successor is the header: otherwise hoisting would also execute on
      // the edge that bypasses the loop entirely (F15).
      if (outside.size() == 1 && outside[0]->succs.size() == 1 &&
          outside[0]->succs[0] == s)
        L.preheader = outside[0];
      loops.push_back(std::move(L));
    }
  }
  std::sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) {
    return a.blocks.size() < b.blocks.size();
  });
}

//===----------------------------------------------------------------------===//
// SimplifyCFG
//===----------------------------------------------------------------------===//

uint32_t passSimplifyCFG(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    for (int round = 0; round < 8; ++round) {
      uint32_t local = 0;
      f->rebuildCFG();
      f->rebuildUses();

      // Constant conditional branches.
      for (BasicBlock* bb : f->blocks) {
        Inst* t = bb->terminator();
        if (!t || t->op != Op::CondBr) continue;
        Value* c = t->args[0];
        if (!c->isConstant() || c->isUndef) continue;
        BasicBlock* target = c->ival ? t->targets[0] : t->targets[1];
        t->op = Op::Br;
        t->args.clear();
        t->targets = {target};
        ++local;
      }

      // Trivial phis. Collect first, erase afterwards: eraseInst() mutates
      // bb->insts, so erasing inside a range-for invalidates the loop
      // iterator (undefined behaviour, caught by -D_GLIBCXX_DEBUG) (F10).
      for (BasicBlock* bb : f->blocks) {
        std::vector<Inst*> deadPhis;
        for (Inst* i : bb->insts) {
          if (i->op != Op::Phi) continue;
          Value* rep = nullptr;
          if (isTrivialPhi(i, rep)) {
            i->replaceAllUsesWith(rep);
            deadPhis.push_back(i);
            ++local;
          }
        }
        for (Inst* i : deadPhis) f->eraseInst(i);
      }

      // Prune unreachable blocks.
      f->rebuildCFG();
      bool pruned = false;
      std::vector<BasicBlock*> keep;
      for (BasicBlock* bb : f->blocks) {
        if (bb != f->entry && bb->preds.empty()) {
          pruned = true;
          continue;
        }
        keep.push_back(bb);
      }
      f->blocks = std::move(keep);
      if (pruned) ++local;

      // Merge single-successor / single-predecessor chains.
      f->rebuildCFG();
      bool merged = false;
      for (std::size_t bi = 0; bi < f->blocks.size(); ++bi) {
        BasicBlock* bb = f->blocks[bi];
        if (bb->succs.size() != 1) continue;
        BasicBlock* s = bb->succs[0];
        if (s == f->entry || s->preds.size() != 1 || s->preds[0] != bb) continue;
        bool hasPhi = false;
        for (Inst* i : s->insts)
          if (i->op == Op::Phi) hasPhi = true;
        for (BasicBlock* other : f->blocks)
          for (Inst* i : other->insts)
            if (i->op == Op::Phi &&
                std::find(i->phiPreds.begin(), i->phiPreds.end(), s) !=
                    i->phiPreds.end())
              hasPhi = true;
        if (hasPhi) continue;
        Inst* br = bb->terminator();
        if (!br || br->op != Op::Br) continue;
        f->eraseInst(br);
        for (Inst* i : s->insts) {
          i->parent = bb;
          bb->insts.push_back(i);
        }
        s->insts.clear();
        for (BasicBlock* other : f->blocks)
          for (Inst* i : other->insts)
            for (BasicBlock*& tgt : i->targets)
              if (tgt == s) tgt = bb;
        auto it = std::find(f->blocks.begin(), f->blocks.end(), s);
        if (it != f->blocks.end()) f->blocks.erase(it);
        merged = true;
        ++local;
        break;
      }
      (void)merged;
      normalizePhis(*f);
      changes += local;
      if (local == 0) break;
    }
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// SCCP - Wegman & Zadeck, TOPLAS 13(2):181-210, 1991
//===----------------------------------------------------------------------===//

namespace {

struct Lattice {
  enum State : uint8_t { Top, Constant, Bottom } state = Top;
  int64_t i = 0;
  double f = 0.0;
  bool isFloat = false;

  static Lattice constI(int64_t v) {
    Lattice l;
    l.state = Constant;
    l.i = v;
    return l;
  }
  static Lattice constF(double v) {
    Lattice l;
    l.state = Constant;
    l.f = v;
    l.isFloat = true;
    return l;
  }
  static Lattice bottom() {
    Lattice l;
    l.state = Bottom;
    return l;
  }
  bool operator==(const Lattice& o) const {
    if (state != o.state) return false;
    if (state != Constant) return true;
    return isFloat == o.isFloat && i == o.i && f == o.f;
  }
};

bool joinLattice(Lattice& dst, const Lattice& src) {
  if (dst.state == Lattice::Bottom) return false;
  if (src.state == Lattice::Top) return false;
  if (src.state == Lattice::Bottom) {
    dst = Lattice::bottom();
    return true;
  }
  if (dst.state == Lattice::Top) {
    dst = src;
    return true;
  }
  if (src.state == Lattice::Constant && !(dst == src)) {
    dst = Lattice::bottom();
    return true;
  }
  return false;
}

Lattice meetLattice(const Lattice& a, const Lattice& b) {
  if (a.state == Lattice::Bottom || b.state == Lattice::Bottom)
    return Lattice::bottom();
  if (a.state == Lattice::Top) return b;
  if (b.state == Lattice::Top) return a;
  if (a == b) return a;
  return Lattice::bottom();
}

/// True when the OPERANDS of `op` are f64. Keeping this separate from the
/// result type matters: FCmp* has bool results but f64 operands, and I2F has
/// an integer operand but an f64 result (F12).
bool floatOperandOp(Op op) {
  switch (op) {
    case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
    case Op::FNeg: case Op::F2I:
    case Op::FCmpEQ: case Op::FCmpNE: case Op::FCmpLT: case Op::FCmpLE:
    case Op::FCmpGT: case Op::FCmpGE:
      return true;
    default:
      return false;
  }
}

Lattice foldLattice(Op op, const std::vector<Lattice>& a) {
  const auto binInt = [](int64_t v) { return Lattice::constI(v); };
  const auto binFlt = [](double v) { return Lattice::constF(v); };
  if (a.empty()) return Lattice::bottom();

  // Refuse to fold a type-mismatched constant. Previously an f64 constant
  // substituted into an integer expression was read through `ival` (always 0),
  // silently producing a wrong value; now the instruction is left alone.
  const bool fp = floatOperandOp(op);
  for (const Lattice& l : a)
    if (l.state == Lattice::Constant && l.isFloat != fp)
      return Lattice::bottom();

  const auto asInt = [](const Lattice& l) { return l.i; };
  const auto asDbl = [](const Lattice& l) { return l.f; };
  const auto wrap = [](uint64_t u) { return int64_t(u); };  // two's complement
  switch (op) {
    // Unsigned arithmetic avoids UB on signed overflow; x86 wraps identically.
    case Op::Add: return binInt(wrap(uint64_t(asInt(a[0])) + uint64_t(asInt(a[1]))));
    case Op::Sub: return binInt(wrap(uint64_t(asInt(a[0])) - uint64_t(asInt(a[1]))));
    case Op::Mul: return binInt(wrap(uint64_t(asInt(a[0])) * uint64_t(asInt(a[1]))));
    case Op::Div: {
      const int64_t d = asInt(a[1]);
      if (d == 0 || (d == -1 && asInt(a[0]) == INT64_MIN)) return Lattice::bottom();
      return binInt(asInt(a[0]) / d);
    }
    case Op::Rem: {
      const int64_t d = asInt(a[1]);
      if (d == 0 || (d == -1 && asInt(a[0]) == INT64_MIN)) return Lattice::bottom();
      return binInt(asInt(a[0]) % d);
    }
    case Op::Shl:
      return binInt(wrap(uint64_t(asInt(a[0])) << (uint64_t(asInt(a[1])) & 63u)));
    case Op::Shr: {
      // Arithmetic shift matching sarq, without implementation-defined signed
      // right shift of a negative value.
      const uint64_t u = uint64_t(asInt(a[0]));
      const uint64_t n = uint64_t(asInt(a[1])) & 63u;
      return binInt(wrap(n == 0 ? u : ~((~u) >> n)));
    }
    case Op::And: return binInt(asInt(a[0]) & asInt(a[1]));
    case Op::Or: return binInt(asInt(a[0]) | asInt(a[1]));
    case Op::Xor: return binInt(asInt(a[0]) ^ asInt(a[1]));
    case Op::Neg: return binInt(wrap(uint64_t(0) - uint64_t(asInt(a[0]))));
    case Op::Not: return binInt(~asInt(a[0]));
    case Op::FAdd: return binFlt(asDbl(a[0]) + asDbl(a[1]));
    case Op::FSub: return binFlt(asDbl(a[0]) - asDbl(a[1]));
    case Op::FMul: return binFlt(asDbl(a[0]) * asDbl(a[1]));
    case Op::FDiv:
      if (asDbl(a[1]) == 0.0) return Lattice::bottom();
      return binFlt(asDbl(a[0]) / asDbl(a[1]));
    case Op::FNeg: return binFlt(-asDbl(a[0]));
    case Op::I2F: return binFlt(double(asInt(a[0])));
    case Op::F2I: {
      // cvttsd2si returns INT64_MIN for NaN, +-Inf and out-of-range values.
      // Bailing out leaves the hardware instruction in place, so host folding
      // and generated code can never disagree (F13).
      const double x = asDbl(a[0]);
      if (!std::isfinite(x) || x < -9223372036854775808.0 ||
          x >= 9223372036854775808.0)
        return Lattice::bottom();
      return binInt(int64_t(x));
    }
    case Op::ICmpEQ: return binInt(asInt(a[0]) == asInt(a[1]));
    case Op::ICmpNE: return binInt(asInt(a[0]) != asInt(a[1]));
    case Op::ICmpLT: return binInt(asInt(a[0]) < asInt(a[1]));
    case Op::ICmpLE: return binInt(asInt(a[0]) <= asInt(a[1]));
    case Op::ICmpGT: return binInt(asInt(a[0]) > asInt(a[1]));
    case Op::ICmpGE: return binInt(asInt(a[0]) >= asInt(a[1]));
    case Op::FCmpEQ: return binInt(asDbl(a[0]) == asDbl(a[1]));
    case Op::FCmpNE: return binInt(asDbl(a[0]) != asDbl(a[1]));
    case Op::FCmpLT: return binInt(asDbl(a[0]) < asDbl(a[1]));
    case Op::FCmpLE: return binInt(asDbl(a[0]) <= asDbl(a[1]));
    case Op::FCmpGT: return binInt(asDbl(a[0]) > asDbl(a[1]));
    case Op::FCmpGE: return binInt(asDbl(a[0]) >= asDbl(a[1]));
    default: return Lattice::bottom();
  }
}

class SCCPEngine {
 public:
  SCCPEngine(Module& m, Function& f) : m_(m), f_(f) {
    for (Value* v : m_.constPool) {
      if (v->isUndef) continue;
      if (v->ty && v->ty->kind == TK::F64) lat_[v] = Lattice::constF(v->fval);
      else lat_[v] = Lattice::constI(v->ival);
    }
    for (Global* g : m_.globals) lat_[g] = Lattice::bottom();
    for (Argument* a : f_.args) lat_[a] = Lattice::bottom();
    // Every instruction starts at Top. Without this, a loop-carried use that
    // is evaluated before its definition sees Bottom (get() default) and the
    // whole expression collapses to overdefined instead of staying optimistic
    // (F11). This is the standard SCCP invariant.
    for (BasicBlock* bb : f_.blocks)
      for (Inst* i : bb->insts) lat_[i] = Lattice();
    reachable_.insert(f_.entry);
  }

  uint32_t run() {
    for (int round = 0; round < 2000; ++round) {
      bool changed = false;
      f_.rebuildCFG();
      auto rpo = f_.reversePostorder();
      for (BasicBlock* bb : rpo) {
        if (!reachable_.count(bb)) continue;
        for (Inst* i : bb->insts) {
          const Lattice nv = evaluate(i);
          Lattice& cur = lat_[i];
          if (joinLattice(cur, nv)) changed = true;
        }
        const Inst* t = bb->terminator();
        if (!t) continue;
        if (t->op == Op::Br && !t->targets.empty()) {
          if (markEdge(bb, t->targets[0])) changed = true;
        } else if (t->op == Op::CondBr && t->targets.size() == 2) {
          const Lattice c = get(t->args[0]);
          if (c.state == Lattice::Constant) {
            const bool takeTrue = c.isFloat ? (c.f != 0.0) : (c.i != 0);
            if (markEdge(bb, t->targets[takeTrue ? 0 : 1])) changed = true;
          } else if (c.state == Lattice::Bottom) {
            if (markEdge(bb, t->targets[0])) changed = true;
            if (markEdge(bb, t->targets[1])) changed = true;
          }
        }
      }
      if (!changed) break;
    }
    return rewrite();
  }

 private:
  Lattice get(Value* v) {
    if (!v) return Lattice::bottom();
    auto it = lat_.find(v);
    if (it != lat_.end()) return it->second;
    if (v->isConstant()) {
      if (v->isUndef) return {};
      return v->ty && v->ty->kind == TK::F64 ? Lattice::constF(v->fval)
                                             : Lattice::constI(v->ival);
    }
    return Lattice::bottom();
  }

  Lattice evaluate(Inst* i) {
    switch (i->op) {
      case Op::Br: case Op::CondBr: case Op::Ret:
      case Op::Store: case Op::Copy: case Op::Call:
      case Op::Slot: case Op::Load:
        return Lattice::bottom();
      case Op::Phi: {
        Lattice result;  // Top: optimistic, only executable edges contribute
        bool any = false;
        for (std::size_t k = 0; k < i->phiPreds.size() && k < i->args.size();
             ++k) {
          if (!execEdges_.count({i->phiPreds[k], i->parent})) continue;
          const Lattice v = get(i->args[k]);
          result = any ? meetLattice(result, v) : v;
          any = true;
        }
        return result;
      }
      case Op::Select: {
        const Lattice c = get(i->args[0]);
        if (c.state == Lattice::Constant) {
          const bool t = c.isFloat ? (c.f != 0.0) : (c.i != 0);
          return get(i->args[t ? 1 : 2]);
        }
        if (c.state == Lattice::Bottom)
          return meetLattice(get(i->args[1]), get(i->args[2]));
        return {};
      }
      default: break;
    }
    // Pure computations.
    std::vector<Lattice> a;
    for (Value* v : i->args) a.push_back(get(v));
    for (const Lattice& l : a)
      if (l.state == Lattice::Top) return {};
    for (const Lattice& l : a)
      if (l.state == Lattice::Bottom) return Lattice::bottom();
    return foldLattice(i->op, a);
  }

  bool markEdge(BasicBlock* from, BasicBlock* to) {
    if (!to) return false;
    bool changed = false;
    if (!execEdges_.count({from, to})) {
      execEdges_.insert({from, to});
      changed = true;
    }
    if (!reachable_.count(to)) {
      reachable_.insert(to);
      changed = true;
    }
    return changed;
  }

  uint32_t rewrite() {
    uint32_t changes = 0;
    std::vector<Inst*> dead;
    for (BasicBlock* bb : f_.blocks) {
      for (Inst* i : bb->insts) {
        if (i->op == Op::CondBr) {
          const Lattice c = get(i->args[0]);
          if (c.state != Lattice::Constant) continue;
          const bool t = c.isFloat ? (c.f != 0.0) : (c.i != 0);
          BasicBlock* to = i->targets[t ? 0 : 1];
          i->op = Op::Br;
          i->args.clear();
          i->targets = {to};
          ++changes;
          continue;
        }
        if (!reachable_.count(bb) || i->isTerminator() ||
            !isPureValueOp(i->op) || i->op == Op::GEP)
          continue;
        const Lattice l = get(i);
        if (l.state != Lattice::Constant) continue;
        Value* c = l.isFloat ? m_.constF(l.f) : m_.constI(l.i);
        i->replaceAllUsesWith(c);
        dead.push_back(i);
        ++changes;
      }
    }
    for (Inst* i : dead) f_.eraseInst(i);
    // Remove blocks that are unreachable from the entry.
    std::vector<BasicBlock*> keep;
    for (BasicBlock* bb : f_.blocks)
      if (reachable_.count(bb) || bb == f_.entry) keep.push_back(bb);
    if (keep.size() != f_.blocks.size()) ++changes;
    f_.blocks = std::move(keep);
    return changes;
  }

  Module& m_;
  Function& f_;
  std::unordered_map<Value*, Lattice> lat_;
  std::set<BasicBlock*> reachable_;
  std::set<std::pair<BasicBlock*, BasicBlock*>> execEdges_;
};

}  // namespace

uint32_t passSCCP(Module& m) {
  uint32_t total = 0;
  for (Function* f : m.functions) {
    f->rebuildCFG();
    f->rebuildUses();
    SCCPEngine engine(m, *f);
    total += engine.run();
    normalizePhis(*f);
  }
  normalize(m);
  return total;
}

//===----------------------------------------------------------------------===//
// InstCombine
//===----------------------------------------------------------------------===//

uint32_t passInstCombine(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    f->rebuildUses();
    std::vector<Inst*> dead;
    for (BasicBlock* bb : f->blocks) {
      for (Inst* i : bb->insts) {
        if (i->args.empty()) continue;
        Value* a0 = i->args[0];
        Value* a1 = i->args.size() > 1 ? i->args[1] : nullptr;
        const auto c0 = [&]() { return a0->isConstant() && !a0->isUndef; };
        const auto c1 = [&]() { return a1 && a1->isConstant() && !a1->isUndef; };
        // A constant carries either `ival` or `fval`; reading the wrong one is
        // a silent miscompile after SCCP substitutes a differently-typed
        // constant. Gate every identity on the constant's own type (F12).
        const auto isF64Const = [](Value* v) {
          return v && v->ty && v->ty->kind == TK::F64;
        };
        const auto intZero = [&]() { return c1() && !isF64Const(a1) && a1->ival == 0; };
        const auto intOne = [&]() { return c1() && !isF64Const(a1) && a1->ival == 1; };
        const auto fltZero = [&]() { return c1() && isF64Const(a1) && a1->fval == 0.0; };
        const auto fltOne = [&]() { return c1() && isF64Const(a1) && a1->fval == 1.0; };
        const auto condTruth = [&]() -> int {
          if (!c0()) return -1;
          return isF64Const(a0) ? (a0->fval != 0.0 ? 1 : 0)
                                : (a0->ival ? 1 : 0);
        };
        Value* rep = nullptr;

        // Algebraic identities.
        if (i->op == Op::Add && intZero()) rep = a0;
        else if (i->op == Op::FAdd && fltZero()) rep = a0;
        else if (i->op == Op::Sub && intZero()) rep = a0;
        else if (i->op == Op::FSub && fltZero()) rep = a0;
        else if (i->op == Op::Mul && intOne()) rep = a0;
        else if (i->op == Op::FMul && fltOne()) rep = a0;
        else if (i->op == Op::Mul && intZero()) rep = a1;
        else if (i->op == Op::Div && intOne()) rep = a0;
        else if (i->op == Op::FDiv && fltOne()) rep = a0;
        else if ((i->op == Op::And && intZero()) ||
                 (i->op == Op::Or && intZero()) ||
                 (i->op == Op::Xor && intZero())) {
          rep = i->op == Op::And ? a1 : a0;
        } else if (i->op == Op::Sub && a0 == a1) rep = m.constI(0);
        else if (i->op == Op::Xor && a0 == a1) rep = m.constI(0);
        else if (i->op == Op::Neg && a0->vk == VK::Inst &&
                 static_cast<Inst*>(a0)->op == Op::Neg)
          rep = static_cast<Inst*>(a0)->args[0];
        else if (i->op == Op::FNeg && a0->vk == VK::Inst &&
                 static_cast<Inst*>(a0)->op == Op::FNeg)
          rep = static_cast<Inst*>(a0)->args[0];
        else if (i->op == Op::Select && i->args.size() == 3 &&
                 i->args[1] == i->args[2])
          rep = i->args[1];
        else if (i->op == Op::Select && c0()) {
          const int t = condTruth();
          rep = t > 0 ? i->args[1] : i->args[2];
        }

        // Constant folding of pure binary operations. Operand payloads are
        // chosen from the OPCODE's operand class, not from v->ty, so a type
        // drift introduced by an earlier pass cannot mis-fold (F12).
        if (!rep && isPureValueOp(i->op) && i->op != Op::GEP &&
            i->args.size() == 2 && c0() && c1()) {
          const bool fp = floatOperandOp(i->op);
          std::vector<Lattice> la;
          bool consistent = true;
          for (Value* v : i->args) {
            if (isF64Const(v) != fp) { consistent = false; break; }
            la.push_back(fp ? Lattice::constF(v->fval)
                            : Lattice::constI(v->ival));
          }
          if (consistent) {
            const Lattice r = foldLattice(i->op, la);
            if (r.state == Lattice::Constant)
              rep = r.isFloat ? m.constF(r.f) : m.constI(r.i);
          }
        }
        if (rep) {
          i->replaceAllUsesWith(rep);
          dead.push_back(i);
          ++changes;
        }
      }
    }
    for (Inst* i : dead) f->eraseInst(i);
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// GVN - dominator-scoped global value numbering
//===----------------------------------------------------------------------===//

uint32_t passGVN(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    f->rebuildCFG();
    f->rebuildUses();
    DominatorTree dt(*f);
    using Scope = std::map<std::string, Value*>;
    std::vector<Scope> scopes;
    std::unordered_set<BasicBlock*> visited;

    std::function<void(BasicBlock*)> walk = [&](BasicBlock* bb) {
      if (!bb || visited.count(bb)) return;
      visited.insert(bb);
      scopes.emplace_back();
      std::vector<Inst*> dead;
      for (Inst* i : bb->insts) {
        if (!isPureValueOp(i->op)) continue;
        std::vector<std::string> ids;
        for (Value* v : i->args) {
          std::ostringstream os;
          os << reinterpret_cast<std::uintptr_t>(v);
          ids.push_back(os.str());
        }
        if (isCommutative(i->op) && ids.size() == 2 && ids[0] > ids[1])
          std::swap(ids[0], ids[1]);
        std::string key = std::string(opName(i->op)) + ":" + std::to_string(i->imm);
        for (const std::string& s : ids) key += ":" + s;
        Value* found = nullptr;
        for (auto it = scopes.rbegin(); it != scopes.rend() && !found; ++it) {
          auto f2 = it->find(key);
          if (f2 != it->end()) found = f2->second;
        }
        if (found) {
          i->replaceAllUsesWith(found);
          dead.push_back(i);
          ++changes;
        } else {
          scopes.back()[key] = i;
        }
      }
      for (Inst* i : dead) f->eraseInst(i);
      for (BasicBlock* c : dt.children(bb)) walk(c);
      scopes.pop_back();
    };
    walk(f->entry);
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// DCE
//===----------------------------------------------------------------------===//

uint32_t passDCE(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    f->rebuildUses();
    std::unordered_set<Inst*> live;
    std::vector<Inst*> work;
    for (BasicBlock* bb : f->blocks)
      for (Inst* i : bb->insts)
        if (i->volatile_ || hasSideEffects(i->op) || i->isTerminator()) {
          if (live.insert(i).second) work.push_back(i);
        }
    while (!work.empty()) {
      Inst* i = work.back();
      work.pop_back();
      for (Value* v : i->args)
        if (v && v->vk == VK::Inst) {
          Inst* d = static_cast<Inst*>(v);
          if (live.insert(d).second) work.push_back(d);
        }
    }
    for (BasicBlock* bb : f->blocks) {
      std::vector<Inst*> keep;
      for (Inst* i : bb->insts)
        if (live.count(i)) keep.push_back(i);
        else { i->parent = nullptr; ++changes; }
      bb->insts = std::move(keep);
    }
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// LICM
//===----------------------------------------------------------------------===//

uint32_t passLICM(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    f->rebuildCFG();
    f->rebuildUses();
    LoopInfo li(*f);
    for (const LoopInfo::Loop& loop : li.loops) {
      if (!loop.preheader) continue;
      std::vector<Inst*> hoist;
      for (BasicBlock* bb : loop.blocks) {
        for (Inst* i : bb->insts) {
          if (!isSafeToHoist(i->op) || i->isTerminator()) continue;
          bool invariant = true;
          for (Value* v : i->args) {
            if (v->vk != VK::Inst) continue;
            Inst* d = static_cast<Inst*>(v);
            if (d->parent && loop.contains(d->parent)) {
              invariant = false;
              break;
            }
          }
          if (invariant) hoist.push_back(i);
        }
      }
      if (hoist.empty()) continue;
      for (Inst* i : hoist) f->eraseInst(i);
      BasicBlock* pre = loop.preheader;
      const std::size_t at = pre->insts.empty() ? 0 : pre->insts.size() - 1;
      pre->insts.insert(pre->insts.begin() + std::ptrdiff_t(at),
                        hoist.begin(), hoist.end());
      for (Inst* i : hoist) i->parent = pre;
      changes += uint32_t(hoist.size());
    }
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// Strength reduction
//===----------------------------------------------------------------------===//

namespace {
bool isPowerOfTwo(int64_t v, int& k) {
  if (v <= 0 || (v & (v - 1)) != 0) return false;
  k = 0;
  while ((int64_t(1) << k) != v) ++k;
  return true;
}
}  // namespace

uint32_t passStrengthReduction(Module& m) {
  uint32_t changes = 0;
  for (Function* f : m.functions) {
    f->rebuildUses();
    for (BasicBlock* bb : f->blocks) {
      for (std::size_t ii = 0; ii < bb->insts.size(); ++ii) {
        Inst* i = bb->insts[ii];
        // x * 2^k  ==>  x << k
        if (i->op == Op::Mul && i->args.size() == 2) {
          for (int side = 0; side < 2; ++side) {
            Value* c = i->args[side];
            if (!c->isConstant() || c->isUndef) continue;
            int k = 0;
            if (!isPowerOfTwo(c->ival, k) || k > 62) continue;
            i->op = Op::Shl;
            i->args = {i->args[1 - side], f->module->constI(int64_t(k))};
            ++changes;
            break;
          }
          continue;
        }
        // x / 2.0^k  ==>  x * (1 / 2.0^k)  (exact reciprocal, IEEE-754 safe)
        if (i->op == Op::FDiv && i->args.size() == 2) {
          Value* c = i->args[1];
          // Exact-power-of-two test. The old log2/round check let +Inf
          // through (Inf - round(Inf) = NaN, and NaN > 1e-12 is false),
          // turning x/Inf into x*0 and breaking NaN/Inf semantics (F14).
          if (!c->isConstant() || c->isUndef) continue;
          const double v = c->fval;
          if (!std::isfinite(v) || v <= 0.0) continue;
          int exp = 0;
          const double mant = std::frexp(v, &exp);
          if (mant != 0.5) continue;  // frexp gives [0.5,1) for finite v>0
          const double recip = std::ldexp(1.0, 1 - exp);
          if (!std::isfinite(recip) || recip == 0.0) continue;
          i->op = Op::FMul;
          i->args[1] = f->module->constF(recip);
          ++changes;
          continue;
        }
        // gep(gep(p, a, 8), b, 8)  ==>  gep(p, a + b, 8)
        if (i->op == Op::GEP && i->args.size() == 2 && i->imm == 8) {
          Value* base = i->args[0];
          if (base->vk != VK::Inst) continue;
          Inst* inner = static_cast<Inst*>(base);
          if (inner->op != Op::GEP || inner->imm != 8 ||
              inner->args.size() != 2)
            continue;
          Inst* sum = f->module->region.make<Inst>();
          sum->op = Op::Add;
          sum->ty = f->module->types.i64Ty();
          sum->args = {inner->args[1], i->args[1]};
          sum->id = f->nextValueId++;
          sum->name = "%" + std::to_string(sum->id);
          sum->parent = bb;
          bb->insts.insert(bb->insts.begin() + std::ptrdiff_t(ii), sum);
          i->args = {inner->args[0], sum};
          ++ii;  // account for the instruction inserted before `i`
          ++changes;
        }
      }
    }
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// Inliner (straight-line leaf functions, cost-model gated)
//===----------------------------------------------------------------------===//

uint32_t passInliner(Module& m, uint32_t threshold) {
  uint32_t changes = 0;
  normalize(m);
  for (int budget = 0; budget < 512; ++budget) {
    for (Function* f : m.functions) f->rebuildUses();
    bool found = false;
    for (Function* caller : m.functions) {
      if (found) break;
      for (BasicBlock* bb : caller->blocks) {
        if (found) break;
        for (std::size_t idx = 0; idx < bb->insts.size(); ++idx) {
          Inst* call = bb->insts[idx];
          if (call->op != Op::Call) continue;
          Function* callee = m.getFunction(call->callee);
          if (!callee || callee == caller || callee->exported) continue;
          if (callee->blocks.size() != 1) continue;
          if (callee->instructionCount() > threshold) continue;
          bool hasPhi = false;
          for (Inst* ci : callee->entry->insts)
            if (ci->op == Op::Phi) hasPhi = true;
          if (hasPhi) continue;
          if (call->args.size() != callee->args.size()) continue;

          std::unordered_map<Value*, Value*> vm;
          for (std::size_t k = 0; k < callee->args.size(); ++k)
            vm[callee->args[k]] = call->args[k];
          auto mapv = [&](Value* v) -> Value* {
            auto it = vm.find(v);
            return it == vm.end() ? v : it->second;
          };

          std::vector<Inst*> clones;
          Value* retVal = nullptr;
          for (Inst* ci : callee->entry->insts) {
            if (ci->op == Op::Ret) {
              if (!ci->args.empty()) retVal = mapv(ci->args[0]);
              continue;
            }
            if (ci->isTerminator()) continue;
            Inst* ni = m.region.make<Inst>();
            *ni = *ci;
            ni->users.clear();
            ni->parent = nullptr;
            ni->id = caller->nextValueId++;
            ni->name = "%" + std::to_string(ni->id);
            ni->targets.clear();
            ni->phiPreds.clear();
            for (Value*& a : ni->args) a = mapv(a);
            clones.push_back(ni);
            if (ci->ty && !ci->ty->isVoid()) vm[ci] = ni;
          }
          bb->insts.erase(bb->insts.begin() + std::ptrdiff_t(idx));
          call->parent = nullptr;
          bb->insts.insert(bb->insts.begin() + std::ptrdiff_t(idx),
                           clones.begin(), clones.end());
          for (Inst* ni : clones) ni->parent = bb;
          if (!call->ty->isVoid())
            call->replaceAllUsesWith(retVal ? retVal : m.constI(0));
          ++changes;
          found = true;
          break;
        }
      }
    }
    if (!found) break;
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// Spatial query specialization (compile-time Morton range decomposition)
//===----------------------------------------------------------------------===//

namespace {

/// Recover a compile-time coordinate vector, but ONLY when the reaching
/// definition is unambiguous. The old version took the first Copy chain and
/// the last Store seen in `slot->users`, so a `var` Coord reassigned later (or
/// a slot with several copies) could bake a stale coordinate into the Morton
/// table. All contributing definitions are returned so the caller can verify
/// that they dominate the query call (F7).
bool constantCoord(Value* ptr, uint32_t ndim, std::vector<int64_t>& out,
                   std::vector<Inst*>& defs, int depth = 0) {
  if (!ptr || ptr->vk != VK::Inst || depth > 8) return false;
  Inst* slot = static_cast<Inst*>(ptr);
  if (slot->op != Op::Slot) return false;
  out.assign(ndim, 0);

  std::vector<Inst*> copies;
  for (Inst* u : slot->users)
    if (u->op == Op::Copy && !u->args.empty() && u->args[0] == slot)
      copies.push_back(u);
  if (copies.size() > 1) return false;
  if (copies.size() == 1) {
    if (copies[0]->args.size() < 2) return false;
    if (!constantCoord(copies[0]->args[1], ndim, out, defs, depth + 1))
      return false;
    defs.push_back(copies[0]);
    return true;
  }

  std::vector<bool> seen(ndim, false);
  for (Inst* u : slot->users) {
    if (u->op != Op::GEP || u->args[0] != slot) continue;
    Value* idx = u->args[1];
    if (!idx->isConstant() || idx->isUndef) return false;
    const int64_t k = idx->ival;
    if (k < 0 || k >= int64_t(ndim)) return false;
    bool found = false;
    for (Inst* su : u->users) {
      if (su->op != Op::Store || su->args[0] != u) continue;
      Value* v = su->args[1];
      if (!v->isConstant() || v->isUndef) return false;
      if (found && out[std::size_t(k)] != v->ival) return false;
      out[std::size_t(k)] = v->ival;
      seen[std::size_t(k)] = true;
      found = true;
      defs.push_back(su);
    }
    if (!found) return false;
  }
  for (bool b : seen)
    if (!b) return false;
  return true;
}

bool defDominates(const DominatorTree& dt, Inst* def, Inst* call) {
  if (!def->parent || !call->parent) return false;
  if (def->parent == call->parent) return def->order < call->order;
  return dt.dominates(def->parent, call->parent);
}

/// Estimate how often a query executes. Specialisation replaces per-query
/// runtime geometry with a scan of a compiler-emitted key table; that table
/// only pays for itself when the query is hot. We recognise the canonical
/// counted-loop shape produced by mem2reg:
///   header: %i = phi 0, %next ; %c = icmp lt %i, N ; condbr ...
/// Unknown shapes conservatively return 1, so a one-shot query is never
/// specialised by default. This removes the -O2/-O3 regression on the
/// arithmetic benchmark (200 queries over 32 entities) while preserving the
/// ~1.24x win on the 20 000-query spatial workload (O9).
uint64_t estimateLoopTrips(const LoopInfo& li, BasicBlock* bb) {
  uint64_t trips = 1;
  for (const LoopInfo::Loop& L : li.loops) {
    if (!L.contains(bb)) continue;
    Inst* t = L.header->terminator();
    if (!t || t->op != Op::CondBr || t->args.empty()) continue;
    Value* cv = t->args[0];
    if (cv->vk != VK::Inst) continue;
    const Inst* cmp = static_cast<const Inst*>(cv);
    if (cmp->op != Op::ICmpLT && cmp->op != Op::ICmpLE &&
        cmp->op != Op::ICmpGT && cmp->op != Op::ICmpGE) continue;
    for (Value* a : cmp->args)
      if (a->isConstant() && !a->isUndef && a->ival > 0)
        trips = std::max<uint64_t>(trips, uint64_t(a->ival));
  }
  return trips;
}

/// Minimum dynamic query count before a constant-geometry query is worth
/// turning into a global Morton table. Tunable, deliberately conservative.
constexpr uint64_t kSpecializeMinTrips = 1024;

/// True when every coordinate fits in the per-dimension bit budget of a
/// 64-bit interleaved key. Specialization must bail out otherwise: encoding
/// 65541 in 4-D used to decode as 5 and look up the wrong cell (F5).
bool mortonFits(const std::vector<int64_t>& c, uint32_t ndim) {
  const uint32_t bits = mortonBits(ndim);
  const uint64_t mask = bits >= 64 ? UINT64_MAX : ((uint64_t(1) << bits) - 1);
  for (int64_t v : c)
    if (v < 0 || uint64_t(v) > mask) return false;
  return true;
}

uint64_t mortonEncode(const std::vector<int64_t>& c, uint32_t ndim) {
  uint64_t r = 0;
  const int bits = int(mortonBits(ndim));
  for (int b = 0; b < bits; ++b)
    for (uint32_t d = 0; d < ndim; ++d) {
      const uint64_t bit = (uint64_t(c[d]) >> b) & 1u;
      const int pos = b * int(ndim) + int(d);
      if (pos < 64) r |= bit << uint64_t(pos);
    }
  return r;
}

bool spaceDims(Global* g, uint32_t& ndim, std::vector<int64_t>& dims) {
  if (!g || g->words.size() < 10) return false;
  ndim = uint32_t(g->words[1]);
  if (ndim == 0 || ndim > 8) return false;
  const int64_t lim = maxSpaceDim(ndim);
  dims.clear();
  uint64_t cells = 1;
  for (uint32_t i = 0; i < ndim; ++i) {
    dims.push_back(g->words[2 + i]);
    if (dims.back() <= 0 || dims.back() > lim) return false;
    if (cells > kMaxSpaceCells / uint64_t(dims.back())) return false;
    cells *= uint64_t(dims.back());
  }
  return cells <= kMaxSpaceCells;
}

}  // namespace

uint32_t passSpatialSpecialization(Module& m, bool force) {
  uint32_t changes = 0;
  // PassManager invokes this pass 2-3 times at -O2/-O3. Module::global()
  // returns the existing Global for a duplicate symbol, so a counter that
  // resets to 0 appended a second table onto sml_qcodes_0 and corrupted the
  // first query (F6). Derive the id from the globals already present.
  const std::string prefix = "sml_qcodes_";
  uint32_t nextId = 0;
  for (Global* g : m.globals) {
    if (g->symbol.compare(0, prefix.size(), prefix) != 0) continue;
    const unsigned long v =
        std::strtoul(g->symbol.c_str() + prefix.size(), nullptr, 10);
    if (v != ULONG_MAX && uint32_t(v) >= nextId) nextId = uint32_t(v) + 1;
  }
  for (Function* f : m.functions) {
    f->rebuildCFG();
    f->rebuildUses();
    f->linearize();
    DominatorTree dt(*f);
    LoopInfo li(*f);
    for (BasicBlock* bb : f->blocks) {
      for (Inst* i : bb->insts) {
        if (i->op != Op::Call || i->args.size() < 3) continue;
        const bool isRange = i->callee == "sml_query_range";
        const bool isRadius = i->callee == "sml_query_radius";
        if (!isRange && !isRadius) continue;
        Global* desc = i->args[0]->vk == VK::Global
                           ? static_cast<Global*>(i->args[0]) : nullptr;
        uint32_t ndim = 0;
        std::vector<int64_t> dims;
        if (!spaceDims(desc, ndim, dims)) continue;

        std::vector<int64_t> lo(ndim), hi(ndim), center;
        std::vector<Inst*> defs;
        double r2 = 0.0;
        if (isRange) {
          if (!constantCoord(i->args[1], ndim, lo, defs) ||
              !constantCoord(i->args[2], ndim, hi, defs))
            continue;
          for (uint32_t d = 0; d < ndim; ++d) {
            lo[d] = std::max<int64_t>(0, lo[d]);
            hi[d] = std::min<int64_t>(dims[d] - 1, hi[d]);
          }
        } else {
          Value* rv = i->args[2];
          if (!rv->isConstant() || rv->isUndef) continue;
          if (!constantCoord(i->args[1], ndim, center, defs)) continue;
          const double r = rv->ty && rv->ty->kind == TK::F64
                               ? rv->fval : double(rv->ival);
          if (r < 0) continue;
          r2 = r * r;
          for (uint32_t d = 0; d < ndim; ++d) {
            lo[d] = std::max<int64_t>(
                0, int64_t(std::floor(double(center[d]) - r)));
            hi[d] = std::min<int64_t>(
                dims[d] - 1, int64_t(std::ceil(double(center[d]) + r)));
          }
        }

        // Soundness gates (F5/F7): coordinates must fit the Morton budget and
        // every recovered definition must dominate the call, otherwise the
        // table would bake a stale or truncated coordinate into the query.
        if (!mortonFits(lo, ndim) || !mortonFits(hi, ndim)) continue;
        bool sound = true;
        for (Inst* d : defs)
          if (!defDominates(dt, d, i)) { sound = false; break; }
        if (!sound) continue;

        uint64_t cells = 1;
        for (uint32_t d = 0; d < ndim; ++d) {
          const uint64_t span =
              hi[d] >= lo[d] ? uint64_t(hi[d] - lo[d] + 1) : 0;
          cells *= span;
          if (cells > 65536) break;
        }
        if (cells == 0 || cells > 65536) continue;

        // Profitability gate (O9). `--force-spatial-specialize` bypasses it so
        // the regression suite can still exercise the fast path on one-shot
        // queries without distorting real workloads.
        if (!force && estimateLoopTrips(li, bb) < kSpecializeMinTrips)
          continue;

        // Enumerate the compile-time query region and interleave coordinates
        // into Morton (Z-order) keys. The runtime then scans a sorted key
        // array instead of evaluating geometry on every candidate cell.
        std::vector<uint64_t> codes;
        std::vector<int64_t> c(ndim);
        const auto enumerate = [&](auto&& self, uint32_t d,
                                   double acc) -> void {
          if (d == ndim) {
            if (!isRadius || acc <= r2 + 1e-12)
              codes.push_back(mortonEncode(c, ndim));
            return;
          }
          for (int64_t v = lo[d]; v <= hi[d]; ++v) {
            c[d] = v;
            const double x = isRadius ? double(v) - double(center[d]) : 0.0;
            self(self, d + 1, acc + x * x);
          }
        };
        enumerate(enumerate, 0, 0.0);
        if (codes.empty()) continue;
        std::sort(codes.begin(), codes.end());
        codes.erase(std::unique(codes.begin(), codes.end()), codes.end());

        Global* g = m.global(prefix + std::to_string(nextId++), m.types.ptrTy());
        g->words.clear();  // idempotent if Module::global returned an existing symbol
        for (uint64_t code : codes) g->words.push_back(int64_t(code));
        // Rewriting in place preserves the SSA value identity and all uses.
        i->callee = "sml_query_codes";
        i->args = {i->args[0], g, m.constI(int64_t(codes.size()))};
        ++changes;
      }
    }
  }
  normalize(m);
  return changes;
}

//===----------------------------------------------------------------------===//
// Pass manager
//===----------------------------------------------------------------------===//

void irSize(Module& m, uint32_t& instructions, uint32_t& blocks) {
  instructions = 0;
  blocks = 0;
  for (Function* f : m.functions) {
    instructions += f->instructionCount();
    blocks += uint32_t(f->blocks.size());
  }
}

std::string OptimizationReport::summary() const {
  const double ratio = instructionsBefore
                           ? 100.0 * double(int64_t(instructionsBefore) -
                                            int64_t(instructionsAfter)) /
                                 double(instructionsBefore)
                           : 0.0;
  std::ostringstream os;
  os << "optimization: " << instructionsBefore << " -> " << instructionsAfter
     << " instructions (" << std::fixed << std::setprecision(1) << ratio
     << "% removed), " << blocksBefore << " -> " << blocksAfter << " blocks\n";
  for (const PassResult& p : passes)
    if (p.changes) os << "  " << std::left << std::setw(28) << p.name
                      << std::setw(7) << p.changes << " changes, IR="
                      << p.instructionsAfter << "\n";
  return os.str();
}

OptimizationReport PassManager::run() {
  OptimizationReport rep;
  rep.level = level_;
  irSize(m_, rep.instructionsBefore, rep.blocksBefore);

  CompileStats dummyStats;
  CompileStats& activeStats = stats_ ? *stats_ : dummyStats;
  auto apply = [&](const std::string& name, std::function<uint32_t()> fn) {
    ScopedTimer timer(activeStats, "pass." + name);
    const uint32_t c = fn();
    normalize(m_);
    uint32_t ins = 0, blks = 0;
    irSize(m_, ins, blks);
    rep.passes.push_back(PassResult{name, c, ins});
    activeStats.addCounter("opt." + name + ".changes", c);
    // O11: a broken pass is attributed to the pass that caused it, instead
    // of being discovered only once at the end of the whole pipeline.
    if (verifyEachPass_) {
      const VerifierResult vr = verifyModule(m_);
      if (!vr.ok())
        for (const std::string& e : vr.errors)
          rep.verifierErrors.push_back(name + ": " + e);
    }
  };

  // SSA promotion is mandatory: the backend consumes SSA form.
  apply("mem2reg", [&]() {
    uint32_t total = 0;
    for (Function* f : m_.functions) total += runMem2Reg(*f, stats_).slotsPromoted;
    return total;
  });

  if (level_ == OptLevel::O0) {
    apply("simplify-cfg", [&] { return passSimplifyCFG(m_); });
    apply("dce", [&] { return passDCE(m_); });
  } else if (level_ == OptLevel::O1 || level_ == OptLevel::Os) {
    apply("sccp", [&] { return passSCCP(m_); });
    apply("instcombine", [&] { return passInstCombine(m_); });
    apply("simplify-cfg", [&] { return passSimplifyCFG(m_); });
    apply("gvn", [&] { return passGVN(m_); });
    apply("dce", [&] { return passDCE(m_); });
  } else {
    const bool aggressive = level_ == OptLevel::O3;
    const uint32_t threshold = aggressive ? 120u : 40u;
    const int rounds = aggressive ? 3 : 2;
    for (int r = 0; r < rounds; ++r) {
      apply("sccp", [&] { return passSCCP(m_); });
      apply("instcombine", [&] { return passInstCombine(m_); });
      apply("licm", [&] { return passLICM(m_); });
      apply("strength-reduction", [&] { return passStrengthReduction(m_); });
      apply("gvn", [&] { return passGVN(m_); });
      apply("inliner", [&] { return passInliner(m_, threshold); });
      apply("spatial-specialization",
            [&] { return passSpatialSpecialization(m_, forceSpecialization_); });
      apply("simplify-cfg", [&] { return passSimplifyCFG(m_); });
      apply("dce", [&] { return passDCE(m_); });
    }
  }
  irSize(m_, rep.instructionsAfter, rep.blocksAfter);
  return rep;
}

}  // namespace smlc
