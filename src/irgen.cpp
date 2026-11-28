//===----------------------------------------------------------------------===//
// irgen.cpp - Lowering of the typed AST into the SSA IR.
//
// ABI decisions (documented in docs/CODEGEN_AND_ABI.md):
//   * Scalar values are SSA registers (GPR for integers/handles, SSE for f64).
//   * Aggregates (Coord / Tensor) always live in memory; their IR value is the
//     address of a frame slot. This mirrors the System V AMD64 rule that
//     aggregates larger than 16 bytes are passed indirectly.
//   * An aggregate return uses a hidden sret pointer as argument 0.
//   * A space declaration becomes a read-only data descriptor whose first word
//     is a lazily initialised runtime pointer.
//===----------------------------------------------------------------------===//

#include "smlc/ir.hpp"

#include <algorithm>
#include <sstream>

namespace smlc {

namespace {

std::string decodeString(std::string_view raw) {
  std::string out;
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
    raw = raw.substr(1, raw.size() - 2);
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      switch (raw[++i]) {
        case 'n': out.push_back('\n'); break;
        case 't': out.push_back('\t'); break;
        case 'r': out.push_back('\r'); break;
        case '0': out.push_back('\0'); break;
        case '\\': out.push_back('\\'); break;
        case '"': out.push_back('"'); break;
        default: out.push_back(raw[i]); break;
      }
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

Op mapBinary(Tok op, bool fp) {
  switch (op) {
    case Tok::Plus: return fp ? Op::FAdd : Op::Add;
    case Tok::Minus: return fp ? Op::FSub : Op::Sub;
    case Tok::Star: return fp ? Op::FMul : Op::Mul;
    case Tok::Slash: return fp ? Op::FDiv : Op::Div;
    case Tok::Percent: return Op::Rem;
    case Tok::EqEq: return fp ? Op::FCmpEQ : Op::ICmpEQ;
    case Tok::NotEq: return fp ? Op::FCmpNE : Op::ICmpNE;
    case Tok::Lt: return fp ? Op::FCmpLT : Op::ICmpLT;
    case Tok::Le: return fp ? Op::FCmpLE : Op::ICmpLE;
    case Tok::Gt: return fp ? Op::FCmpGT : Op::ICmpGT;
    case Tok::Ge: return fp ? Op::FCmpGE : Op::ICmpGE;
    default: return Op::Undef;
  }
}

}  // namespace

//===----------------------------------------------------------------------===//
// Globals
//===----------------------------------------------------------------------===//

Global* IRGenerator::spaceGlobal(const SpaceInfo* s) {
  auto it = spaceGlobals_.find(s);
  if (it != spaceGlobals_.end()) return it->second;
  Global* g = m_.global(s->globalSymbol, m_.types.ptrTy());
  // Layout must match SMLSpaceDesc in runtime/sml_runtime.h exactly.
  g->words.push_back(0);                       // runtime pointer (lazy)
  g->words.push_back(int64_t(s->ndim));        // ndim
  for (int i = 0; i < 8; ++i)                 // dims[8]
    g->words.push_back(i < int(s->dims.size()) ? s->dims[std::size_t(i)] : 0);
  g->words.push_back(int64_t(s->entity->byteSize));
  g->words.push_back(int64_t(s->entity->payloadOffset));
  spaceGlobals_.emplace(s, g);
  return g;
}

void IRGenerator::declareGlobals() {
  for (const SpaceInfo* s : sema_->spaces) spaceGlobal(s);
}

const SpaceInfo* IRGenerator::resolveSpace(const Type* ty) {
  for (const SpaceInfo* s : sema_->spaces)
    if (m_.types.equal(s->type, ty)) return s;
  return nullptr;
}

//===----------------------------------------------------------------------===//
// Function shells and bodies
//===----------------------------------------------------------------------===//

void IRGenerator::createFunctionShell(FnInfo* fi) {
  Function* f = m_.region.make<Function>();
  f->module = &m_;
  f->name = std::string(fi->name);
  f->linkageName = fi->linkageName;
  f->ret = fi->ret;
  f->exported = fi->exported;
  f->hasSret = fi->ret->isAggregate();

  uint32_t idx = 0;
  auto addArg = [&](const Type* ty, std::string argName) {
    Argument* a = m_.region.make<Argument>();
    a->index = idx++;
    a->ty = ty;
    a->name = std::move(argName);
    a->id = f->nextValueId++;
    f->args.push_back(a);
    return a;
  };
  if (f->hasSret) addArg(m_.types.ptrTy(), "__sret");
  for (const Param& p : fi->decl->params) {
    const Type* ty = p.ty->isAggregate() ? m_.types.ptrTy() : p.ty;
    addArg(ty, std::string(p.name));
  }
  m_.functions.push_back(f);
  m_.byLinkage.emplace(f->linkageName, f);
  fnMap_.emplace(fi, f);
}

void IRGenerator::branchTo(BasicBlock* to) {
  const Inst* t = b_->block()->terminator();
  if (t && isTerminator(t->op)) return;
  b_->br(to);
}

void IRGenerator::startFreshBlock(const char* tag) {
  b_->setBlock(cur_->createBlock(tag));
}

void IRGenerator::fillFunction(FnInfo* fi, Function* f) {
  IRBuilder builder(m_, *f);
  b_ = &builder;
  cur_ = f;
  curRet_ = fi->ret;
  scopes_.clear();
  loops_.clear();

  BasicBlock* entry = f->createBlock("entry");
  builder.setBlock(entry);

  // Global scope: space descriptors are direct values (their address is the
  // handle), not memory-resident variables.
  pushScope();
  for (const SpaceInfo* s : sema_->spaces)
    scopes_.back().emplace(s->name,
                           Binding{spaceGlobal(s), s->type, false, true, false});
  pushScope();

  uint32_t ai = 0;
  sret_ = f->hasSret ? static_cast<Value*>(f->args[ai++]) : nullptr;
  for (const Param& p : fi->decl->params) {
    Value* a = f->args[ai++];
    if (p.ty->isAggregate()) {
      Inst* sl = builder.slot(p.ty->sizeBytes());
      builder.copy(sl, a, p.ty->sizeBytes());
      scopes_.back().emplace(p.name, Binding{sl, p.ty, true, false, false});
    } else {
      Inst* sl = builder.slot(8);
      builder.store(sl, a);
      scopes_.back().emplace(p.name, Binding{sl, p.ty, false, false, false});
    }
  }

  lowerBlock(fi->decl->body);

  // Sema guarantees a return on every path for non-void functions, but a
  // defensive terminator keeps the IR well formed under error recovery.
  const Inst* t = builder.block()->terminator();
  if (!t || !isTerminator(t->op)) {
    if (f->ret->isVoid()) builder.ret();
    else if (f->ret->kind == TK::F64) builder.ret(m_.constF(0.0));
    else builder.ret(m_.constI(0));
  }
  popScope();
  popScope();
  b_ = nullptr;
  cur_ = nullptr;
}

namespace {

/// Remove blocks created after an unconditional transfer (return/break/
/// continue), normalise phi predecessor lists to the surviving CFG, and make
/// sure every remaining block ends with exactly one terminator.
void cleanupFunction(Function* f) {
  Module& m = *f->module;
  f->rebuildCFG();
  bool changed = true;
  while (changed) {
    changed = false;
    std::vector<BasicBlock*> keep;
    for (BasicBlock* bb : f->blocks) {
      if (bb != f->entry && bb->preds.empty()) {
        changed = true;
        continue;
      }
      keep.push_back(bb);
    }
    f->blocks = std::move(keep);
    f->rebuildCFG();
  }
  for (BasicBlock* bb : f->blocks) {
    for (Inst* i : bb->insts) {
      if (i->op != Op::Phi) continue;
      const std::vector<BasicBlock*> oldPreds = i->phiPreds;
      const std::vector<Value*> oldArgs = i->args;
      i->phiPreds = bb->preds;
      i->args.clear();
      for (BasicBlock* p : bb->preds) {
        Value* v = m.undef(i->ty);
        for (std::size_t k = 0; k < oldPreds.size(); ++k)
          if (oldPreds[k] == p && k < oldArgs.size()) v = oldArgs[k];
        i->args.push_back(v);
      }
    }
  }
  IRBuilder b(m, *f);
  for (BasicBlock* bb : f->blocks) {
    const Inst* t = bb->terminator();
    if (!t || !isTerminator(t->op)) {
      b.setBlock(bb);
      if (f->ret->kind == TK::F64 && !f->hasSret) b.ret(m.constF(0.0));
      else if (!f->ret->isVoid() && !f->hasSret) b.ret(m.constI(0));
      else b.ret();
    }
  }
  f->rebuildCFG();
  f->rebuildUses();
  f->linearize();
}

}  // namespace

bool IRGenerator::generate() {
  sema_ = &m_.sema;
  declareGlobals();
  for (FnInfo* fi : sema_->functions) createFunctionShell(fi);
  for (FnInfo* fi : sema_->functions) fillFunction(fi, fnMap_.at(fi));
  for (Function* f : m_.functions) cleanupFunction(f);
  return !d_.hasErrors();
}

//===----------------------------------------------------------------------===//
// Scopes and variable access
//===----------------------------------------------------------------------===//

IRGenerator::Binding* IRGenerator::lookup(std::string_view name) {
  for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
    auto found = it->find(name);
    if (found != it->end()) return &found->second;
  }
  return nullptr;
}

Value* IRGenerator::asF64(Value* v, const Type* ty) {
  if (ty && ty->kind == TK::F64) return v;
  return b_->emit(Op::I2F, m_.types.f64Ty(), {v});
}

Value* IRGenerator::asI64(Value* v, const Type* ty) {
  if (ty && ty->kind == TK::F64)
    return b_->emit(Op::F2I, m_.types.i64Ty(), {v});
  return v;
}

Value* IRGenerator::lowerCoerced(Expr* e, const Type* target) {
  const Type* from = e->ty ? e->ty : nullptr;
  // Second layer of defence behind Sema::requireType(Expr*): if an aggregate
  // literal still carries its inferred Coord<N> type while the context wants
  // Tensor<f64,N>, re-lower it with the target type so every element gets an
  // I2F store instead of an integer bit pattern (F9).
  if (e && from && target && e->kind == ExprKind::Aggregate &&
      target->isAggregate() && !m_.types.equal(target, from)) {
    const Type* saved = e->ty;
    e->ty = target;
    Value* v = lowerExpr(e);
    e->ty = saved;
    return v;
  }
  Value* v = lowerExpr(e);
  if (target && target->kind == TK::F64 && from && from->kind == TK::I64)
    return asF64(v, from);
  return v;
}

Value* IRGenerator::materializeFrom(Value* srcPtr, const Type* aggTy) {
  Inst* s = b_->slot(aggTy->sizeBytes());
  b_->copy(s, srcPtr, aggTy->sizeBytes());
  return s;
}

void IRGenerator::storeAggregate(Value* dstPtr, Value* srcPtr, const Type* ty) {
  b_->copy(dstPtr, srcPtr, ty->sizeBytes());
}

void IRGenerator::storeScalar(Value* ptr, Value* v, const Type* /*ty*/) {
  b_->store(ptr, v);
}

//===----------------------------------------------------------------------===//
// Expressions
//===----------------------------------------------------------------------===//

Value* IRGenerator::lowerAggregate(Expr* e) {
  const Type* t = e->ty;
  const uint32_t n = t->extent;
  Inst* s = b_->slot(n * 8u);
  const Type* elemTy = t->kind == TK::Coord
                           ? m_.types.i64Ty()
                           : (t->elem ? t->elem : m_.types.f64Ty());
  for (uint32_t i = 0; i < n && i < e->args.size(); ++i) {
    Value* v = lowerCoerced(e->args[i], elemTy);
    Value* p = b_->gep(s, b_->i64(int64_t(i)), 8);
    storeScalar(p, v, elemTy);
  }
  return s;
}

Value* IRGenerator::lowerIndexPtr(Expr* e) {
  Value* base = lowerExpr(e->args[0]);
  Value* idx = asI64(lowerExpr(e->args[1]), e->args[1]->ty);
  return b_->gep(base, idx, 8);
}

Value* IRGenerator::lowerMemberPtr(Expr* e) {
  Value* handle = lowerExpr(e->args[0]);
  if (e->fieldIndex < 0 || !e->entity) return m_.constI(0);
  const FieldInfo& f = e->entity->fields[std::size_t(e->fieldIndex)];
  return b_->call("sml_entity_field", m_.types.ptrTy(),
                  {handle, b_->i64(int64_t(f.offset))});
}

Value* IRGenerator::lowerShortCircuit(Expr* e) {
  Value* lhs = lowerExpr(e->args[0]);
  BasicBlock* lhsBB = b_->block();
  BasicBlock* rhsBB = cur_->createBlock("sc.rhs");
  BasicBlock* endBB = cur_->createBlock("sc.end");
  const bool isAnd = Tok(e->op) == Tok::AndAnd;
  if (isAnd) b_->condBr(lhs, rhsBB, endBB);
  else b_->condBr(lhs, endBB, rhsBB);

  b_->setBlock(rhsBB);
  Value* rhs = lowerExpr(e->args[1]);
  BasicBlock* rhsEndBB = b_->block();
  branchTo(endBB);

  b_->setBlock(endBB);
  Inst* phi = b_->phi(m_.types.boolTy());
  phi->phiPreds = {lhsBB, rhsEndBB};
  phi->args = {isAnd ? m_.constI(0) : m_.constI(1), rhs};
  return phi;
}

Value* IRGenerator::lowerExpr(Expr* e) {
  if (!e) return m_.constI(0);
  switch (e->kind) {
    case ExprKind::IntLit:
      return e->ty && e->ty->kind == TK::F64 ? m_.constF(double(e->ival))
                                             : m_.constI(e->ival);
    case ExprKind::FloatLit: return m_.constF(e->fval);
    case ExprKind::BoolLit: return m_.constI(e->ival ? 1 : 0);
    case ExprKind::StrLit: return m_.constStr(m_.region.intern(decodeString(e->sval)));
    case ExprKind::Var: {
      Binding* b = lookup(e->sval);
      if (!b) return m_.constI(0);
      if (b->isAggregate || b->isDirect) return b->ptr;
      return b_->load(b->type, b->ptr);
    }
    case ExprKind::Aggregate: return lowerAggregate(e);
    case ExprKind::Binary: {
      const Tok op = Tok(e->op);
      if (op == Tok::AndAnd || op == Tok::OrOr) return lowerShortCircuit(e);
      const Type* at = e->args[0]->ty;
      const Type* bt = e->args[1]->ty;
      const bool fp = (at && at->kind == TK::F64) || (bt && bt->kind == TK::F64);
      Value* a = lowerExpr(e->args[0]);
      Value* b = lowerExpr(e->args[1]);
      if (fp) {
        a = asF64(a, at);
        b = asF64(b, bt);
      }
      const Op mapped = mapBinary(op, fp);
      const bool isCmp = isCompare(mapped);
      const Type* resultTy = isCmp ? m_.types.boolTy()
                                   : (fp ? m_.types.f64Ty() : m_.types.i64Ty());
      return b_->emit(mapped, resultTy, {a, b});
    }
    case ExprKind::Unary: {
      Value* a = lowerExpr(e->args[0]);
      const Tok op = Tok(e->op);
      if (op == Tok::Bang)
        return b_->emit(Op::ICmpEQ, m_.types.boolTy(), {a, m_.constI(0)});
      if (op == Tok::Plus) return a;
      if (e->ty && e->ty->kind == TK::F64)
        return b_->emit(Op::FNeg, m_.types.f64Ty(), {asF64(a, e->args[0]->ty)});
      return b_->emit(Op::Neg, m_.types.i64Ty(), {a});
    }
    case ExprKind::Index: return b_->load(e->ty, lowerIndexPtr(e));
    case ExprKind::Member: {
      Value* p = lowerMemberPtr(e);
      if (e->ty->isAggregate()) return materializeFrom(p, e->ty);
      return b_->load(e->ty, p);
    }
    case ExprKind::Call: return lowerCall(e);
  }
  return m_.constI(0);
}

//===----------------------------------------------------------------------===//
// Calls and builtins
//===----------------------------------------------------------------------===//

Value* IRGenerator::lowerBuiltin(Expr* e) {
  const Builtin bid = e->builtin;
  auto arg = [&](std::size_t i) -> Value* { return lowerExpr(e->args[i]); };
  auto f64arg = [&](std::size_t i) -> Value* {
    return asF64(lowerExpr(e->args[i]), e->args[i]->ty);
  };
  const Type* f64Ty = m_.types.f64Ty();
  const Type* i64Ty = m_.types.i64Ty();
  const Type* ptrTy = m_.types.ptrTy();
  const Type* voidTy = m_.types.voidTy();

  switch (bid) {
    case Builtin::Print: {
      const Type* t = e->args[0]->ty;
      Value* v = arg(0);
      const char* sym = (t->kind == TK::F64) ? "sml_print_f64"
                        : (t->kind == TK::Str) ? "sml_print_str"
                                               : "sml_print_i64";
      b_->call(sym, voidTy, {v});
      return nullptr;
    }
    case Builtin::Sqrt:
    case Builtin::Exp:
    case Builtin::Fabs:
    case Builtin::Sin:
    case Builtin::Cos:
    case Builtin::Log:
    case Builtin::Floor: {
      static const char* names[] = {"sqrt",  "exp",  "fabs", "sin",
                                    "cos",   "log",  "floor"};
      const int base = int(Builtin::Sqrt);
      return b_->call(names[int(bid) - base], f64Ty, {f64arg(0)});
    }
    case Builtin::Pow:
      return b_->call("pow", f64Ty, {f64arg(0), f64arg(1)});
    case Builtin::Min:
    case Builtin::Max: {
      Value* a = f64arg(0);
      Value* b = f64arg(1);
      const Op cmp = bid == Builtin::Min ? Op::FCmpLT : Op::FCmpGT;
      Inst* c = b_->emit(cmp, m_.types.boolTy(), {a, b});
      return b_->emit(Op::Select, f64Ty, {c, a, b});
    }
    case Builtin::I2F: return b_->emit(Op::I2F, f64Ty, {arg(0)});
    case Builtin::F2I: return b_->emit(Op::F2I, i64Ty, {arg(0)});
    case Builtin::Dist:
      return b_->call("sml_dist", f64Ty,
                      {arg(0), arg(1), b_->i64(int64_t(e->args[0]->ty->extent))});
    case Builtin::Dot:
      return b_->call("sml_dot", f64Ty,
                      {arg(0), arg(1), b_->i64(int64_t(e->args[0]->ty->extent))});
    case Builtin::Sum:
      return b_->call("sml_sum", f64Ty,
                      {arg(0), b_->i64(int64_t(e->args[0]->ty->extent))});
    case Builtin::Alloc: {
      const SpaceInfo* sp = nullptr;
      if (e->args[0]->kind == ExprKind::Var) {
        auto it = sema_->spaceByName.find(e->args[0]->sval);
        if (it != sema_->spaceByName.end()) sp = it->second;
      }
      if (!sp) sp = resolveSpace(e->args[0]->ty);
      if (!sp) {
        d_.error(e->loc, "cannot resolve the space of alloc()");
        return m_.constI(0);
      }
      const EntityInfo* en = sp->entity;
      Inst* rec = b_->slot(en->byteSize);
      for (std::size_t i = 0; i < en->fields.size(); ++i) {
        const std::size_t ai = i + 1;
        if (ai >= e->args.size()) break;
        Value* v = lowerExpr(e->args[ai]);
        Value* p = b_->gep(rec, b_->i64(int64_t(en->fields[i].offset)), 1);
        const Type* ft = en->fields[i].type;
        if (ft->isAggregate()) b_->copy(p, v, ft->sizeBytes());
        else storeScalar(p, v, ft);
      }
      return b_->call("sml_entity_alloc", i64Ty, {spaceGlobal(sp), rec});
    }
    case Builtin::At:
    case Builtin::Radius:
    case Builtin::Range:
    case Builtin::Knn: {
      const SpaceInfo* sp = nullptr;
      if (e->args[0]->kind == ExprKind::Var) {
        auto it = sema_->spaceByName.find(e->args[0]->sval);
        if (it != sema_->spaceByName.end()) sp = it->second;
      }
      if (!sp) sp = resolveSpace(e->args[0]->ty);
      if (!sp) {
        d_.error(e->loc, "cannot resolve the space of a spatial query");
        return m_.constI(0);
      }
      Global* g = spaceGlobal(sp);
      if (bid == Builtin::At)
        return b_->call("sml_space_at", i64Ty,
                        {g, arg(1), b_->i64(int64_t(sp->ndim))});
      if (bid == Builtin::Radius)
        return b_->call("sml_query_radius", i64Ty, {g, arg(1), f64arg(2)});
      if (bid == Builtin::Range)
        return b_->call("sml_query_range", i64Ty, {g, arg(1), arg(2)});
      return b_->call("sml_query_knn", i64Ty,
                      {g, arg(1), asI64(arg(2), e->args[2]->ty)});
    }
    default:
      d_.error(e->loc, "builtin has no lowering");
      return m_.constI(0);
  }
  (void)ptrTy;
}

Value* IRGenerator::lowerCall(Expr* e) {
  if (e->builtin != Builtin::None) return lowerBuiltin(e);
  if (!e->resolvedFn) {
    d_.error(e->loc, "unresolved call");
    return m_.constI(0);
  }
  FnInfo* fi = const_cast<FnInfo*>(e->resolvedFn);
  Function* callee = fnMap_.count(fi) ? fnMap_.at(fi) : nullptr;
  const bool sret = fi->ret->isAggregate();
  std::vector<Value*> args;
  Value* resultPtr = nullptr;
  if (sret) {
    Inst* tmp = b_->slot(fi->ret->sizeBytes());
    resultPtr = tmp;
    args.push_back(tmp);
  }
  for (std::size_t i = 0; i < e->args.size(); ++i)
    args.push_back(lowerCoerced(e->args[i], fi->params[i]));
  const Type* retTy = sret ? m_.types.voidTy() : fi->ret;
  Inst* call = b_->call(callee ? callee->linkageName : fi->linkageName, retTy, args);
  return sret ? resultPtr : static_cast<Value*>(call);
}

//===----------------------------------------------------------------------===//
// Statements
//===----------------------------------------------------------------------===//

void IRGenerator::lowerBlock(Stmt* s) {
  pushScope();
  for (Stmt* c : s->stmts) lowerStmt(c);
  popScope();
}

void IRGenerator::lowerStmt(Stmt* s) {
  switch (s->kind) {
    case StmtKind::Block: lowerBlock(s); return;
    case StmtKind::Let:
    case StmtKind::VarDecl: {
      const Type* ty = s->declaredType;
      if (ty->isAggregate()) {
        Inst* sl = b_->slot(ty->sizeBytes());
        if (s->init) {
          Value* v = lowerExpr(s->init);
          storeAggregate(sl, v, ty);
        }
        scopes_.back().emplace(s->name, Binding{sl, ty, true, false, s->isMutable});
      } else {
        Inst* sl = b_->slot(8);
        if (s->init) {
          Value* v = lowerCoerced(s->init, ty);
          storeScalar(sl, v, ty);
        } else {
          Value* z = ty->kind == TK::F64 ? m_.constF(0.0) : m_.constI(0);
          storeScalar(sl, z, ty);
        }
        scopes_.back().emplace(s->name, Binding{sl, ty, false, false, s->isMutable});
      }
      return;
    }
    case StmtKind::Assign: {
      Value* v = lowerCoerced(s->rhs, s->lhs->ty);
      if (s->lhs->kind == ExprKind::Var) {
        Binding* b = lookup(s->lhs->sval);
        if (!b) return;
        if (b->isAggregate) storeAggregate(b->ptr, v, s->lhs->ty);
        else storeScalar(b->ptr, v, s->lhs->ty);
      } else if (s->lhs->kind == ExprKind::Index) {
        storeScalar(lowerIndexPtr(s->lhs), v, s->lhs->ty);
      } else if (s->lhs->kind == ExprKind::Member) {
        Value* p = lowerMemberPtr(s->lhs);
        if (s->lhs->ty->isAggregate())
          b_->copy(p, v, s->lhs->ty->sizeBytes());
        else storeScalar(p, v, s->lhs->ty);
      }
      return;
    }
    case StmtKind::If: {
      Value* c = lowerExpr(s->cond);
      BasicBlock* thenBB = cur_->createBlock("if.then");
      BasicBlock* elseBB = s->elseBody ? cur_->createBlock("if.else") : nullptr;
      BasicBlock* endBB = cur_->createBlock("if.end");
      b_->condBr(c, thenBB, elseBB ? elseBB : endBB);
      b_->setBlock(thenBB);
      lowerBlock(s->body);
      branchTo(endBB);
      if (s->elseBody) {
        b_->setBlock(elseBB);
        if (s->elseBody->kind == StmtKind::Block) lowerBlock(s->elseBody);
        else lowerStmt(s->elseBody);
        branchTo(endBB);
      }
      b_->setBlock(endBB);
      return;
    }
    case StmtKind::While: {
      BasicBlock* condBB = cur_->createBlock("while.cond");
      BasicBlock* bodyBB = cur_->createBlock("while.body");
      BasicBlock* endBB = cur_->createBlock("while.end");
      branchTo(condBB);
      b_->setBlock(condBB);
      Value* c = lowerExpr(s->cond);
      b_->condBr(c, bodyBB, endBB);
      b_->setBlock(bodyBB);
      loops_.push_back(LoopCtx{condBB, bodyBB, endBB, condBB});
      lowerBlock(s->body);
      loops_.pop_back();
      branchTo(condBB);
      b_->setBlock(endBB);
      return;
    }
    case StmtKind::ForIn: {
      Value* it = lowerExpr(s->iterExpr);
      BasicBlock* condBB = cur_->createBlock("for.cond");
      BasicBlock* bodyBB = cur_->createBlock("for.body");
      BasicBlock* endBB = cur_->createBlock("for.end");
      branchTo(condBB);
      b_->setBlock(condBB);
      Value* more = b_->call("sml_iter_next", m_.types.i64Ty(), {it});
      b_->condBr(more, bodyBB, endBB);
      b_->setBlock(bodyBB);
      Value* handle = b_->call("sml_iter_handle", m_.types.i64Ty(), {it});
      pushScope();
      Inst* slot = b_->slot(8);
      b_->store(slot, handle);
      const Type* ht = m_.types.get(TK::Handle, 0, nullptr,
                                    s->iterEntity ? s->iterEntity->name
                                                  : std::string_view{});
      scopes_.back().emplace(s->name, Binding{slot, ht, false, false, false});
      loops_.push_back(LoopCtx{condBB, bodyBB, endBB, condBB});
      lowerBlock(s->body);
      loops_.pop_back();
      popScope();
      branchTo(condBB);
      b_->setBlock(endBB);
      b_->call("sml_iter_free", m_.types.voidTy(), {it});
      return;
    }
    case StmtKind::Break:
      if (!loops_.empty()) b_->br(loops_.back().end);
      startFreshBlock("after.break");
      return;
    case StmtKind::Continue:
      if (!loops_.empty()) b_->br(loops_.back().header);
      startFreshBlock("after.continue");
      return;
    case StmtKind::Return: {
      if (curRet_->isVoid()) {
        b_->ret();
      } else if (!s->rhs) {
        b_->ret();
      } else {
        Value* v = lowerCoerced(s->rhs, curRet_);
        if (cur_->hasSret) {
          b_->copy(sret_, v, curRet_->sizeBytes());
          b_->ret();
        } else {
          b_->ret(v);
        }
      }
      startFreshBlock("after.ret");
      return;
    }
    case StmtKind::ExprStmt:
      lowerExpr(s->init);
      return;
  }
}

}  // namespace smlc
