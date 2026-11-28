//===----------------------------------------------------------------------===//
// llvmir.cpp - Textual LLVM IR emission from the typed SSA Module.
//
// Design notes
// ------------
// * Aggregates stay memory-resident, so every IR `Slot` becomes an entry-block
//   `alloca`. Hoisting allocas out of loop bodies is required: an alloca left
//   inside a loop allocates on every iteration in LLVM.
// * `Copy` is expanded into word-sized load/store pairs. This avoids any
//   dependence on llvm.memcpy intrinsics (whose mangled name differs between
//   typed- and opaque-pointer LLVM versions).
// * All pointer values are `ptr` (or `i8*` in compatibility mode). Global
//   references become a constant `bitcast` expression in typed-pointer mode.
// * External runtime/libm callees are declared from the first call site;
//   their signatures are inferred from the typed SSA operands, which the
//   front end has already checked.
//===----------------------------------------------------------------------===//

#include "smlc/llvmir.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace smlc {

namespace {

class LLVMIRBuilder {
 public:
  LLVMIRBuilder(Module& m, std::ostringstream& os, CodegenStats& stats,
                bool typedPointers)
      : m_(m), os_(os), stats_(stats),
        P_(typedPointers ? "i8*" : "ptr"), typed_(typedPointers) {}

  void run() {
    collectDeclarations();
    os_ << "; ModuleID = 'spatial-ml'\n"
        << "source_filename = \"spatial-ml\"\n\n";
    for (const auto& kv : declarations_) os_ << kv.second << "\n";
    os_ << "\n";
    emitGlobals();
    uint32_t idx = 0;
    for (Function* f : m_.functions) {
      fnIndex_ = idx++;
      tmpCounter_ = 0;
      emitFunction(*f);
      ++stats_.functions;
    }
  }

 private:
  // ---- type / value helpers ---------------------------------------------

  std::string T(const Type* ty) const {
    if (!ty) return "i64";
    switch (ty->kind) {
      case TK::F64: return "double";
      case TK::Void: return "void";
      case TK::Ptr: case TK::Str: case TK::Space: case TK::Handle:
      case TK::Iter: case TK::Coord: case TK::Tensor:
        return P_;
      default: return "i64";
    }
  }

  static bool isFloat(const Value* v) {
    return v && v->ty && v->ty->kind == TK::F64;
  }

  static std::string fpLiteral(double v) {
    if (!std::isfinite(v)) {
      uint64_t bits = 0;
      std::memcpy(&bits, &v, sizeof(bits));
      std::ostringstream o;
      o << "0x" << std::hex << std::setw(16) << std::setfill('0') << bits;
      return o.str();
    }
    std::ostringstream o;
    o << std::setprecision(17) << std::scientific << v;
    return o.str();
  }

  std::string arrayType(const Global* g) const {
    if (!g->data.empty())
      return "[" + std::to_string(g->data.size()) + " x i8]";
    if (!g->words.empty())
      return "[" + std::to_string(g->words.size()) + " x i64]";
    return "[1 x i64]";
  }

  std::string globalRef(const Global* g) const {
    const std::string sym = "@" + g->symbol;
    if (!typed_) return sym;  // opaque ptr: the symbol itself is a ptr
    return "bitcast (" + arrayType(g) + "* " + sym + " to i8*)";
  }

  std::string operand(Value* v) const {
    if (!v) return "0";
    if (v->isConstant()) {
      if (v->isUndef) return isFloat(v) ? "0.0" : "0";
      if (isFloat(v)) return fpLiteral(v->fval);
      return std::to_string(v->ival);
    }
    if (v->isGlobal()) return globalRef(static_cast<const Global*>(v));
    return "%v" + std::to_string(v->id);
  }

  std::string typeOf(Value* v) const { return T(v ? v->ty : nullptr); }

  /// Type + value, for call arguments, stores, selects and returns.
  std::string typed(Value* v) const { return typeOf(v) + " " + operand(v); }

  std::string tmp() { return "%t" + std::to_string(tmpCounter_++); }
  std::string blockLabel(const BasicBlock* bb) const {
    return "bb" + std::to_string(fnIndex_) + "_" + std::to_string(bb->id);
  }
  std::string labelRef(const BasicBlock* bb) const {
    return "%" + blockLabel(bb);
  }
  void line(const std::string& s) { os_ << "  " << s << "\n"; }

  // ---- module-level emission --------------------------------------------

  void collectDeclarations() {
    for (Function* f : m_.functions)
      for (BasicBlock* bb : f->blocks)
        for (Inst* i : bb->insts) {
          if (i->op != Op::Call) continue;
          if (m_.getFunction(i->callee)) continue;  // defined in this module
          if (declarations_.count(i->callee)) continue;
          std::ostringstream sig;
          sig << "declare " << T(i->ty) << " @" << i->callee << "(";
          for (std::size_t k = 0; k < i->args.size(); ++k) {
            if (k) sig << ", ";
            sig << typeOf(i->args[k]);
          }
          sig << ")";
          declarations_[i->callee] = sig.str();
        }
  }

  void emitGlobals() {
    for (Global* g : m_.globals) {
      os_ << "@" << g->symbol << " = global ";
      if (!g->data.empty()) {
        os_ << "[" << g->data.size() << " x i8] c\"";
        char buf[8];
        for (unsigned char c : g->data) {
          std::snprintf(buf, sizeof(buf), "\\%02X", (unsigned)c);
          os_ << buf;
        }
        os_ << "\", align 8\n";
      } else if (!g->words.empty()) {
        os_ << "[" << g->words.size() << " x i64] [";
        for (std::size_t k = 0; k < g->words.size(); ++k) {
          if (k) os_ << ", ";
          os_ << "i64 " << g->words[k];
        }
        os_ << "], align 8\n";
      } else {
        os_ << "[1 x i64] [i64 0], align 8\n";
      }
      ++stats_.globals;
    }
    os_ << "\n";
  }

  // ---- function emission -------------------------------------------------

  void emitWordsCopy(const std::string& dst, const std::string& src,
                     int64_t bytes) {
    const int64_t words = (std::max<int64_t>(8, bytes) + 7) / 8;
    for (int64_t w = 0; w < words; ++w) {
      std::string dp = dst, sp = src;
      if (w != 0) {
        const std::string d = tmp(), s = tmp();
        line(d + " = getelementptr i8, " + P_ + " " + dst + ", i64 " +
             std::to_string(w * 8));
        line(s + " = getelementptr i8, " + P_ + " " + src + ", i64 " +
             std::to_string(w * 8));
        dp = d;
        sp = s;
      }
      const std::string v = tmp();
      line(v + " = load i64, " + P_ + " " + sp);
      line("store i64 " + v + ", " + P_ + " " + dp);
    }
  }

  void emitFunction(Function& fn) {
    const std::string retTy =
        (fn.hasSret || !fn.ret || fn.ret->isVoid()) ? "void" : T(fn.ret);
    os_ << "define " << retTy << " @" << fn.linkageName << "(";
    for (std::size_t k = 0; k < fn.args.size(); ++k) {
      if (k) os_ << ", ";
      os_ << typeOf(fn.args[k]) << " %v" << fn.args[k]->id;
    }
    os_ << ") {\n";

    // Hoist every frame slot into the entry block (see file header).
    std::vector<Inst*> slots;
    for (BasicBlock* bb : fn.blocks)
      for (Inst* i : bb->insts)
        if (i->op == Op::Slot) slots.push_back(i);

    for (BasicBlock* bb : fn.blocks) {
      os_ << blockLabel(bb) << ":\n";
      if (bb == fn.entry)
        for (Inst* s : slots)
          line("%v" + std::to_string(s->id) + " = alloca i8, i64 " +
               std::to_string(std::max<int64_t>(8, s->imm)) + ", align 8");
      for (Inst* i : bb->insts) {
        if (i->op == Op::Slot) continue;
        emitInst(i, fn);
        ++stats_.instructions;
      }
    }
    os_ << "}\n\n";
  }

  void emitInst(Inst* i, Function& fn) {
    const std::string res = "%v" + std::to_string(i->id);
    const std::string ty = T(i->ty);
    const auto a0 = [&]() { return i->args.size() > 0 ? i->args[0] : nullptr; };
    const auto a1 = [&]() { return i->args.size() > 1 ? i->args[1] : nullptr; };
    const auto a2 = [&]() { return i->args.size() > 2 ? i->args[2] : nullptr; };
    const auto bin = [&](const char* op, const std::string& t) {
      line(res + " = " + op + " " + t + " " + operand(a0()) + ", " +
           operand(a1()));
    };
    const auto cmp = [&](const char* op, const std::string& t, bool fp) {
      const std::string c = tmp();
      line(c + " = " + (fp ? std::string("fcmp ") : std::string("icmp ")) +
           op + " " + t + " " + operand(a0()) + ", " + operand(a1()));
      line(res + " = zext i1 " + c + " to i64");
    };

    switch (i->op) {
      case Op::Undef:
        return;
      case Op::Slot:
        return;  // hoisted to the entry block
      case Op::Load:
        line(res + " = load " + ty + ", " + P_ + " " + operand(a0()));
        return;
      case Op::Store:
        line("store " + typed(a1()) + ", " + P_ + " " + operand(a0()));
        return;
      case Op::GEP: {
        std::string off = operand(a1());
        if (i->imm != 1) {
          const std::string t = tmp();
          line(t + " = mul i64 " + off + ", " + std::to_string(i->imm));
          off = t;
        }
        line(res + " = getelementptr i8, " + P_ + " " + operand(a0()) +
             ", i64 " + off);
        return;
      }
      case Op::Copy:
        emitWordsCopy(operand(a0()), operand(a1()), i->imm);
        return;

      case Op::Add: bin("add", "i64"); return;
      case Op::Sub: bin("sub", "i64"); return;
      case Op::Mul: bin("mul", "i64"); return;
      case Op::Div: bin("sdiv", "i64"); return;
      case Op::Rem: bin("srem", "i64"); return;
      case Op::Shl: bin("shl", "i64"); return;
      case Op::Shr: bin("ashr", "i64"); return;
      case Op::And: bin("and", "i64"); return;
      case Op::Or:  bin("or", "i64"); return;
      case Op::Xor: bin("xor", "i64"); return;
      case Op::Neg:
        line(res + " = sub i64 0, " + operand(a0()));
        return;
      case Op::Not:
        line(res + " = xor i64 " + operand(a0()) + ", -1");
        return;

      case Op::FAdd: bin("fadd", "double"); return;
      case Op::FSub: bin("fsub", "double"); return;
      case Op::FMul: bin("fmul", "double"); return;
      case Op::FDiv: bin("fdiv", "double"); return;
      case Op::FNeg:
        line(res + " = fneg double " + operand(a0()));
        return;
      case Op::I2F:
        line(res + " = sitofp i64 " + operand(a0()) + " to double");
        return;
      case Op::F2I:
        // NOTE: LLVM's fptosi is poison for NaN / out-of-range values, while
        // the native backend's cvttsd2si yields INT64_MIN. Documented as a
        // known semantic difference of the LLVM path.
        line(res + " = fptosi double " + operand(a0()) + " to i64");
        return;

      case Op::ICmpEQ: cmp("eq", "i64", false); return;
      case Op::ICmpNE: cmp("ne", "i64", false); return;
      case Op::ICmpLT: cmp("slt", "i64", false); return;
      case Op::ICmpLE: cmp("sle", "i64", false); return;
      case Op::ICmpGT: cmp("sgt", "i64", false); return;
      case Op::ICmpGE: cmp("sge", "i64", false); return;
      case Op::FCmpEQ: cmp("oeq", "double", true); return;
      case Op::FCmpNE: cmp("one", "double", true); return;
      case Op::FCmpLT: cmp("olt", "double", true); return;
      case Op::FCmpLE: cmp("ole", "double", true); return;
      case Op::FCmpGT: cmp("ogt", "double", true); return;
      case Op::FCmpGE: cmp("oge", "double", true); return;

      case Op::Phi: {
        std::ostringstream o;
        o << res << " = phi " << ty << " ";
        for (std::size_t k = 0;
             k < i->args.size() && k < i->phiPreds.size(); ++k) {
          if (k) o << ", ";
          o << "[ " << operand(i->args[k]) << ", " << labelRef(i->phiPreds[k])
            << " ]";
        }
        line(o.str());
        ++stats_.phiCopies;
        return;
      }
      case Op::Select: {
        const std::string c = tmp();
        line(c + " = icmp ne i64 " + operand(a0()) + ", 0");
        line(res + " = select i1 " + c + ", " + typed(a1()) + ", " +
             typed(a2()));
        return;
      }
      case Op::Call: {
        const bool hasResult = i->ty && !i->ty->isVoid();
        std::ostringstream o;
        if (hasResult) o << res << " = ";
        o << "call " << T(i->ty) << " @" << i->callee << "(";
        for (std::size_t k = 0; k < i->args.size(); ++k) {
          if (k) o << ", ";
          o << typed(i->args[k]);
        }
        o << ")";
        line(o.str());
        ++stats_.calls;
        return;
      }
      case Op::Br:
        line("br label " + labelRef(i->targets[0]));
        return;
      case Op::CondBr: {
        const std::string c = tmp();
        line(c + " = icmp ne i64 " + operand(a0()) + ", 0");
        line("br i1 " + c + ", label " + labelRef(i->targets[0]) +
             ", label " + labelRef(i->targets[1]));
        return;
      }
      case Op::Ret: {
        if (fn.hasSret && !fn.args.empty() && !i->args.empty()) {
          emitWordsCopy(operand(fn.args[0]), operand(i->args[0]),
                        fn.ret ? fn.ret->sizeBytes() : 8);
          line("ret void");
        } else if (i->args.empty()) {
          line("ret void");
        } else {
          line("ret " + typed(i->args[0]));
        }
        return;
      }
    }
  }

  Module& m_;
  std::ostringstream& os_;
  CodegenStats& stats_;
  std::string P_;
  bool typed_;
  std::map<std::string, std::string> declarations_;
  uint32_t fnIndex_ = 0;
  uint32_t tmpCounter_ = 0;
};

}  // namespace

CodegenResult emitLLVMIR(Module& m, bool typedPointers, CompileStats* stats) {
  (void)stats;
  CodegenResult result;
  std::ostringstream os;
  LLVMIRBuilder b(m, os, result.stats, typedPointers);
  b.run();
  result.asmText = os.str();
  return result;
}

}  // namespace smlc
