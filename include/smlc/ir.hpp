//===----------------------------------------------------------------------===//
// ir.hpp - Typed SSA intermediate representation.
//
// The IR is a conventional three-address SSA form in the tradition of
// Cytron et al. (1991) and LLVM (Lattner & Adve, 2004). Aggregates are not
// first-class SSA values: they live in memory and are referenced by `ptr`
// values, which mirrors the System V AMD64 classification of large structs and
// keeps the register allocator's value classes simple (GPR vs SSE).
//
// Pipeline position:  AST --IRGenerator--> non-SSA IR --Mem2Reg--> SSA IR
//                     --optimization passes--> SSA IR --backend--> x86-64
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/front.hpp"

#include <map>
#include <set>
#include <unordered_set>

namespace smlc {

//===----------------------------------------------------------------------===//
// Instruction set
//===----------------------------------------------------------------------===//

enum class Op : uint16_t {
  Undef,
  Slot,       // dst:ptr = address of a frame slot of `imm` bytes
  Load,       // dst = *args[0]
  Store,      // *args[0] = args[1]                       (no result)
  GEP,        // dst:ptr = args[0] + args[1] * imm
  Copy,       // memcpy `imm` bytes from args[1] to args[0] (no result)
  Add, Sub, Mul, Div, Rem, Neg, Shl, Shr, And, Or, Xor, Not,
  FAdd, FSub, FMul, FDiv, FNeg,
  ICmpEQ, ICmpNE, ICmpLT, ICmpLE, ICmpGT, ICmpGE,
  FCmpEQ, FCmpNE, FCmpLT, FCmpLE, FCmpGT, FCmpGE,
  I2F, F2I,
  Phi,        // args[i] corresponds to phiPreds[i]
  Select,     // cond ? t : f
  Call,       // callee(args...), may return void
  Br,         // unconditional branch to targets[0]
  CondBr,     // args[0] ? targets[0] : targets[1]
  Ret,        // return args[0] (void if empty)
};

bool isTerminator(Op op);
bool isCommutative(Op op);
bool isCompare(Op op);
bool isFloatOp(Op op);
bool hasSideEffects(Op op);
const char* opName(Op op);

//===----------------------------------------------------------------------===//
// Values
//===----------------------------------------------------------------------===//

enum class VK : uint8_t { Inst, Arg, Global, Const };

struct Inst;

struct Value {
  VK vk = VK::Inst;
  uint32_t id = 0;
  const Type* ty = nullptr;
  std::string name;              // pretty-print name (e.g. "%12", "@sym")

  // Constant payload (VK::Const)
  int64_t ival = 0;
  double fval = 0.0;
  std::string_view str;
  bool isUndef = false;
  bool isString = false;

  // Global payload (VK::Global)
  std::string symbol;
  std::vector<int64_t> words;    // 64-bit initializer words for data sections
  std::string data;              // byte initializer for string literals

  // Use-def edges are rebuilt wholesale after each pass; this avoids the
  // classic correctness hazard of incrementally maintained use lists.
  std::vector<Inst*> users;

  bool isConstant() const { return vk == VK::Const; }
  bool isGlobal() const { return vk == VK::Global; }
  bool isInstruction() const { return vk == VK::Inst; }
};

struct BasicBlock;
struct Function;

struct Inst : Value {
  Op op = Op::Undef;
  BasicBlock* parent = nullptr;
  uint32_t order = 0;           // linearized program order within the function
  std::vector<Value*> args;
  std::vector<BasicBlock*> phiPreds;
  std::vector<BasicBlock*> targets;
  std::string callee;           // linkage symbol for Op::Call
  int64_t imm = 0;              // byte size / element scale
  bool volatile_ = false;       // never removed by DCE

  Inst() { vk = VK::Inst; }

  void setArg(std::size_t i, Value* v) { args[i] = v; }
  void replaceAllUsesWith(Value* v);
  bool isTerminator() const { return smlc::isTerminator(op); }
  bool isPhi() const { return op == Op::Phi; }
};

struct Argument : Value {
  uint32_t index = 0;
  Argument() { vk = VK::Arg; }
};

struct Global : Value {
  Global() { vk = VK::Global; }
};

//===----------------------------------------------------------------------===//
// Control-flow graph
//===----------------------------------------------------------------------===//

struct BasicBlock {
  uint32_t id = 0;
  std::string name;
  Function* fn = nullptr;
  std::vector<Inst*> insts;
  std::vector<BasicBlock*> preds;
  std::vector<BasicBlock*> succs;
  bool reachable = true;
  uint32_t order = 0;           // position in the linearized block order

  Inst* terminator() const {
    return insts.empty() ? nullptr : insts.back();
  }
  void append(Inst* i) {
    i->parent = this;
    insts.push_back(i);
  }
};

struct Function {
  std::string name;
  std::string linkageName;
  const Type* ret = nullptr;
  bool hasSret = false;
  bool external = false;
  bool exported = false;
  std::vector<Argument*> args;   // hidden sret pointer is args[0] when present
  std::vector<BasicBlock*> blocks;
  BasicBlock* entry = nullptr;
  struct Module* module = nullptr;
  uint32_t nextValueId = 1;
  uint32_t nextBlockId = 0;
  uint32_t maxCallArgs = 0;

  BasicBlock* createBlock(std::string name);
  void rebuildCFG();
  void rebuildUses();
  void linearize();
  void eraseInst(Inst* i);
  void removeBlock(BasicBlock* bb);
  Inst* appendInst(BasicBlock* bb, Inst* i);
  std::vector<BasicBlock*> reversePostorder() const;
  uint32_t instructionCount() const;
};

struct Module {
  Module(Region& r, TypeContext& t, SemanticInfo& s)
      : region(r), types(t), sema(s) {}
  Region& region;
  TypeContext& types;
  SemanticInfo& sema;
  std::vector<Function*> functions;
  std::vector<Global*> globals;
  std::unordered_map<std::string, Function*> byLinkage;
  std::vector<Value*> constPool;
  std::map<int64_t, Value*> intConsts;
  std::map<uint64_t, Value*> floatConsts;  // keyed by bit pattern
  std::map<std::string_view, Value*> strConsts;

  Value* constI(int64_t v);
  Value* constF(double v);
  Value* constStr(std::string_view s);
  Value* undef(const Type* ty);
  Global* global(std::string symbol, const Type* ty);
  Function* getFunction(const std::string& linkage);

 private:
  friend struct IRBuilder;
  uint32_t nextConstId_ = 1000000;
};

//===----------------------------------------------------------------------===//
// IR builder
//===----------------------------------------------------------------------===//

class IRBuilder {
 public:
  IRBuilder(Module& m, Function& fn) : m_(m), fn_(fn) {}
  void setBlock(BasicBlock* bb) { bb_ = bb; }
  BasicBlock* block() const { return bb_; }
  Function& function() const { return fn_; }
  Module& module() const { return m_; }

  Inst* emit(Op op, const Type* ty, std::vector<Value*> args = {},
             std::string callee = {}, int64_t imm = 0);
  Value* i64(int64_t v) { return m_.constI(v); }
  Value* f64(double v) { return m_.constF(v); }
  Value* str(std::string_view v) { return m_.constStr(v); }

  Inst* slot(uint32_t bytes);
  Inst* load(const Type* ty, Value* ptr);
  Inst* store(Value* ptr, Value* val);
  Inst* gep(Value* base, Value* index, int64_t scale = 8);
  Inst* copy(Value* dst, Value* src, uint32_t bytes);
  Inst* call(const std::string& sym, const Type* retTy,
             std::vector<Value*> args);
  Inst* br(BasicBlock* to);
  Inst* condBr(Value* cond, BasicBlock* t, BasicBlock* f);
  Inst* ret(Value* v = nullptr);
  Inst* phi(const Type* ty);

 private:
  Module& m_;
  Function& fn_;
  BasicBlock* bb_ = nullptr;
};

//===----------------------------------------------------------------------===//
// Dominator tree (Lengauer & Tarjan, TOPLAS 1979)
//===----------------------------------------------------------------------===//

class DominatorTree {
 public:
  explicit DominatorTree(Function& fn) : fn_(fn) { compute(); }
  void compute();
  bool dominates(BasicBlock* a, BasicBlock* b) const;
  BasicBlock* idom(BasicBlock* b) const;
  const std::vector<BasicBlock*>& children(BasicBlock* b) const {
    return children_[index_.at(b)];
  }
  const std::vector<BasicBlock*>& blocks() const { return vertex_; }
  uint32_t dfsIn(BasicBlock* b) const { return dfsNum_[index_.at(b)]; }

 private:
  int eval(int v);
  void compress(int v);
  void link(int v, int w) { ancestor_[w] = v; }

  Function& fn_;
  std::unordered_map<BasicBlock*, uint32_t> index_;
  std::vector<BasicBlock*> vertex_;   // DFS order: vertex_[dfnum] = block
  std::vector<int> dfsNum_, parent_, semi_, idom_, ancestor_, label_;
  std::vector<int> tin_, tout_;      // Euler intervals of the dominator tree
  std::vector<std::vector<int>> bucket_;
  std::vector<std::vector<BasicBlock*>> children_;
  int n_ = 0;
  int dfsCounter_ = 0;
  int timer_ = 0;

  void dfs(BasicBlock* b, int parent);
};

/// Dominance frontier, computed from the dominator tree using the standard
/// bottom-up formulation of Cytron et al. (1991).
class DominanceFrontier {
 public:
  DominanceFrontier(Function& fn, const DominatorTree& dt);
  const std::vector<BasicBlock*>& of(BasicBlock* b) const {
    static const std::vector<BasicBlock*> empty;
    auto it = df_.find(b);
    return it == df_.end() ? empty : it->second;
  }

 private:
  std::unordered_map<BasicBlock*, std::vector<BasicBlock*>> df_;
};

//===----------------------------------------------------------------------===//
// SSA construction (promotion of stack slots, Cytron et al. 1991)
//===----------------------------------------------------------------------===//

struct Mem2RegResult {
  uint32_t slotsPromoted = 0;
  uint32_t phisInserted = 0;
  uint32_t loadsRemoved = 0;
  uint32_t storesRemoved = 0;
};

Mem2RegResult runMem2Reg(Function& fn, CompileStats* stats = nullptr);

//===----------------------------------------------------------------------===//
// Verification and printing
//===----------------------------------------------------------------------===//

struct VerifierResult {
  std::vector<std::string> errors;
  bool ok() const { return errors.empty(); }
};

VerifierResult verifyModule(Module& m);
void printModule(std::ostream& os, Module& m);
void printFunction(std::ostream& os, Function& fn);
std::string valueName(const Value* v);

//===----------------------------------------------------------------------===//
// AST -> IR lowering
//===----------------------------------------------------------------------===//

class IRGenerator {
 public:
  IRGenerator(Module& m, AstModule& ast, DiagnosticEngine& diags)
      : m_(m), ast_(ast), d_(diags) {}

  bool generate();

 private:
  struct Binding {
    Value* ptr = nullptr;   // frame slot address for scalars and aggregates
    const Type* type = nullptr;
    bool isAggregate = false;
    bool isDirect = false;  // reading yields `ptr` itself (global descriptor)
    bool mutable_ = false;
  };
  struct LoopCtx {
    BasicBlock* cond = nullptr;
    BasicBlock* body = nullptr;
    BasicBlock* end = nullptr;
    BasicBlock* header = nullptr;  // for `continue`
  };

  void declareGlobals();
  void createFunctionShell(FnInfo* fn);
  void fillFunction(FnInfo* fn, Function* f);
  void branchTo(BasicBlock* to);
  void startFreshBlock(const char* tag);
  Value* lowerExpr(Expr* e);
  Value* lowerAggregate(Expr* e);
  Value* lowerIndexPtr(Expr* e);
  Value* lowerMemberPtr(Expr* e);
  Value* asF64(Value* v, const Type* ty);
  Value* asI64(Value* v, const Type* ty);
  /// Lower an expression and insert the i64 -> f64 conversion when the
  /// declared/expected type demands it. Without this, an integer literal
  /// assigned to an f64 slot would be stored as a raw f64 bit pattern.
  Value* lowerCoerced(Expr* e, const Type* target);
  Value* lowerBuiltin(Expr* e);
  Value* lowerCall(Expr* e);
  Value* lowerShortCircuit(Expr* e);
  Value* materializeFrom(Value* srcPtr, const Type* aggTy);
  void storeAggregate(Value* dstPtr, Value* srcPtr, const Type* ty);
  void storeScalar(Value* ptr, Value* v, const Type* ty);
  void lowerStmt(Stmt* s);
  void lowerBlock(Stmt* s);

  Global* spaceGlobal(const SpaceInfo* s);
  const SpaceInfo* resolveSpace(const Type* ty);
  std::string runtimeName(const std::string& suffix) const {
    return "sml_" + suffix;
  }

  Module& m_;
  AstModule& ast_;
  DiagnosticEngine& d_;
  SemanticInfo* sema_ = nullptr;  // set in generate() from m_.sema
  IRBuilder* b_ = nullptr;
  Function* cur_ = nullptr;
  std::vector<std::unordered_map<std::string_view, Binding>> scopes_;
  std::vector<LoopCtx> loops_;
  std::unordered_map<const SpaceInfo*, Global*> spaceGlobals_;
  std::unordered_map<FnInfo*, Function*> fnMap_;
  Value* sret_ = nullptr;
  const Type* curRet_ = nullptr;

  void pushScope() { scopes_.emplace_back(); }
  void popScope() { scopes_.pop_back(); }
  Binding* lookup(std::string_view name);
};

}  // namespace smlc
