//===----------------------------------------------------------------------===//
// ir.cpp - SSA IR core, dominator analysis, mem2reg, verifier, printer.
//===----------------------------------------------------------------------===//

#include "smlc/ir.hpp"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace smlc {

//===----------------------------------------------------------------------===//
// Opcode metadata
//===----------------------------------------------------------------------===//

bool isTerminator(Op op) { return op == Op::Br || op == Op::CondBr || op == Op::Ret; }
bool isCommutative(Op op) {
  switch (op) {
    case Op::Add: case Op::Mul: case Op::And: case Op::Or: case Op::Xor:
    case Op::FAdd: case Op::FMul:
    case Op::ICmpEQ: case Op::ICmpNE: case Op::FCmpEQ: case Op::FCmpNE:
      return true;
    default: return false;
  }
}
bool isCompare(Op op) {
  return (op >= Op::ICmpEQ && op <= Op::ICmpGE) ||
         (op >= Op::FCmpEQ && op <= Op::FCmpGE);
}
bool isFloatOp(Op op) {
  switch (op) {
    case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
    case Op::FNeg: case Op::I2F: case Op::F2I:
    case Op::FCmpEQ: case Op::FCmpNE: case Op::FCmpLT:
    case Op::FCmpLE: case Op::FCmpGT: case Op::FCmpGE:
      return true;
    default: return false;
  }
}
bool hasSideEffects(Op op) {
  switch (op) {
    case Op::Store: case Op::Copy: case Op::Call: case Op::Br:
    case Op::CondBr: case Op::Ret:
      return true;
    default: return false;
  }
}

const char* opName(Op op) {
  switch (op) {
    case Op::Undef: return "undef";
    case Op::Slot: return "slot";
    case Op::Load: return "load";
    case Op::Store: return "store";
    case Op::GEP: return "gep";
    case Op::Copy: return "copy";
    case Op::Add: return "add";            case Op::Sub: return "sub";
    case Op::Mul: return "mul";            case Op::Div: return "div";
    case Op::Rem: return "rem";            case Op::Neg: return "neg";
    case Op::Shl: return "shl";            case Op::Shr: return "shr";
    case Op::And: return "and";            case Op::Or: return "or";
    case Op::Xor: return "xor";            case Op::Not: return "not";
    case Op::FAdd: return "fadd";          case Op::FSub: return "fsub";
    case Op::FMul: return "fmul";          case Op::FDiv: return "fdiv";
    case Op::FNeg: return "fneg";
    case Op::ICmpEQ: return "icmp.eq";     case Op::ICmpNE: return "icmp.ne";
    case Op::ICmpLT: return "icmp.lt";     case Op::ICmpLE: return "icmp.le";
    case Op::ICmpGT: return "icmp.gt";     case Op::ICmpGE: return "icmp.ge";
    case Op::FCmpEQ: return "fcmp.eq";     case Op::FCmpNE: return "fcmp.ne";
    case Op::FCmpLT: return "fcmp.lt";     case Op::FCmpLE: return "fcmp.le";
    case Op::FCmpGT: return "fcmp.gt";     case Op::FCmpGE: return "fcmp.ge";
    case Op::I2F: return "i2f";            case Op::F2I: return "f2i";
    case Op::Phi: return "phi";            case Op::Select: return "select";
    case Op::Call: return "call";          case Op::Br: return "br";
    case Op::CondBr: return "condbr";      case Op::Ret: return "ret";
  }
  return "?";
}

//===----------------------------------------------------------------------===//
// Module / constants
//===----------------------------------------------------------------------===//

Value* Module::constI(int64_t v) {
  auto it = intConsts.find(v);
  if (it != intConsts.end()) return it->second;
  Value* c = region.make<Value>();
  c->vk = VK::Const;
  c->id = nextConstId_++;
  c->ty = types.i64Ty();
  c->ival = v;
  c->name = std::to_string(v);
  constPool.push_back(c);
  intConsts.emplace(v, c);
  return c;
}

Value* Module::constF(double v) {
  uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  auto it = floatConsts.find(bits);
  if (it != floatConsts.end()) return it->second;
  Value* c = region.make<Value>();
  c->vk = VK::Const;
  c->id = nextConstId_++;
  c->ty = types.f64Ty();
  c->fval = v;
  std::ostringstream os;
  os << std::setprecision(17) << v;
  c->name = os.str();
  constPool.push_back(c);
  floatConsts.emplace(bits, c);
  return c;
}

Value* Module::constStr(std::string_view s) {
  auto it = strConsts.find(s);
  if (it != strConsts.end()) return it->second;
  const std::string_view key = region.intern(s);
  Global* g = region.make<Global>();
  g->symbol = "sml_str_" + std::to_string(strConsts.size());
  g->ty = types.strTy();
  g->id = nextConstId_++;
  g->name = "@" + g->symbol;
  g->isString = true;
  g->data.assign(key.begin(), key.end());
  g->data.push_back('\0');
  g->str = key;
  globals.push_back(g);
  strConsts.emplace(key, g);
  return g;
}

Value* Module::undef(const Type* ty) {
  Value* c = region.make<Value>();
  c->vk = VK::Const;
  c->id = nextConstId_++;
  c->ty = ty;
  c->isUndef = true;
  c->name = "undef";
  constPool.push_back(c);
  return c;
}

Global* Module::global(std::string symbol, const Type* ty) {
  for (Global* g : globals)
    if (g->symbol == symbol) return g;
  Global* g = region.make<Global>();
  g->symbol = std::move(symbol);
  g->ty = ty;
  g->id = nextConstId_++;
  g->name = "@" + g->symbol;
  globals.push_back(g);
  return g;
}

Function* Module::getFunction(const std::string& linkage) {
  auto it = byLinkage.find(linkage);
  return it == byLinkage.end() ? nullptr : it->second;
}

//===----------------------------------------------------------------------===//
// Function / CFG
//===----------------------------------------------------------------------===//

BasicBlock* Function::createBlock(std::string name) {
  BasicBlock* bb = module->region.make<BasicBlock>();
  bb->id = nextBlockId++;
  bb->name = name.empty() ? "bb" + std::to_string(bb->id) : std::move(name);
  bb->fn = this;
  blocks.push_back(bb);
  if (!entry) entry = bb;
  return bb;
}

Inst* Function::appendInst(BasicBlock* bb, Inst* i) {
  i->vk = VK::Inst;
  i->id = nextValueId++;
  i->parent = bb;
  i->name = "%" + std::to_string(i->id);
  bb->append(i);
  return i;
}

uint32_t Function::instructionCount() const {
  uint32_t n = 0;
  for (BasicBlock* bb : blocks) n += uint32_t(bb->insts.size());
  return n;
}

void Function::rebuildCFG() {
  for (BasicBlock* bb : blocks) {
    bb->preds.clear();
    bb->succs.clear();
  }
  for (BasicBlock* bb : blocks) {
    const Inst* t = bb->terminator();
    std::vector<BasicBlock*> succ;
    if (t) {
      for (BasicBlock* s : t->targets) succ.push_back(s);
    }
    for (BasicBlock* s : succ) {
      if (std::find(bb->succs.begin(), bb->succs.end(), s) == bb->succs.end())
        bb->succs.push_back(s);
      if (std::find(s->preds.begin(), s->preds.end(), bb) == s->preds.end())
        s->preds.push_back(bb);
    }
  }
}

void Function::rebuildUses() {
  for (Value* v : module->constPool) v->users.clear();
  for (Global* g : module->globals) g->users.clear();
  for (Argument* a : args) a->users.clear();
  for (BasicBlock* bb : blocks)
    for (Inst* i : bb->insts) {
      i->users.clear();
    }
  auto add = [](Value* v, Inst* user) {
    if (!v) return;
    if (std::find(v->users.begin(), v->users.end(), user) == v->users.end())
      v->users.push_back(user);
  };
  for (BasicBlock* bb : blocks)
    for (Inst* i : bb->insts)
      for (Value* a : i->args) add(a, i);
}

void Function::linearize() {
  uint32_t pos = 0;
  uint32_t blk = 0;
  for (BasicBlock* bb : blocks) {
    bb->order = blk++;
    for (Inst* i : bb->insts) i->order = pos++;
  }
}

void Function::eraseInst(Inst* i) {
  if (!i || !i->parent) return;
  auto& v = i->parent->insts;
  auto it = std::find(v.begin(), v.end(), i);
  if (it != v.end()) v.erase(it);
  i->parent = nullptr;
}

void Function::removeBlock(BasicBlock* bb) {
  auto it = std::find(blocks.begin(), blocks.end(), bb);
  if (it != blocks.end()) blocks.erase(it);
  rebuildCFG();
}

std::vector<BasicBlock*> Function::reversePostorder() const {
  std::vector<BasicBlock*> out;
  std::unordered_set<BasicBlock*> seen;
  std::function<void(BasicBlock*)> walk = [&](BasicBlock* b) {
    if (!b || seen.count(b)) return;
    seen.insert(b);
    out.push_back(b);
    for (BasicBlock* s : b->succs) walk(s);
  };
  walk(entry);
  std::reverse(out.begin(), out.end());
  return out;
}

void Inst::replaceAllUsesWith(Value* v) {
  if (v == this) return;
  std::vector<Inst*> snapshot = users;
  for (Inst* u : snapshot) {
    for (std::size_t i = 0; i < u->args.size(); ++i)
      if (u->args[i] == this) u->args[i] = v;
    if (std::find(v->users.begin(), v->users.end(), u) == v->users.end())
      v->users.push_back(u);
  }
  users.clear();
}

//===----------------------------------------------------------------------===//
// IRBuilder
//===----------------------------------------------------------------------===//

Inst* IRBuilder::emit(Op op, const Type* ty, std::vector<Value*> args,
                      std::string callee, int64_t imm) {
  Inst* i = m_.region.make<Inst>();
  i->op = op;
  i->ty = ty;
  i->args = std::move(args);
  i->callee = std::move(callee);
  i->imm = imm;
  i->volatile_ = (op == Op::Call || op == Op::Store || op == Op::Copy);
  if (op == Op::Call) fn_.maxCallArgs = std::max<uint32_t>(
      fn_.maxCallArgs, uint32_t(i->args.size()));
  return fn_.appendInst(bb_, i);
}

Inst* IRBuilder::slot(uint32_t bytes) {
  return emit(Op::Slot, m_.types.ptrTy(), {}, {}, int64_t(bytes));
}
Inst* IRBuilder::load(const Type* ty, Value* ptr) {
  return emit(Op::Load, ty, {ptr});
}
Inst* IRBuilder::store(Value* ptr, Value* val) {
  return emit(Op::Store, m_.types.voidTy(), {ptr, val});
}
Inst* IRBuilder::gep(Value* base, Value* index, int64_t scale) {
  return emit(Op::GEP, m_.types.ptrTy(), {base, index}, {}, scale);
}
Inst* IRBuilder::copy(Value* dst, Value* src, uint32_t bytes) {
  return emit(Op::Copy, m_.types.voidTy(), {dst, src}, {}, int64_t(bytes));
}
Inst* IRBuilder::call(const std::string& sym, const Type* retTy,
                      std::vector<Value*> args) {
  return emit(Op::Call, retTy, std::move(args), sym);
}
Inst* IRBuilder::br(BasicBlock* to) {
  Inst* i = emit(Op::Br, m_.types.voidTy(), {});
  i->targets = {to};
  return i;
}
Inst* IRBuilder::condBr(Value* cond, BasicBlock* t, BasicBlock* f) {
  Inst* i = emit(Op::CondBr, m_.types.voidTy(), {cond});
  i->targets = {t, f};
  return i;
}
Inst* IRBuilder::ret(Value* v) {
  return emit(Op::Ret, m_.types.voidTy(), v ? std::vector<Value*>{v}
                                            : std::vector<Value*>{});
}
Inst* IRBuilder::phi(const Type* ty) {
  return emit(Op::Phi, ty, {});
}

//===----------------------------------------------------------------------===//
// DominatorTree - Lengauer & Tarjan (TOPLAS 1(1):121-141, 1979)
//===----------------------------------------------------------------------===//

void DominatorTree::dfs(BasicBlock* b, int par) {
  // Vertex numbers are DFS numbers. All auxiliary arrays (semi, parent,
  // ancestor, label, bucket, idom, tin, tout, children) are indexed by the
  // same DFS number; mixing block indices with DFS numbers here is a classic
  // source of silently wrong dominator trees.
  const int v = ++dfsCounter_;
  index_[b] = uint32_t(v);
  vertex_[v] = b;
  parent_[v] = par;
  semi_[v] = v;
  label_[v] = v;
  ancestor_[v] = 0;
  for (BasicBlock* succ : b->succs) {
    if (index_.count(succ)) continue;
    dfs(succ, v);
  }
}

void DominatorTree::compress(int v) {
  const int a = ancestor_[v];
  if (a == 0) return;
  if (ancestor_[a] != 0) {
    compress(a);
    if (semi_[label_[a]] < semi_[label_[v]]) label_[v] = label_[a];
    ancestor_[v] = ancestor_[a];
  }
}

int DominatorTree::eval(int v) {
  if (ancestor_[v] == 0) return label_[v];
  compress(v);
  return label_[v];
}

void DominatorTree::compute() {
  const int n = int(fn_.blocks.size());
  n_ = n;
  dfsCounter_ = 0;
  timer_ = 0;
  index_.clear();
  vertex_.assign(n + 1, nullptr);
  dfsNum_.assign(n + 1, 0);
  parent_.assign(n + 1, 0);
  semi_.assign(n + 1, 0);
  idom_.assign(n + 1, 0);
  ancestor_.assign(n + 1, 0);
  label_.assign(n + 1, 0);
  bucket_.assign(n + 1, {});
  children_.assign(n + 1, {});
  tin_.assign(n + 1, 0);
  tout_.assign(n + 1, 0);

  fn_.rebuildCFG();
  dfs(fn_.entry, 0);

  for (int i = dfsCounter_; i >= 2; --i) {
    BasicBlock* w = vertex_[i];
    for (BasicBlock* p : w->preds) {
      auto pit = index_.find(p);
      if (pit == index_.end()) continue;  // unreachable predecessor
      const int u = eval(int(pit->second));
      semi_[i] = std::min(semi_[i], semi_[u]);
    }
    bucket_[semi_[i]].push_back(i);
    link(parent_[i], i);
    for (int x : bucket_[parent_[i]]) {
      const int u = eval(x);
      idom_[x] = (semi_[u] < semi_[x]) ? u : parent_[i];
    }
    bucket_[parent_[i]].clear();
  }
  for (int i = 2; i <= dfsCounter_; ++i)
    if (idom_[i] != semi_[i]) idom_[i] = idom_[idom_[i]];
  const int root = int(index_[fn_.entry]);
  idom_[root] = root;

  for (int i = 1; i <= dfsCounter_; ++i) {
    if (i == root) continue;
    children_[idom_[i]].push_back(vertex_[i]);
    dfsNum_[i] = i;
  }

  // Euler tour intervals give O(1) dominance queries.
  std::function<void(int)> walk = [&](int v) {
    tin_[v] = ++timer_;
    for (BasicBlock* c : children_[v]) walk(int(index_[c]));
    tout_[v] = timer_;
  };
  walk(root);
}

bool DominatorTree::dominates(BasicBlock* a, BasicBlock* b) const {
  if (!a || !b) return false;
  auto ia = index_.find(a), ib = index_.find(b);
  if (ia == index_.end() || ib == index_.end()) return false;
  if (tin_[ia->second] == 0 || tin_[ib->second] == 0) return false;
  return tin_[ia->second] <= tin_[ib->second] &&
         tout_[ib->second] <= tout_[ia->second];
}

BasicBlock* DominatorTree::idom(BasicBlock* b) const {
  auto it = index_.find(b);
  if (it == index_.end()) return nullptr;
  const int v = int(it->second);
  if (v == int(index_.at(fn_.entry))) return nullptr;
  return vertex_[idom_[v]];
}

//===----------------------------------------------------------------------===//
// DominanceFrontier
//===----------------------------------------------------------------------===//

DominanceFrontier::DominanceFrontier(Function& fn, const DominatorTree& dt) {
  for (BasicBlock* b : fn.blocks) {
    if (b->preds.size() < 2) continue;
    BasicBlock* ib = dt.idom(b);
    for (BasicBlock* p : b->preds) {
      BasicBlock* runner = p;
      int guard = 0;
      while (runner && runner != ib && guard++ < 10000) {
        auto& v = df_[runner];
        if (std::find(v.begin(), v.end(), b) == v.end()) v.push_back(b);
        runner = dt.idom(runner);
      }
    }
  }
}

//===----------------------------------------------------------------------===//
// Mem2Reg - Cytron et al., TOPLAS 13(4):451-490, 1991
//===----------------------------------------------------------------------===//

namespace {

struct SlotPromotion {
  Inst* slot = nullptr;
  const Type* valueTy = nullptr;
  std::vector<Inst*> loads;
  std::vector<Inst*> stores;
  std::vector<Inst*> phis;
  std::unordered_set<BasicBlock*> defBlocks;
};

}  // namespace

Mem2RegResult runMem2Reg(Function& fn, CompileStats* stats) {
  Mem2RegResult res;
  fn.rebuildCFG();
  fn.rebuildUses();
  DominatorTree dt(fn);
  DominanceFrontier df(fn, dt);

  std::vector<SlotPromotion> promos;
  for (BasicBlock* bb : fn.blocks) {
    for (Inst* i : bb->insts) {
      if (i->op != Op::Slot || i->imm != 8) continue;  // scalars only
      SlotPromotion p;
      p.slot = i;
      bool eligible = true;
      for (Inst* u : i->users) {
        if (u->op == Op::Load && u->args[0] == i) {
          p.loads.push_back(u);
          if (!p.valueTy) p.valueTy = u->ty;
          else if (p.valueTy != u->ty) eligible = false;
        } else if (u->op == Op::Store && u->args[0] == i) {
          p.stores.push_back(u);
        } else {
          eligible = false;  // address escaped (GEP, call, copy, ...)
        }
      }
      if (!eligible || (p.loads.empty() && p.stores.empty())) continue;
      if (!p.valueTy) p.valueTy = fn.module->types.i64Ty();
      if (p.valueTy->isAggregate()) continue;
      promos.push_back(std::move(p));
    }
  }

  // Phase 1: insert phi nodes at iterated dominance frontiers.
  for (auto& p : promos) {
    for (Inst* s : p.stores) p.defBlocks.insert(s->parent);
    p.defBlocks.insert(fn.entry);  // implicit undef definition
    std::vector<BasicBlock*> work(p.defBlocks.begin(), p.defBlocks.end());
    std::unordered_set<BasicBlock*> hasPhi;
    while (!work.empty()) {
      BasicBlock* x = work.back();
      work.pop_back();
      for (BasicBlock* y : df.of(x)) {
        if (hasPhi.count(y)) continue;
        hasPhi.insert(y);
        Inst* phi = fn.module->region.make<Inst>();
        phi->op = Op::Phi;
        phi->ty = p.valueTy;
        phi->id = fn.nextValueId++;
        phi->name = "%" + std::to_string(phi->id);
        phi->parent = y;
        phi->phiPreds = y->preds;
        phi->args.assign(y->preds.size(), fn.module->undef(p.valueTy));
        y->insts.insert(y->insts.begin(), phi);
        p.phis.push_back(phi);
        res.phisInserted++;
        if (!p.defBlocks.count(y)) work.push_back(y);
      }
    }
  }

  // Phase 2: rename over the dominator tree.
  std::unordered_map<Inst*, std::size_t> phiOwner;
  for (std::size_t k = 0; k < promos.size(); ++k)
    for (Inst* phi : promos[k].phis) phiOwner[phi] = k;

  // One definition stack per promoted slot; the back of each vector is the
  // reaching definition for the current point of the dominator-tree walk.
  std::vector<std::vector<Value*>> stacks;
  stacks.resize(promos.size());
  std::vector<Inst*> dead;
  std::unordered_set<BasicBlock*> visited;

  std::function<void(BasicBlock*)> rename = [&](BasicBlock* bb) {
    if (!bb || visited.count(bb)) return;
    visited.insert(bb);
    // Snapshot incoming definitions so children see the correct state.
    std::vector<Value*> incoming(promos.size());
    for (std::size_t k = 0; k < promos.size(); ++k)
      incoming[k] = stacks[k].empty() ? fn.module->undef(promos[k].valueTy)
                                      : *stacks[k].rbegin();

    for (Inst* i : bb->insts) {
      if (i->op == Op::Phi && phiOwner.count(i)) {
        stacks[phiOwner[i]].push_back(i);
        incoming[phiOwner[i]] = i;
      }
    }
    for (Inst* i : bb->insts) {
      auto lit = std::find_if(promos.begin(), promos.end(), [&](const SlotPromotion& p) {
        return std::find(p.loads.begin(), p.loads.end(), i) != p.loads.end();
      });
      if (lit != promos.end()) {
        const std::size_t k = std::size_t(lit - promos.begin());
        Value* cur = stacks[k].empty() ? fn.module->undef(promos[k].valueTy)
                                       : *stacks[k].rbegin();
        i->replaceAllUsesWith(cur);
        dead.push_back(i);
        res.loadsRemoved++;
        continue;
      }
      auto sit = std::find_if(promos.begin(), promos.end(), [&](const SlotPromotion& p) {
        return std::find(p.stores.begin(), p.stores.end(), i) != p.stores.end();
      });
      if (sit != promos.end()) {
        const std::size_t k = std::size_t(sit - promos.begin());
        stacks[k].push_back(i->args[1]);
        incoming[k] = i->args[1];
        dead.push_back(i);
        res.storesRemoved++;
      }
    }
    // Wire phi operands on successors.
    for (BasicBlock* s : bb->succs) {
      for (Inst* i : s->insts) {
        if (i->op != Op::Phi || !phiOwner.count(i)) continue;
        const std::size_t k = phiOwner[i];
        for (std::size_t j = 0; j < i->phiPreds.size(); ++j) {
          if (i->phiPreds[j] == bb) i->args[j] = incoming[k];
        }
      }
    }
    for (BasicBlock* c : dt.children(bb)) rename(c);
    // Restore stacks.
    for (std::size_t k = 0; k < promos.size(); ++k) {
      // Count definitions created in this block for slot k.
      std::size_t pushes = 0;
      for (Inst* i : bb->insts)
        if ((i->op == Op::Phi && phiOwner.count(i) && phiOwner[i] == k) ||
            (std::find(promos[k].stores.begin(), promos[k].stores.end(), i) !=
             promos[k].stores.end() &&
             i->parent == bb))
          ++pushes;
      while (pushes-- && !stacks[k].empty()) stacks[k].erase(stacks[k].end() - 1);
    }
  };
  rename(fn.entry);

  // Phase 3: trivial phi elimination.
  for (auto& p : promos) {
    for (Inst* phi : p.phis) {
      if (!phi->parent) continue;
      Value* replacement = nullptr;
      bool trivial = true;
      for (Value* a : phi->args) {
        if (a == phi) continue;
        if (!replacement) replacement = a;
        else if (a != replacement) { trivial = false; break; }
      }
      if (phi->args.size() <= 1) trivial = true;
      if (trivial && replacement) {
        phi->replaceAllUsesWith(replacement);
        fn.eraseInst(phi);
      }
    }
  }
  for (Inst* i : dead) fn.eraseInst(i);
  for (auto& p : promos) {
    fn.eraseInst(p.slot);
    ++res.slotsPromoted;
  }

  fn.rebuildCFG();
  fn.rebuildUses();
  fn.linearize();
  if (stats) {
    stats->addCounter("mem2reg.slots", res.slotsPromoted);
    stats->addCounter("mem2reg.phis", res.phisInserted);
    stats->addCounter("mem2reg.loads_removed", res.loadsRemoved);
    stats->addCounter("mem2reg.stores_removed", res.storesRemoved);
  }
  return res;
}

//===----------------------------------------------------------------------===//
// Verifier
//===----------------------------------------------------------------------===//

VerifierResult verifyModule(Module& m) {
  VerifierResult out;
  auto err = [&](const std::string& s) { out.errors.push_back(s); };
  for (Function* fp : m.functions) {
    Function& f = *fp;
    f.rebuildCFG();
    f.rebuildUses();
    f.linearize();
    DominatorTree dt(f);
    for (BasicBlock* bb : f.blocks) {
      const std::string loc = f.name + ":" + bb->name;
      if (bb->insts.empty()) { err(loc + ": empty basic block"); continue; }
      for (std::size_t k = 0; k < bb->insts.size(); ++k) {
        Inst* i = bb->insts[k];
        if (isTerminator(i->op) && k + 1 != bb->insts.size())
          err(loc + ": terminator is not last in block");
        if (!isTerminator(i->op) && k + 1 == bb->insts.size())
          err(loc + ": block has no terminator");
        if (i->op == Op::Phi) {
          for (std::size_t j = 0; j < k; ++j)
            if (bb->insts[j]->op != Op::Phi) {
              err(loc + ": phi is not in the leading phi group");
              break;
            }
          if (i->phiPreds.size() != i->args.size())
            err(loc + ": phi arity mismatch");
          if (i->phiPreds.size() != bb->preds.size())
            err(loc + ": phi predecessor count differs from CFG");
        }
        for (Value* a : i->args) {
          if (!a) { err(loc + ": null operand"); continue; }
          if (a->vk != VK::Inst) continue;
          Inst* def = static_cast<Inst*>(a);
          if (!def->parent) { err(loc + ": operand has no parent"); continue; }
          if (i->op == Op::Phi) {
            // A phi operand must dominate the corresponding predecessor.
            bool ok = false;
            for (std::size_t j = 0; j < i->phiPreds.size(); ++j)
              if (j < i->args.size() && i->args[j] == a &&
                  dt.dominates(def->parent, i->phiPreds[j]))
                ok = true;
            if (ok) continue;
            // Fall through to the general check for self-references.
            if (a == i) continue;
          }
          if (def->parent == bb) {
            if (def->order >= i->order)
              err(loc + ": use before definition within block");
          } else if (!dt.dominates(def->parent, bb)) {
            err(loc + ": definition does not dominate use");
          }
        }
      }
      const Inst* t = bb->terminator();
      if (t && t->op == Op::CondBr && t->targets.size() != 2)
        err(loc + ": condbr needs two targets");
      if (t && t->op == Op::Br && t->targets.size() != 1)
        err(loc + ": br needs one target");
    }
  }
  return out;
}

//===----------------------------------------------------------------------===//
// Printer
//===----------------------------------------------------------------------===//

std::string valueName(const Value* v) {
  if (!v) return "<null>";
  if (v->vk == VK::Const) {
    if (v->isUndef) return "undef";
    if (v->isString) return "\"" + std::string(v->str) + "\"";
    return v->name;
  }
  if (v->vk == VK::Global) return "@" + v->symbol;
  if (v->vk == VK::Arg) return "%" + v->name;
  return v->name;
}

static void printInst(std::ostream& os, Inst* i) {
  os << "  ";
  if (i->ty && !i->ty->isVoid()) os << valueName(i) << " = ";
  os << opName(i->op);
  if (i->op == Op::Call) os << " " << i->callee;
  if (i->op == Op::Slot || i->op == Op::GEP || i->op == Op::Copy) {
    os << " " << i->imm;
  }
  os << " ";
  for (std::size_t k = 0; k < i->args.size(); ++k) {
    if (k) os << ", ";
    os << valueName(i->args[k]);
    if (i->isString && i->args[k]->isString) { /* already quoted */ }
  }
  if (i->op == Op::Phi) {
    os << "  [";
    for (std::size_t k = 0; k < i->phiPreds.size(); ++k) {
      if (k) os << ", ";
      os << i->phiPreds[k]->name << " -> " << valueName(i->args[k]);
    }
    os << "]";
  }
  if (!i->targets.empty()) {
    os << "  [";
    for (std::size_t k = 0; k < i->targets.size(); ++k) {
      if (k) os << ", ";
      os << i->targets[k]->name;
    }
    os << "]";
  }
  if (i->ty && !i->ty->isVoid()) os << "  : " << i->ty->describe();
  os << "\n";
}

void printFunction(std::ostream& os, Function& fn) {
  os << "define " << fn.ret->describe() << " @" << fn.linkageName << "(";
  for (std::size_t k = 0; k < fn.args.size(); ++k) {
    if (k) os << ", ";
    os << fn.args[k]->ty->describe() << " %" << fn.args[k]->name;
  }
  os << ") {\n";
  for (BasicBlock* bb : fn.blocks) {
    os << bb->name << ":";
    if (!bb->preds.empty()) {
      os << "  ; preds:";
      for (BasicBlock* p : bb->preds) os << " " << p->name;
    }
    os << "\n";
    for (Inst* i : bb->insts) printInst(os, i);
  }
  os << "}\n\n";
}

void printModule(std::ostream& os, Module& m) {
  os << "; Spatial-ML SSA IR\n; target: x86_64-unknown-linux-gnu (System V AMD64 ABI)\n\n";
  for (Global* g : m.globals) {
    os << "@" << g->symbol << " = global " << g->ty->describe();
    if (!g->words.empty()) {
      os << " [";
      for (std::size_t k = 0; k < g->words.size(); ++k) {
        if (k) os << ", ";
        os << g->words[k];
      }
      os << "]";
    }
    os << "\n";
  }
  if (!m.globals.empty()) os << "\n";
  for (Function* f : m.functions) printFunction(os, *f);
}

}  // namespace smlc
