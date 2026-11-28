//===----------------------------------------------------------------------===//
// front.hpp - Lexical analysis, grammar, AST, and semantic analysis.
//
// Spatial-ML is a statically typed, expression-oriented systems language.
// Memory is modelled as an integer lattice: a `space` declaration binds a
// coordinate domain to a nominal `entity` record. Spatial queries are first
// class iterators, and entity handles resolve through the runtime arena.
//
// Grammar summary (full EBNF in docs/LANGUAGE_SPEC.md):
//   module    := (spaceDecl | entityDecl | fnDecl)*
//   fnDecl    := 'fn' ['@'] IDENT '(' paramList? ')' '->' type block
//   stmt      := letDecl | varDecl | ifStmt | whileStmt | forInStmt
//              | 'break' ';' | 'continue' ';' | 'return' expr? ';'
//              | lvalue '=' expr ';' | expr ';'
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/support.hpp"

namespace smlc {

//===----------------------------------------------------------------------===//
// Tokens
//===----------------------------------------------------------------------===//

enum class Tok : uint16_t {
  Eof,
  Invalid,
  Ident,
  IntLit,
  FloatLit,
  StrLit,

  // Keywords
  KwFn, KwEntity, KwSpace, KwLet, KwVar, KwIf, KwElse, KwWhile, KwFor,
  KwIn, KwBreak, KwContinue, KwReturn, KwTrue, KwFalse,
  KwI64, KwF64, KwBool, KwStr, KwVoid, KwCoord, KwTensor, KwHandle,

  // Punctuation
  LParen, RParen, LBracket, RBracket, LBrace, RBrace,
  Comma, Colon, Semicolon, Dot, Arrow, At,
  Plus, Minus, Star, Slash, Percent,
  EqEq, NotEq, Lt, Le, Gt, Ge, Eq,
  AndAnd, OrOr, Bang, Amp,
};

struct Token {
  Tok kind = Tok::Eof;
  std::string_view text;
  SourceLoc loc;
  int64_t ival = 0;
  double fval = 0.0;
};

const char* tokenName(Tok t);
/// Lex the whole translation unit. Diagnostics are appended for invalid
/// characters or unterminated literals; the returned vector always ends in Eof.
std::vector<Token> lex(const SourceFile& file, DiagnosticEngine& diags);

//===----------------------------------------------------------------------===//
// AST
//===----------------------------------------------------------------------===//

enum class ExprKind : uint8_t {
  IntLit, FloatLit, BoolLit, StrLit, Var, Aggregate,
  Binary, Unary, Index, Member, Call,
};

enum class Builtin : uint16_t {
  None = 0,
  Print, Sqrt, Exp, Fabs, Sin, Cos, Log, Floor, Min, Max, Pow,
  I2F, F2I, Dist, Dot, Sum,
  Alloc, At, Radius, Range, Knn,
  IterNext, IterHandle,           // synthesized by lowering, never in source
};

enum class StmtKind : uint8_t {
  Block, Let, VarDecl, Assign, If, While, ForIn,
  Break, Continue, Return, ExprStmt,
};

struct EntityInfo;
struct FnInfo;
struct Expr;
struct Stmt;

struct Expr {
  ExprKind kind = ExprKind::IntLit;
  SourceLoc loc;
  const Type* ty = nullptr;  // filled by Sema

  int64_t ival = 0;
  double fval = 0.0;
  std::string_view sval;  // identifier / string / member name / callee name
  int op = 0;             // Tok value for binary and unary operators
  Builtin builtin = Builtin::None;
  int fieldIndex = -1;    // resolved entity field for Member
  const EntityInfo* entity = nullptr;
  const FnInfo* resolvedFn = nullptr;
  std::vector<Expr*> args;  // operands, call arguments, aggregate elements
};

struct Stmt {
  StmtKind kind = StmtKind::Block;
  SourceLoc loc;
  std::string_view name;  // declared variable / iteration variable
  const Type* declaredType = nullptr;
  bool isMutable = false;

  Expr* init = nullptr;
  Expr* cond = nullptr;
  Expr* lhs = nullptr;
  Expr* rhs = nullptr;
  Expr* iterExpr = nullptr;
  Stmt* body = nullptr;
  Stmt* elseBody = nullptr;
  std::vector<Stmt*> stmts;

  const EntityInfo* iterEntity = nullptr;  // resolved by Sema for ForIn
};

struct Param {
  std::string_view name;
  const Type* ty = nullptr;
  SourceLoc loc;
};

struct EntityDecl {
  std::string_view name;
  std::vector<Param> fields;
  SourceLoc loc;
};

struct SpaceDecl {
  std::string_view name;
  uint32_t ndim = 0;
  std::vector<int64_t> dims;
  std::string_view entityName;
  SourceLoc loc;
};

struct FnDecl {
  std::string_view name;
  std::vector<Param> params;
  const Type* ret = nullptr;
  Stmt* body = nullptr;
  bool exported = false;
  SourceLoc loc;
};

struct AstModule {
  std::vector<EntityDecl*> entities;
  std::vector<SpaceDecl*> spaces;
  std::vector<FnDecl*> functions;
};

//===----------------------------------------------------------------------===//
// Semantic information (consumed by IR generation and code generation)
//===----------------------------------------------------------------------===//

struct FieldInfo {
  std::string_view name;
  const Type* type = nullptr;
  uint32_t offset = 0;  // byte offset inside the runtime entity record
};

struct EntityInfo {
  std::string_view name;
  uint32_t ndim = 0;
  std::vector<FieldInfo> fields;
  uint32_t byteSize = 0;
  uint32_t payloadOffset = 0;  // byte offset of the first non-coordinate field
  const Type* type = nullptr;
  const EntityDecl* decl = nullptr;
};

struct SpaceInfo {
  std::string_view name;
  uint32_t ndim = 0;
  std::vector<int64_t> dims;
  const EntityInfo* entity = nullptr;
  const Type* type = nullptr;
  const SpaceDecl* decl = nullptr;
  std::string globalSymbol;  // emitted data symbol for the space descriptor
};

struct FnInfo {
  std::string_view name;
  std::vector<const Type*> params;
  const Type* ret = nullptr;
  bool exported = false;
  const FnDecl* decl = nullptr;
  std::string linkageName;
};

struct SemanticInfo {
  std::vector<EntityInfo*> entities;
  std::vector<SpaceInfo*> spaces;
  std::vector<FnInfo*> functions;
  std::unordered_map<std::string_view, EntityInfo*> entityByName;
  std::unordered_map<std::string_view, SpaceInfo*> spaceByName;
  std::unordered_map<std::string_view, FnInfo*> fnByName;
};

//===----------------------------------------------------------------------===//
// Parser
//===----------------------------------------------------------------------===//

class Parser {
 public:
  Parser(const SourceFile& file, std::vector<Token> tokens, Region& region,
         TypeContext& types, DiagnosticEngine& diags)
      : file_(file), toks_(std::move(tokens)), r_(region), tc_(types), d_(diags) {}

  AstModule* parse();

 private:
  const Token& peek(std::size_t n = 0) const;
  Tok kind(std::size_t n = 0) const { return peek(n).kind; }
  bool accept(Tok t);
  bool expect(Tok t, const char* what);
  Token consume();
  [[noreturn]] void fail(const Token& t, const std::string& msg);

  const Type* parseType();
  int64_t parseExtent();
  std::vector<Param> parseParams();

  EntityDecl* parseEntity();
  SpaceDecl* parseSpace();
  FnDecl* parseFn();
  Stmt* parseBlock();
  Stmt* parseStmt();
  Stmt* parseIf();
  Stmt* parseWhile();
  Stmt* parseFor();
  Stmt* parseReturn();
  Stmt* parseSimpleStmt();

  Expr* parseExpr(int minPrec = 1);
  Expr* parsePrefix();
  Expr* parsePrimary();
  Expr* parsePostfix(Expr* base);
  Expr* mkExpr(ExprKind k, SourceLoc loc);

  const SourceFile& file_;
  std::vector<Token> toks_;
  Region& r_;
  TypeContext& tc_;
  DiagnosticEngine& d_;
  std::size_t pos_ = 0;
  bool recovering_ = false;
};

//===----------------------------------------------------------------------===//
// Semantic analysis
//===----------------------------------------------------------------------===//

class Sema {
 public:
  Sema(AstModule& ast, TypeContext& types, SemanticInfo& info,
       DiagnosticEngine& diags)
      : ast_(ast), tc_(types), info_(info), d_(diags) {}

  /// Returns true when the module is well typed. Performs two passes so that
  /// functions may be called before they are declared.
  bool analyze();

 private:
  struct VarBinding {
    const Type* type = nullptr;
    bool mutable_ = false;
    SourceLoc loc;
  };

  void declareEntities();
  void declareSpaces();
  void declareFunctions();
  void checkBodies();

  const Type* checkExpr(Expr* e);
  const Type* checkCall(Expr* e);
  const Type* checkBuiltin(Expr* e, Builtin b);
  void checkStmt(Stmt* s, const Type* retTy, bool& hasReturn);

  VarBinding* lookup(std::string_view name);
  void pushScope();
  void popScope();

  bool assignable(const Type* dst, const Type* src) const;
  void requireType(const Type* actual, const Type* expected, SourceLoc loc,
                   const std::string& context);
  /// Coercion-aware overload: also writes the expected type back onto an
  /// aggregate literal so lowering selects the right element stores.
  void requireType(Expr* e, const Type* expected, SourceLoc loc,
                   const std::string& context);
  std::string signature(const std::vector<const Type*>& ts) const;

  AstModule& ast_;
  TypeContext& tc_;
  SemanticInfo& info_;
  DiagnosticEngine& d_;
  std::vector<std::unordered_map<std::string_view, VarBinding>> scopes_;
  uint32_t loopDepth_ = 0;
};

/// Human-readable AST dump used by --emit-ast and the golden tests.
void dumpAst(std::ostream& os, const AstModule& m);

}  // namespace smlc
