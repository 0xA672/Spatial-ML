//===----------------------------------------------------------------------===//
// front.cpp - Lexer, parser, semantic checker, and AST printer.
//===----------------------------------------------------------------------===//

#include "smlc/front.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <stdexcept>

namespace smlc {

namespace {

const std::unordered_map<std::string_view, Tok>& keywordTable() {
  static const std::unordered_map<std::string_view, Tok> table = {
      {"fn", Tok::KwFn},           {"entity", Tok::KwEntity},
      {"space", Tok::KwSpace},     {"let", Tok::KwLet},
      {"var", Tok::KwVar},         {"if", Tok::KwIf},
      {"else", Tok::KwElse},       {"while", Tok::KwWhile},
      {"for", Tok::KwFor},         {"in", Tok::KwIn},
      {"break", Tok::KwBreak},     {"continue", Tok::KwContinue},
      {"return", Tok::KwReturn},   {"true", Tok::KwTrue},
      {"false", Tok::KwFalse},     {"i64", Tok::KwI64},
      {"f64", Tok::KwF64},         {"bool", Tok::KwBool},
      {"str", Tok::KwStr},         {"void", Tok::KwVoid},
      {"Coord", Tok::KwCoord},     {"Tensor", Tok::KwTensor},
      {"Handle", Tok::KwHandle},   {"Space", Tok::KwSpace},
  };
  return table;
}

const std::unordered_map<std::string_view, Builtin>& builtinTable() {
  static const std::unordered_map<std::string_view, Builtin> table = {
      {"print", Builtin::Print},   {"sqrt", Builtin::Sqrt},
      {"exp", Builtin::Exp},       {"fabs", Builtin::Fabs},
      {"sin", Builtin::Sin},       {"cos", Builtin::Cos},
      {"log", Builtin::Log},       {"floor", Builtin::Floor},
      {"min", Builtin::Min},       {"max", Builtin::Max},
      {"pow", Builtin::Pow},       {"i2f", Builtin::I2F},
      {"f2i", Builtin::F2I},       {"dist", Builtin::Dist},
      {"dot", Builtin::Dot},       {"sum", Builtin::Sum},
      {"alloc", Builtin::Alloc},   {"at", Builtin::At},
      {"radius", Builtin::Radius}, {"range", Builtin::Range},
      {"knn", Builtin::Knn},
  };
  return table;
}

struct ParseError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

int precedence(Tok t) {
  switch (t) {
    case Tok::OrOr: return 1;
    case Tok::AndAnd: return 2;
    case Tok::EqEq:
    case Tok::NotEq: return 3;
    case Tok::Lt:
    case Tok::Le:
    case Tok::Gt:
    case Tok::Ge: return 4;
    case Tok::Plus:
    case Tok::Minus: return 5;
    case Tok::Star:
    case Tok::Slash:
    case Tok::Percent: return 6;
    default: return 0;
  }
}

bool isNumeric(const Type* t) {
  return t && (t->kind == TK::I64 || t->kind == TK::F64);
}

}  // namespace

const char* tokenName(Tok t) {
  switch (t) {
    case Tok::Eof: return "end of file";
    case Tok::Invalid: return "invalid token";
    case Tok::Ident: return "identifier";
    case Tok::IntLit: return "integer literal";
    case Tok::FloatLit: return "floating literal";
    case Tok::StrLit: return "string literal";
    case Tok::KwFn: return "'fn'";
    case Tok::KwEntity: return "'entity'";
    case Tok::KwSpace: return "'space'";
    case Tok::KwLet: return "'let'";
    case Tok::KwVar: return "'var'";
    case Tok::KwIf: return "'if'";
    case Tok::KwElse: return "'else'";
    case Tok::KwWhile: return "'while'";
    case Tok::KwFor: return "'for'";
    case Tok::KwIn: return "'in'";
    case Tok::KwBreak: return "'break'";
    case Tok::KwContinue: return "'continue'";
    case Tok::KwReturn: return "'return'";
    case Tok::KwTrue: return "'true'";
    case Tok::KwFalse: return "'false'";
    case Tok::LParen: return "'('";
    case Tok::RParen: return "')'";
    case Tok::LBracket: return "'['";
    case Tok::RBracket: return "']'";
    case Tok::LBrace: return "'{'";
    case Tok::RBrace: return "'}'";
    case Tok::Comma: return "','";
    case Tok::Colon: return "':'";
    case Tok::Semicolon: return "';'";
    case Tok::Dot: return "'.'";
    case Tok::Arrow: return "'->'";
    case Tok::At: return "'@'";
    case Tok::Eq: return "'='";
    case Tok::EqEq: return "'=='";
    case Tok::NotEq: return "'!='";
    default: return "token";
  }
}

//===----------------------------------------------------------------------===//
// Lexer
//===----------------------------------------------------------------------===//

std::vector<Token> lex(const SourceFile& file, DiagnosticEngine& diags) {
  const std::string& src = file.text();
  std::vector<Token> out;
  std::size_t i = 0;
  const auto mk = [&](Tok k, std::size_t start, std::size_t end) {
    Token t;
    t.kind = k;
    t.text = std::string_view(src).substr(start, end - start);
    t.loc = file.locate(uint32_t(start));
    out.push_back(t);
  };

  while (i < src.size()) {
    const char c = src[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
      i += 2;
      while (i < src.size() && src[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
      const std::size_t start = i;
      i += 2;
      bool closed = false;
      while (i + 1 < src.size()) {
        if (src[i] == '*' && src[i + 1] == '/') {
          i += 2;
          closed = true;
          break;
        }
        ++i;
      }
      if (!closed)
        diags.error(file.locate(uint32_t(start)), "unterminated block comment");
      continue;
    }

    const std::size_t start = i;
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      ++i;
      while (i < src.size() &&
             (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_'))
        ++i;
      std::string_view word(src.data() + start, i - start);
      auto it = keywordTable().find(word);
      // "Space" is only a keyword in type position; the lexer tags it as a
      // keyword and the parser treats it accordingly.
      mk(it == keywordTable().end() ? Tok::Ident : it->second, start, i);
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c))) {
      bool isFloat = false;
      while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
      if (i < src.size() && src[i] == '.' &&
          !(i + 1 < src.size() && src[i + 1] == '.')) {
        isFloat = true;
        ++i;
        while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
      }
      if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
        isFloat = true;
        ++i;
        if (i < src.size() && (src[i] == '+' || src[i] == '-')) ++i;
        while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
      }
      mk(isFloat ? Tok::FloatLit : Tok::IntLit, start, i);
      Token& t = out.back();
      std::string tmp(t.text);
      if (isFloat) {
        t.fval = std::strtod(tmp.c_str(), nullptr);
      } else {
        t.ival = static_cast<int64_t>(std::strtoll(tmp.c_str(), nullptr, 10));
      }
      continue;
    }
    if (c == '"') {
      ++i;
      std::string value;
      bool closed = false;
      while (i < src.size()) {
        char ch = src[i++];
        if (ch == '"') {
          closed = true;
          break;
        }
        if (ch == '\\' && i < src.size()) {
          char esc = src[i++];
          switch (esc) {
            case 'n': value.push_back('\n'); break;
            case 't': value.push_back('\t'); break;
            case 'r': value.push_back('\r'); break;
            case '0': value.push_back('\0'); break;
            case '\\': value.push_back('\\'); break;
            case '"': value.push_back('"'); break;
            default: value.push_back(esc); break;
          }
        } else {
          value.push_back(ch);
        }
      }
      if (!closed)
        diags.error(file.locate(uint32_t(start)), "unterminated string literal");
      mk(Tok::StrLit, start, i);
      // The decoded payload is stored in fval-free storage via interning; the
      // parser reads `text`, so keep the raw spelling and re-decode on demand.
      out.back().text = std::string_view(src).substr(start, i - start);
      continue;
    }

    auto twoChar = [&](char a, char b, Tok k) -> bool {
      if (c == a && i + 1 < src.size() && src[i + 1] == b) {
        mk(k, i, i + 2);
        i += 2;
        return true;
      }
      return false;
    };
    if (twoChar('-', '>', Tok::Arrow)) continue;
    if (twoChar('=', '=', Tok::EqEq)) continue;
    if (twoChar('!', '=', Tok::NotEq)) continue;
    if (twoChar('<', '=', Tok::Le)) continue;
    if (twoChar('>', '=', Tok::Ge)) continue;
    if (twoChar('&', '&', Tok::AndAnd)) continue;
    if (twoChar('|', '|', Tok::OrOr)) continue;

    Tok single = Tok::Invalid;
    switch (c) {
      case '(': single = Tok::LParen; break;
      case ')': single = Tok::RParen; break;
      case '[': single = Tok::LBracket; break;
      case ']': single = Tok::RBracket; break;
      case '{': single = Tok::LBrace; break;
      case '}': single = Tok::RBrace; break;
      case ',': single = Tok::Comma; break;
      case ':': single = Tok::Colon; break;
      case ';': single = Tok::Semicolon; break;
      case '.': single = Tok::Dot; break;
      case '@': single = Tok::At; break;
      case '+': single = Tok::Plus; break;
      case '-': single = Tok::Minus; break;
      case '*': single = Tok::Star; break;
      case '/': single = Tok::Slash; break;
      case '%': single = Tok::Percent; break;
      case '<': single = Tok::Lt; break;
      case '>': single = Tok::Gt; break;
      case '=': single = Tok::Eq; break;
      case '!': single = Tok::Bang; break;
      case '&': single = Tok::Amp; break;
      default: break;
    }
    if (single == Tok::Invalid) {
      diags.error(file.locate(uint32_t(start)),
                  stringPrintf("unexpected character 0x%02x", unsigned(c)));
      mk(Tok::Invalid, start, start + 1);
      ++i;
      continue;
    }
    mk(single, start, start + 1);
    ++i;
  }
  Token eof;
  eof.kind = Tok::Eof;
  eof.loc = file.locate(uint32_t(src.size()));
  out.push_back(eof);
  return out;
}

//===----------------------------------------------------------------------===//
// Parser
//===----------------------------------------------------------------------===//

const Token& Parser::peek(std::size_t n) const {
  const std::size_t k = std::min(pos_ + n, toks_.size() - 1);
  return toks_[k];
}

Token Parser::consume() { return toks_[pos_++]; }

bool Parser::accept(Tok t) {
  if (kind() == t) {
    ++pos_;
    return true;
  }
  return false;
}

bool Parser::expect(Tok t, const char* what) {
  if (accept(t)) return true;
  const Token& tk = peek();
  d_.error(tk.loc, stringPrintf("expected %s before %s", what, tokenName(tk.kind)));
  throw ParseError("parse error");
  // unreachable
}

[[noreturn]] void Parser::fail(const Token& t, const std::string& msg) {
  d_.error(t.loc, msg);
  throw ParseError("parse error");
}

Expr* Parser::mkExpr(ExprKind k, SourceLoc loc) {
  Expr* e = r_.make<Expr>();
  e->kind = k;
  e->loc = loc;
  return e;
}

int64_t Parser::parseExtent() {
  const Token& t = peek();
  if (t.kind != Tok::IntLit || t.ival <= 0)
    fail(t, "expected a positive integer extent");
  ++pos_;
  return t.ival;
}

const Type* Parser::parseType() {
  const Token& t = peek();
  switch (t.kind) {
    case Tok::KwI64: ++pos_; return tc_.i64Ty();
    case Tok::KwF64: ++pos_; return tc_.f64Ty();
    case Tok::KwBool: ++pos_; return tc_.boolTy();
    case Tok::KwStr: ++pos_; return tc_.strTy();
    case Tok::KwVoid: ++pos_; return tc_.voidTy();
    case Tok::KwCoord: {
      ++pos_;
      expect(Tok::Lt, "'<'");
      const int64_t n = parseExtent();
      expect(Tok::Gt, "'>'");
      if (n > 8) fail(t, "Coord extent must not exceed 8");
      return tc_.get(TK::Coord, uint32_t(n));
    }
    case Tok::KwTensor: {
      ++pos_;
      expect(Tok::Lt, "'<'");
      const Token& elemTok = peek();
      const Type* elem = nullptr;
      if (elemTok.kind == Tok::KwF64) { ++pos_; elem = tc_.f64Ty(); }
      else if (elemTok.kind == Tok::KwI64) { ++pos_; elem = tc_.i64Ty(); }
      else fail(elemTok, "Tensor element type must be f64 or i64");
      expect(Tok::Comma, "','");
      const int64_t n = parseExtent();
      expect(Tok::Gt, "'>'");
      return tc_.get(TK::Tensor, uint32_t(n), elem);
    }
    case Tok::KwHandle: {
      ++pos_;
      expect(Tok::Lt, "'<'");
      const Token& nameTok = peek();
      if (nameTok.kind != Tok::Ident) fail(nameTok, "expected an entity name");
      ++pos_;
      expect(Tok::Gt, "'>'");
      return tc_.get(TK::Handle, 0, nullptr, nameTok.text);
    }
    case Tok::KwSpace: {
      ++pos_;
      expect(Tok::Lt, "'<'");
      const int64_t n = parseExtent();
      expect(Tok::Comma, "','");
      const Token& nameTok = peek();
      if (nameTok.kind != Tok::Ident) fail(nameTok, "expected an entity name");
      ++pos_;
      expect(Tok::Gt, "'>'");
      return tc_.get(TK::Space, uint32_t(n), nullptr, nameTok.text);
    }
    default:
      // `Iter<E>` is the only nominal type spelled with a plain identifier;
      // it is kept out of the keyword table so `Iter` remains a legal entity
      // or variable name elsewhere in the grammar.
      if (t.kind == Tok::Ident && t.text == "Iter") {
        ++pos_;
        expect(Tok::Lt, "'<'");
        const Token& nameTok = peek();
        if (nameTok.kind != Tok::Ident)
          fail(nameTok, "expected an entity name in Iter<E>");
        ++pos_;
        expect(Tok::Gt, "'>'");
        return tc_.get(TK::Iter, 0, nullptr, nameTok.text);
      }
      fail(t, stringPrintf("expected a type before %s", tokenName(t.kind)));
  }
  return tc_.errorType();
}

std::vector<Param> Parser::parseParams() {
  std::vector<Param> params;
  expect(Tok::LParen, "'('");
  if (accept(Tok::RParen)) return params;
  do {
    const Token& nameTok = peek();
    if (nameTok.kind != Tok::Ident) fail(nameTok, "expected a parameter name");
    ++pos_;
    expect(Tok::Colon, "':'");
    Param p;
    p.name = nameTok.text;
    p.loc = nameTok.loc;
    p.ty = parseType();
    params.push_back(p);
  } while (accept(Tok::Comma));
  expect(Tok::RParen, "')'");
  return params;
}

EntityDecl* Parser::parseEntity() {
  expect(Tok::KwEntity, "'entity'");
  const Token& nameTok = peek();
  if (nameTok.kind != Tok::Ident) fail(nameTok, "expected an entity name");
  ++pos_;
  EntityDecl* d = r_.make<EntityDecl>();
  d->name = nameTok.text;
  d->loc = nameTok.loc;
  expect(Tok::LBrace, "'{'");
  while (kind() != Tok::RBrace && kind() != Tok::Eof) {
    const Token& f = peek();
    if (f.kind != Tok::Ident) fail(f, "expected a field name");
    ++pos_;
    expect(Tok::Colon, "':'");
    Param field;
    field.name = f.text;
    field.loc = f.loc;
    field.ty = parseType();
    expect(Tok::Semicolon, "';'");
    d->fields.push_back(field);
  }
  expect(Tok::RBrace, "'}'");
  return d;
}

SpaceDecl* Parser::parseSpace() {
  expect(Tok::KwSpace, "'space'");
  const Token& nameTok = peek();
  if (nameTok.kind != Tok::Ident) fail(nameTok, "expected a space name");
  ++pos_;
  SpaceDecl* d = r_.make<SpaceDecl>();
  d->name = nameTok.text;
  d->loc = nameTok.loc;
  expect(Tok::Colon, "':'");
  const Token& spaceTok = peek();
  if (spaceTok.kind != Tok::KwSpace)
    fail(spaceTok, "expected 'Space<N, Entity>' type annotation");
  ++pos_;
  expect(Tok::Lt, "'<'");
  d->ndim = uint32_t(parseExtent());
  expect(Tok::Comma, "','");
  const Token& entTok = peek();
  if (entTok.kind != Tok::Ident) fail(entTok, "expected an entity name");
  d->entityName = entTok.text;
  ++pos_;
  expect(Tok::Gt, "'>'");
  expect(Tok::Eq, "'='");
  expect(Tok::LBracket, "'['");
  do {
    const Token& n = peek();
    if (n.kind != Tok::IntLit || n.ival <= 0)
      fail(n, "expected a positive dimension");
    ++pos_;
    d->dims.push_back(n.ival);
  } while (accept(Tok::Comma));
  expect(Tok::RBracket, "']'");
  expect(Tok::Semicolon, "';'");
  return d;
}

FnDecl* Parser::parseFn() {
  expect(Tok::KwFn, "'fn'");
  const bool exported = accept(Tok::At);
  const Token& nameTok = peek();
  if (nameTok.kind != Tok::Ident) fail(nameTok, "expected a function name");
  ++pos_;
  FnDecl* f = r_.make<FnDecl>();
  f->name = nameTok.text;
  f->loc = nameTok.loc;
  f->exported = exported;
  f->params = parseParams();
  expect(Tok::Arrow, "'->'");
  f->ret = parseType();
  f->body = parseBlock();
  return f;
}

Stmt* Parser::parseBlock() {
  expect(Tok::LBrace, "'{'");
  Stmt* b = r_.make<Stmt>();
  b->kind = StmtKind::Block;
  b->loc = peek().loc;
  while (kind() != Tok::RBrace && kind() != Tok::Eof) {
    const std::size_t before = pos_;
    try {
      b->stmts.push_back(parseStmt());
    } catch (const ParseError&) {
      // Recover at the next statement boundary.
      while (kind() != Tok::Semicolon && kind() != Tok::RBrace && kind() != Tok::Eof)
        ++pos_;
      accept(Tok::Semicolon);
    }
    if (pos_ == before) ++pos_;  // guarantee progress
  }
  expect(Tok::RBrace, "'}'");
  return b;
}

Stmt* Parser::parseStmt() {
  switch (kind()) {
    case Tok::KwLet:
    case Tok::KwVar: {
      const bool isVar = kind() == Tok::KwVar;
      const Token& kw = consume();
      const Token& nameTok = peek();
      if (nameTok.kind != Tok::Ident) fail(nameTok, "expected a variable name");
      ++pos_;
      Stmt* s = r_.make<Stmt>();
      s->kind = isVar ? StmtKind::VarDecl : StmtKind::Let;
      s->loc = kw.loc;
      s->name = nameTok.text;
      s->isMutable = isVar;
      expect(Tok::Colon, "':'");
      s->declaredType = parseType();
      if (accept(Tok::Eq)) s->init = parseExpr();
      expect(Tok::Semicolon, "';'");
      return s;
    }
    case Tok::KwIf: return parseIf();
    case Tok::KwWhile: return parseWhile();
    case Tok::KwFor: return parseFor();
    case Tok::KwBreak: {
      Stmt* s = r_.make<Stmt>();
      s->kind = StmtKind::Break;
      s->loc = consume().loc;
      expect(Tok::Semicolon, "';'");
      return s;
    }
    case Tok::KwContinue: {
      Stmt* s = r_.make<Stmt>();
      s->kind = StmtKind::Continue;
      s->loc = consume().loc;
      expect(Tok::Semicolon, "';'");
      return s;
    }
    case Tok::KwReturn: return parseReturn();
    case Tok::LBrace: return parseBlock();
    default: return parseSimpleStmt();
  }
}

Stmt* Parser::parseIf() {
  const Token& kw = consume();
  Stmt* s = r_.make<Stmt>();
  s->kind = StmtKind::If;
  s->loc = kw.loc;
  expect(Tok::LParen, "'('");
  s->cond = parseExpr();
  expect(Tok::RParen, "')'");
  s->body = parseBlock();
  if (accept(Tok::KwElse)) {
    if (kind() == Tok::KwIf) s->elseBody = parseIf();
    else s->elseBody = parseBlock();
  }
  return s;
}

Stmt* Parser::parseWhile() {
  const Token& kw = consume();
  Stmt* s = r_.make<Stmt>();
  s->kind = StmtKind::While;
  s->loc = kw.loc;
  expect(Tok::LParen, "'('");
  s->cond = parseExpr();
  expect(Tok::RParen, "')'");
  s->body = parseBlock();
  return s;
}

Stmt* Parser::parseFor() {
  const Token& kw = consume();
  Stmt* s = r_.make<Stmt>();
  s->kind = StmtKind::ForIn;
  s->loc = kw.loc;
  const Token& nameTok = peek();
  if (nameTok.kind != Tok::Ident) fail(nameTok, "expected an iteration variable");
  s->name = nameTok.text;
  ++pos_;
  expect(Tok::KwIn, "'in'");
  s->iterExpr = parseExpr();
  s->body = parseBlock();
  return s;
}

Stmt* Parser::parseReturn() {
  const Token& kw = consume();
  Stmt* s = r_.make<Stmt>();
  s->kind = StmtKind::Return;
  s->loc = kw.loc;
  if (kind() != Tok::Semicolon) s->rhs = parseExpr();
  expect(Tok::Semicolon, "';'");
  return s;
}

Stmt* Parser::parseSimpleStmt() {
  Stmt* s = r_.make<Stmt>();
  s->loc = peek().loc;
  Expr* first = parseExpr();
  if (accept(Tok::Eq)) {
    s->kind = StmtKind::Assign;
    s->lhs = first;
    s->rhs = parseExpr();
  } else {
    s->kind = StmtKind::ExprStmt;
    s->init = first;
  }
  expect(Tok::Semicolon, "';'");
  return s;
}

Expr* Parser::parseExpr(int minPrec) {
  Expr* lhs = parsePrefix();
  while (true) {
    const int p = precedence(kind());
    if (p == 0 || p < minPrec) break;
    const Token op = consume();
    Expr* rhs = parseExpr(p + 1);
    Expr* bin = mkExpr(ExprKind::Binary, op.loc);
    bin->op = int(op.kind);
    bin->args.push_back(lhs);
    bin->args.push_back(rhs);
    lhs = bin;
  }
  return lhs;
}

Expr* Parser::parsePrefix() {
  if (kind() == Tok::Bang || kind() == Tok::Minus || kind() == Tok::Plus) {
    const Token op = consume();
    Expr* operand = parsePrefix();
    Expr* un = mkExpr(ExprKind::Unary, op.loc);
    un->op = int(op.kind);
    un->args.push_back(operand);
    return un;
  }
  return parsePostfix(parsePrimary());
}

Expr* Parser::parsePrimary() {
  const Token& t = peek();
  switch (t.kind) {
    case Tok::IntLit: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::IntLit, t.loc);
      e->ival = t.ival;
      return e;
    }
    case Tok::FloatLit: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::FloatLit, t.loc);
      e->fval = t.fval;
      return e;
    }
    case Tok::StrLit: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::StrLit, t.loc);
      e->sval = t.text;
      return e;
    }
    case Tok::KwTrue:
    case Tok::KwFalse: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::BoolLit, t.loc);
      e->ival = (t.kind == Tok::KwTrue) ? 1 : 0;
      return e;
    }
    case Tok::Ident: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::Var, t.loc);
      e->sval = t.text;
      return e;
    }
    case Tok::LParen: {
      ++pos_;
      Expr* e = parseExpr();
      expect(Tok::RParen, "')'");
      return e;
    }
    case Tok::LBracket: {
      ++pos_;
      Expr* e = mkExpr(ExprKind::Aggregate, t.loc);
      if (kind() != Tok::RBracket) {
        do { e->args.push_back(parseExpr()); } while (accept(Tok::Comma));
      }
      expect(Tok::RBracket, "']'");
      return e;
    }
    default:
      fail(t, stringPrintf("expected an expression before %s", tokenName(t.kind)));
  }
  return nullptr;
}

Expr* Parser::parsePostfix(Expr* base) {
  while (true) {
    if (accept(Tok::LBracket)) {
      Expr* idx = parseExpr();
      expect(Tok::RBracket, "']'");
      Expr* e = mkExpr(ExprKind::Index, base->loc);
      e->args.push_back(base);
      e->args.push_back(idx);
      base = e;
    } else if (accept(Tok::Dot)) {
      const Token& nameTok = peek();
      if (nameTok.kind != Tok::Ident) fail(nameTok, "expected a field name after '.'");
      ++pos_;
      Expr* e = mkExpr(ExprKind::Member, base->loc);
      e->sval = nameTok.text;
      e->args.push_back(base);
      base = e;
    } else if (accept(Tok::LParen)) {
      Expr* e = mkExpr(ExprKind::Call, base->loc);
      e->sval = (base->kind == ExprKind::Var) ? base->sval : std::string_view{};
      if (kind() != Tok::RParen) {
        do { e->args.push_back(parseExpr()); } while (accept(Tok::Comma));
      }
      expect(Tok::RParen, "')'");
      base = e;
    } else {
      break;
    }
  }
  return base;
}

AstModule* Parser::parse() {
  AstModule* m = r_.make<AstModule>();
  while (kind() != Tok::Eof) {
    const std::size_t before = pos_;
    try {
      switch (kind()) {
        case Tok::KwEntity: m->entities.push_back(parseEntity()); break;
        case Tok::KwSpace: m->spaces.push_back(parseSpace()); break;
        case Tok::KwFn: m->functions.push_back(parseFn()); break;
        default: {
          const Token& t = peek();
          fail(t, stringPrintf("expected a top-level declaration before %s",
                               tokenName(t.kind)));
        }
      }
    } catch (const ParseError&) {
      recovering_ = true;
      while (kind() != Tok::Eof && kind() != Tok::KwFn &&
             kind() != Tok::KwEntity && kind() != Tok::KwSpace)
        ++pos_;
    }
    if (pos_ == before) ++pos_;
  }
  return m;
}

//===----------------------------------------------------------------------===//
// Semantic analysis
//===----------------------------------------------------------------------===//

void Sema::declareEntities() {
  for (EntityDecl* d : ast_.entities) {
    if (info_.entityByName.count(d->name)) {
      d_.error(d->loc, "duplicate entity '" + std::string(d->name) + "'");
      continue;
    }
    EntityInfo* e = new EntityInfo();
    e->name = d->name;
    e->decl = d;
    e->type = tc_.get(TK::Entity, 0, nullptr, d->name);
    if (d->fields.size() < 2) {
      d_.error(d->loc, "an entity must declare at least 'at' and 'ext' fields");
      continue;
    }
    if (d->fields[0].name != "at" || d->fields[1].name != "ext" ||
        d->fields[0].ty->kind != TK::Coord || d->fields[1].ty->kind != TK::Coord) {
      d_.error(d->loc,
               "the first two entity fields must be 'at: Coord<N>' and 'ext: Coord<N>'");
      continue;
    }
    e->ndim = d->fields[0].ty->extent;
    if (d->fields[1].ty->extent != e->ndim) {
      d_.error(d->loc, "'at' and 'ext' must have the same coordinate dimension");
      continue;
    }
    uint32_t off = 0;
    bool bad = false;
    for (const Param& f : d->fields) {
      if (f.ty->kind == TK::Entity || f.ty->kind == TK::Space ||
          f.ty->kind == TK::Void || f.ty->kind == TK::Error) {
        d_.error(f.loc, "invalid type for entity field '" + std::string(f.name) + "'");
        bad = true;
        continue;
      }
      FieldInfo fi;
      fi.name = f.name;
      fi.type = f.ty;
      fi.offset = off;
      e->fields.push_back(fi);
      off += f.ty->sizeBytes();
    }
    if (bad) continue;
    e->payloadOffset = e->fields.size() > 2 ? e->fields[2].offset : off;
    e->byteSize = off;
    info_.entities.push_back(e);
    info_.entityByName.emplace(e->name, e);
  }
}

void Sema::declareSpaces() {
  for (SpaceDecl* d : ast_.spaces) {
    if (info_.spaceByName.count(d->name)) {
      d_.error(d->loc, "duplicate space '" + std::string(d->name) + "'");
      continue;
    }
    auto it = info_.entityByName.find(d->entityName);
    if (it == info_.entityByName.end()) {
      d_.error(d->loc, "unknown entity '" + std::string(d->entityName) + "'");
      continue;
    }
    if (d->ndim != it->second->ndim || d->dims.size() != d->ndim) {
      d_.error(d->loc, "space dimension does not match its entity or dimension list");
      continue;
    }
    // The dense directory is O(cells) memory, so the product is the hard
    // limit (2^24 cells = 128 MiB, matching SML_MAX_CELLS in the runtime).
    // A dimension may be larger than floor(64/ndim) Morton bits -- the
    // Morton anchor is only an ordering hint -- but specialization MUST then
    // decline the query (see spaceDims/mortonFits in opt.cpp). Previously
    // the three stages disagreed and high-dimensional queries silently
    // looked up the wrong cell (F5/F19/F24).
    const int64_t lim = int64_t(1) << 24;
    uint64_t cells = 1;
    bool ok = true;
    for (int64_t v : d->dims) {
      if (v <= 0 || v > lim) { ok = false; break; }
      if (cells > kMaxSpaceCells / uint64_t(v)) { ok = false; break; }
      cells *= uint64_t(v);
    }
    if (!ok || cells == 0 || cells > kMaxSpaceCells) {
      d_.error(d->loc, "space too large: each dimension must be in [1, " +
                           std::to_string(lim) + "] and the cell product " +
                           "must not exceed " +
                           std::to_string(kMaxSpaceCells));
      continue;
    }
    SpaceInfo* s = new SpaceInfo();
    s->name = d->name;
    s->ndim = d->ndim;
    s->dims = d->dims;
    s->entity = it->second;
    s->decl = d;
    s->type = tc_.get(TK::Space, d->ndim, nullptr, s->entity->name);
    s->globalSymbol = "sml_space_" + std::string(d->name);
    info_.spaces.push_back(s);
    info_.spaceByName.emplace(s->name, s);
  }
}

void Sema::declareFunctions() {
  for (FnDecl* f : ast_.functions) {
    if (info_.fnByName.count(f->name)) {
      d_.error(f->loc, "duplicate function '" + std::string(f->name) + "'");
      continue;
    }
    FnInfo* fi = new FnInfo();
    fi->name = f->name;
    fi->ret = f->ret;
    fi->exported = f->exported;
    fi->decl = f;
    for (const Param& p : f->params) fi->params.push_back(p.ty);
    fi->linkageName = f->exported ? std::string(f->name)
                                  : "sml_fn_" + std::string(f->name);
    info_.functions.push_back(fi);
    info_.fnByName.emplace(fi->name, fi);
  }
  if (!info_.fnByName.count("main"))
    d_.warning(SourceLoc{}, "module does not declare a 'main' function");
}

Sema::VarBinding* Sema::lookup(std::string_view name) {
  for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
    auto found = it->find(name);
    if (found != it->end()) return &found->second;
  }
  return nullptr;
}

void Sema::pushScope() { scopes_.emplace_back(); }
void Sema::popScope() { scopes_.pop_back(); }

bool Sema::assignable(const Type* dst, const Type* src) const {
  if (tc_.equal(dst, src)) return true;
  if (!dst || !src) return false;
  if (dst->kind == TK::F64 && src->kind == TK::I64) return true;
  // An all-integer aggregate literal is inferred as Coord<N>; allow it to
  // initialise Tensor<f64,N> with implicit element promotion. This MUST be
  // checked before sameShape(), which requires identical `kind` -- Coord and
  // Tensor can never satisfy it, so the old placement made this branch dead
  // code (F8).
  if (dst->kind == TK::Tensor && src->kind == TK::Coord && dst->elem &&
      dst->elem->kind == TK::F64 && dst->extent == src->extent)
    return true;
  if (dst->isAggregate() && src->isAggregate() && tc_.sameShape(dst, src)) {
    if (dst->kind == TK::Coord && src->kind == TK::Coord) return true;
    if (dst->kind == TK::Tensor && src->kind == TK::Tensor)
      return tc_.equal(dst->elem, src->elem) ||
             (dst->elem->kind == TK::F64 && src->elem->kind == TK::I64) ||
             (dst->elem->kind == TK::F64 && src->elem == nullptr);
    return false;
  }
  return false;
}

void Sema::requireType(const Type* actual, const Type* expected, SourceLoc loc,
                       const std::string& context) {
  if (!assignable(expected, actual))
    d_.error(loc, context + ": expected " + expected->describe() + ", got " +
                      (actual ? actual->describe() : "<none>"));
}

/// Overload used at every coercion site: after type-checking, annotate an
/// aggregate literal with the EXPECTED type so IR generation emits f64 stores
/// for each element instead of raw i64 bit patterns. Centralising this here
/// (rather than only in Let/VarDecl) fixes call arguments, assignments and
/// return values in one place (F9). Scalar i64->f64 is deliberately NOT
/// written back: lowerCoerced() emits the I2F instruction from the original
/// integer-typed expression.
void Sema::requireType(Expr* e, const Type* expected, SourceLoc loc,
                       const std::string& context) {
  const Type* actual = e ? e->ty : nullptr;
  requireType(actual, expected, loc, context);
  if (!e || !actual || !expected || !assignable(expected, actual)) return;
  if (expected->isAggregate() && e->kind == ExprKind::Aggregate &&
      !tc_.equal(expected, actual))
    e->ty = expected;
}

std::string Sema::signature(const std::vector<const Type*>& ts) const {
  std::string s = "(";
  for (std::size_t i = 0; i < ts.size(); ++i) {
    if (i) s += ", ";
    s += ts[i] ? ts[i]->describe() : "<none>";
  }
  return s + ")";
}

const Type* Sema::checkExpr(Expr* e) {
  switch (e->kind) {
    case ExprKind::IntLit: return e->ty = tc_.i64Ty();
    case ExprKind::FloatLit: return e->ty = tc_.f64Ty();
    case ExprKind::BoolLit: return e->ty = tc_.boolTy();
    case ExprKind::StrLit: return e->ty = tc_.strTy();
    case ExprKind::Var: {
      VarBinding* b = lookup(e->sval);
      if (!b) {
        d_.error(e->loc, "use of undeclared identifier '" + std::string(e->sval) + "'");
        return e->ty = tc_.errorType();
      }
      return e->ty = b->type;
    }
    case ExprKind::Aggregate: {
      if (e->args.empty()) {
        d_.error(e->loc, "empty aggregate literal is not allowed");
        return e->ty = tc_.errorType();
      }
      bool allInt = true;
      std::vector<const Type*> ts;
      for (Expr* a : e->args) {
        const Type* t = checkExpr(a);
        if (t->kind != TK::I64) allInt = false;
        ts.push_back(t);
      }
      bool valid = true;
      for (const Type* t : ts)
        if (!isNumeric(t) || t->kind != ts[0]->kind) valid = false;
      // Allow implicit i64 -> f64 promotion across elements.
      bool promotable = true;
      for (const Type* t : ts)
        if (t->kind != TK::I64 && t->kind != TK::F64) promotable = false;
      if (!valid && !promotable) {
        d_.error(e->loc, "aggregate elements must all be numeric and of one kind");
        return e->ty = tc_.errorType();
      }
      const bool floatAgg = !allInt || ts[0]->kind == TK::F64;
      if (floatAgg) {
        for (std::size_t i = 0; i < ts.size(); ++i)
          if (ts[i]->kind == TK::I64 && e->args[i]->kind == ExprKind::IntLit)
            e->args[i]->ty = tc_.f64Ty();
        return e->ty = tc_.get(TK::Tensor, uint32_t(e->args.size()), tc_.f64Ty());
      }
      return e->ty = tc_.get(TK::Coord, uint32_t(e->args.size()));
    }
    case ExprKind::Binary: {
      const Type* a = checkExpr(e->args[0]);
      const Type* b = checkExpr(e->args[1]);
      const Tok op = Tok(e->op);
      if (op == Tok::AndAnd || op == Tok::OrOr) {
        requireType(a, tc_.boolTy(), e->loc, "left operand of logical operator");
        requireType(b, tc_.boolTy(), e->loc, "right operand of logical operator");
        return e->ty = tc_.boolTy();
      }
      if (!isNumeric(a) || !isNumeric(b)) {
        d_.error(e->loc, "binary operator requires numeric operands, got " +
                             a->describe() + " and " + b->describe());
        return e->ty = tc_.errorType();
      }
      const bool cmp = op == Tok::EqEq || op == Tok::NotEq || op == Tok::Lt ||
                       op == Tok::Le || op == Tok::Gt || op == Tok::Ge;
      if (cmp) return e->ty = tc_.boolTy();
      return e->ty = (a->kind == TK::F64 || b->kind == TK::F64) ? tc_.f64Ty()
                                                                 : tc_.i64Ty();
    }
    case ExprKind::Unary: {
      const Type* a = checkExpr(e->args[0]);
      const Tok op = Tok(e->op);
      if (op == Tok::Bang) {
        requireType(a, tc_.boolTy(), e->loc, "operand of '!'");
        return e->ty = tc_.boolTy();
      }
      if (!isNumeric(a)) {
        d_.error(e->loc, "unary '-' requires a numeric operand");
        return e->ty = tc_.errorType();
      }
      return e->ty = a;
    }
    case ExprKind::Index: {
      const Type* base = checkExpr(e->args[0]);
      const Type* idx = checkExpr(e->args[1]);
      requireType(idx, tc_.i64Ty(), e->loc, "subscript index");
      if (!base->isAggregate()) {
        d_.error(e->loc, "subscript requires a Coord or Tensor, got " +
                             base->describe());
        return e->ty = tc_.errorType();
      }
      const Type* elem = base->kind == TK::Coord ? tc_.i64Ty()
                                                 : (base->elem ? base->elem : tc_.f64Ty());
      return e->ty = elem;
    }
    case ExprKind::Member: {
      const Type* base = checkExpr(e->args[0]);
      if (base->kind != TK::Handle) {
        d_.error(e->loc,
                 "field access requires a Handle<E>, got " + base->describe());
        return e->ty = tc_.errorType();
      }
      auto it = info_.entityByName.find(base->name);
      if (it == info_.entityByName.end()) {
        d_.error(e->loc, "unknown entity type in handle");
        return e->ty = tc_.errorType();
      }
      e->entity = it->second;
      for (std::size_t i = 0; i < it->second->fields.size(); ++i) {
        if (it->second->fields[i].name == e->sval) {
          e->fieldIndex = int(i);
          return e->ty = it->second->fields[i].type;
        }
      }
      d_.error(e->loc, "entity '" + std::string(it->second->name) +
                           "' has no field '" + std::string(e->sval) + "'");
      return e->ty = tc_.errorType();
    }
    case ExprKind::Call: return checkCall(e);
  }
  return e->ty = tc_.errorType();
}

const Type* Sema::checkBuiltin(Expr* e, Builtin b) {
  e->builtin = b;
  std::vector<const Type*> ts;
  for (Expr* a : e->args) ts.push_back(checkExpr(a));
  const auto arity = [&](std::size_t n) {
    if (ts.size() != n) {
      d_.error(e->loc, "builtin '" + std::string(e->sval) + "' expects " +
                           std::to_string(n) + " arguments, got " +
                           std::to_string(ts.size()));
      return false;
    }
    return true;
  };
  const auto numeric = [&](std::size_t i) {
    if (!isNumeric(ts[i])) {
      d_.error(e->args[i]->loc, "expected a numeric argument");
      return false;
    }
    return true;
  };

  switch (b) {
    case Builtin::Print:
      if (!arity(1)) return e->ty = tc_.errorType();
      if (ts[0]->isVoid() || ts[0]->isError() || ts[0]->isAggregate()) {
        d_.error(e->loc, "print expects a scalar (i64, f64, bool, str, or handle)");
        return e->ty = tc_.errorType();
      }
      return e->ty = tc_.voidTy();
    case Builtin::Sqrt:
    case Builtin::Exp:
    case Builtin::Fabs:
    case Builtin::Sin:
    case Builtin::Cos:
    case Builtin::Log:
    case Builtin::Floor:
      if (!arity(1)) return e->ty = tc_.errorType();
      numeric(0);
      return e->ty = tc_.f64Ty();
    case Builtin::Min:
    case Builtin::Max:
    case Builtin::Pow:
      if (!arity(2)) return e->ty = tc_.errorType();
      numeric(0);
      numeric(1);
      return e->ty = tc_.f64Ty();
    case Builtin::I2F:
      if (!arity(1)) return e->ty = tc_.errorType();
      requireType(ts[0], tc_.i64Ty(), e->loc, "i2f");
      return e->ty = tc_.f64Ty();
    case Builtin::F2I:
      if (!arity(1)) return e->ty = tc_.errorType();
      requireType(ts[0], tc_.f64Ty(), e->loc, "f2i");
      return e->ty = tc_.i64Ty();
    case Builtin::Dist: {
      if (!arity(2)) return e->ty = tc_.errorType();
      if (ts[0]->kind != TK::Coord || ts[1]->kind != TK::Coord ||
          ts[0]->extent != ts[1]->extent) {
        d_.error(e->loc, "dist expects two Coord<N> of equal dimension");
        return e->ty = tc_.errorType();
      }
      return e->ty = tc_.f64Ty();
    }
    case Builtin::Dot: {
      if (!arity(2)) return e->ty = tc_.errorType();
      if (ts[0]->kind != TK::Tensor || ts[1]->kind != TK::Tensor ||
          ts[0]->extent != ts[1]->extent) {
        d_.error(e->loc, "dot expects two Tensor<T,N> of equal length");
        return e->ty = tc_.errorType();
      }
      return e->ty = tc_.f64Ty();
    }
    case Builtin::Sum:
      if (!arity(1)) return e->ty = tc_.errorType();
      if (ts[0]->kind != TK::Tensor) {
        d_.error(e->loc, "sum expects a Tensor");
        return e->ty = tc_.errorType();
      }
      return e->ty = tc_.f64Ty();
    case Builtin::Alloc:
    case Builtin::At:
    case Builtin::Radius:
    case Builtin::Range:
    case Builtin::Knn: {
      if (ts.empty() || ts[0]->kind != TK::Space) {
        d_.error(e->loc, "spatial builtin expects a Space as its first argument");
        return e->ty = tc_.errorType();
      }
      const SpaceInfo* space = nullptr;
      for (const SpaceInfo* s : info_.spaces)
        if (tc_.equal(s->type, ts[0])) { space = s; break; }
      if (!space) {
        for (const SpaceInfo* s : info_.spaces)
          if (s->entity && s->entity->name == ts[0]->name) { space = s; break; }
      }
      if (!space) {
        d_.error(e->loc, "cannot resolve the space for this spatial builtin");
        return e->ty = tc_.errorType();
      }
      e->entity = space->entity;
      const uint32_t n = space->ndim;
      const Type* coord = tc_.get(TK::Coord, n);
      const Type* handle = tc_.get(TK::Handle, 0, space->entity->type,
                                   space->entity->name);
      const Type* iter = tc_.get(TK::Iter, 0, space->entity->type,
                                 space->entity->name);
      if (b == Builtin::Alloc) {
        const std::size_t extra = space->entity->fields.size() - 2;
        if (ts.size() != 3 + extra) {
          d_.error(e->loc, "alloc expects a space, at, ext, and " +
                               std::to_string(extra) + " payload field value(s)");
          return e->ty = tc_.errorType();
        }
        requireType(e->args[1], coord, e->loc, "alloc 'at'");
        requireType(e->args[2], coord, e->loc, "alloc 'ext'");
        for (std::size_t i = 0; i < extra; ++i)
          requireType(e->args[3 + i], space->entity->fields[i + 2].type,
                      e->loc,
                      "alloc payload field '" +
                          std::string(space->entity->fields[i + 2].name) + "'");
        return e->ty = handle;
      }
      if (b == Builtin::At) {
        if (!arity(2)) return e->ty = tc_.errorType();
        requireType(e->args[1], coord, e->loc, "at coordinate");
        return e->ty = handle;
      }
      if (!arity(3)) return e->ty = tc_.errorType();
      requireType(e->args[1], coord, e->loc, "query coordinate");
      if (b == Builtin::Range) requireType(e->args[2], coord, e->loc, "range upper bound");
      else if (b == Builtin::Knn) requireType(e->args[2], tc_.i64Ty(), e->loc, "knn k");
      else numeric(2);
      return e->ty = iter;
    }
    default:
      d_.error(e->loc, "internal builtin is not callable from source");
      return e->ty = tc_.errorType();
  }
}

const Type* Sema::checkCall(Expr* e) {
  auto bit = builtinTable().find(e->sval);
  if (bit != builtinTable().end()) return checkBuiltin(e, bit->second);
  auto it = info_.fnByName.find(e->sval);
  if (it == info_.fnByName.end()) {
    d_.error(e->loc, "unknown function or builtin '" + std::string(e->sval) + "'");
    return e->ty = tc_.errorType();
  }
  e->resolvedFn = it->second;
  std::vector<const Type*> ts;
  for (Expr* a : e->args) ts.push_back(checkExpr(a));
  if (ts.size() != it->second->params.size()) {
    d_.error(e->loc, "function '" + std::string(e->sval) + "' expects " +
                         std::to_string(it->second->params.size()) +
                         " arguments, got " + std::to_string(ts.size()) + " " +
                         signature(ts));
    return e->ty = it->second->ret;
  }
  for (std::size_t i = 0; i < ts.size(); ++i)
    requireType(e->args[i], it->second->params[i], e->args[i]->loc,
                "argument " + std::to_string(i + 1) + " of '" +
                    std::string(e->sval) + "'");
  return e->ty = it->second->ret;
}

void Sema::checkStmt(Stmt* s, const Type* retTy, bool& hasReturn) {
  switch (s->kind) {
    case StmtKind::Block: {
      pushScope();
      for (Stmt* child : s->stmts) checkStmt(child, retTy, hasReturn);
      popScope();
      return;
    }
    case StmtKind::Let:
    case StmtKind::VarDecl: {
      if (s->init) {
        checkExpr(s->init);
        // requireType(Expr*) records the declared aggregate type on the
        // literal, so lowering emits f64 stores for Tensor<f64,N> even when
        // every element was an integer literal (inferred as Coord<N>).
        requireType(s->init, s->declaredType, s->loc,
                    "initializer of '" + std::string(s->name) + "'");
      }
      if (lookup(s->name) && scopes_.back().count(s->name)) {
        d_.error(s->loc, "redeclaration of '" + std::string(s->name) + "'");
        return;
      }
      scopes_.back().emplace(s->name, VarBinding{s->declaredType, s->isMutable, s->loc});
      return;
    }
    case StmtKind::Assign: {
      const Type* lt = checkExpr(s->lhs);
      checkExpr(s->rhs);
      if (s->lhs->kind == ExprKind::Var) {
        VarBinding* b = lookup(s->lhs->sval);
        if (!b) return;
        if (!b->mutable_) {
          d_.error(s->lhs->loc,
                   "assignment to immutable binding '" + std::string(s->lhs->sval) +
                       "' (declare it with 'var')");
          return;
        }
      } else if (s->lhs->kind != ExprKind::Index && s->lhs->kind != ExprKind::Member) {
        d_.error(s->lhs->loc, "expression is not assignable");
        return;
      }
      requireType(s->rhs, lt, s->loc, "assignment");
      return;
    }
    case StmtKind::If: {
      const Type* c = checkExpr(s->cond);
      requireType(c, tc_.boolTy(), s->loc, "if condition");
      bool a = false, b = s->elseBody != nullptr;
      checkStmt(s->body, retTy, a);
      if (s->elseBody) {
        bool e = false;
        checkStmt(s->elseBody, retTy, e);
        b = e;
      }
      hasReturn = hasReturn || (a && b);
      return;
    }
    case StmtKind::While: {
      const Type* c = checkExpr(s->cond);
      requireType(c, tc_.boolTy(), s->loc, "while condition");
      ++loopDepth_;
      bool dummy = false;
      checkStmt(s->body, retTy, dummy);
      --loopDepth_;
      return;
    }
    case StmtKind::ForIn: {
      const Type* it = checkExpr(s->iterExpr);
      if (it->kind != TK::Iter) {
        d_.error(s->iterExpr->loc,
                 "for-in requires a spatial query iterator, got " + it->describe());
        return;
      }
      auto eit = info_.entityByName.find(it->name);
      if (eit == info_.entityByName.end()) {
        d_.error(s->loc, "cannot resolve iterator entity type");
        return;
      }
      s->iterEntity = eit->second;
      ++loopDepth_;
      pushScope();
      scopes_.back().emplace(
          s->name, VarBinding{tc_.get(TK::Handle, 0, eit->second->type,
                                      eit->second->name),
                              false, s->loc});
      bool dummy = false;
      checkStmt(s->body, retTy, dummy);
      popScope();
      --loopDepth_;
      return;
    }
    case StmtKind::Break:
    case StmtKind::Continue:
      if (loopDepth_ == 0)
        d_.error(s->loc, std::string(s->kind == StmtKind::Break ? "break" :
                                                                  "continue") +
                             " outside of a loop");
      return;
    case StmtKind::Return: {
      if (retTy->isVoid()) {
        if (s->rhs)
          d_.error(s->loc, "void function must not return a value");
      } else if (!s->rhs) {
        d_.error(s->loc, "non-void function must return a value");
      } else {
        checkExpr(s->rhs);
        requireType(s->rhs, retTy, s->loc, "return value");
      }
      hasReturn = true;
      return;
    }
    case StmtKind::ExprStmt:
      checkExpr(s->init);
      return;
  }
}

bool Sema::analyze() {
  declareEntities();
  declareSpaces();
  declareFunctions();
  // A single global scope holds the space handles; function scopes nest
  // inside it, so a query such as `radius(grid, c, r)` resolves naturally.
  pushScope();
  for (const SpaceInfo* s : info_.spaces)
    if (!scopes_.back().count(s->name))
      scopes_.back().emplace(s->name, VarBinding{s->type, false, s->decl->loc});
  checkBodies();
  popScope();
  return !d_.hasErrors();
}

void Sema::checkBodies() {
  for (FnInfo* f : info_.functions) {
    pushScope();
    for (std::size_t i = 0; i < f->params.size(); ++i)
      scopes_.back().emplace(f->decl->params[i].name,
                             VarBinding{f->params[i], false, f->decl->params[i].loc});
    bool hasReturn = false;
    checkStmt(f->decl->body, f->ret, hasReturn);
    if (!f->ret->isVoid() && !hasReturn)
      d_.error(f->decl->loc, "function '" + std::string(f->name) +
                                 "' may fall off the end without a return");
    popScope();
  }
}

//===----------------------------------------------------------------------===//
// AST printer
//===----------------------------------------------------------------------===//

namespace {

void indent(std::ostream& os, int n) { os << std::string(n * 2, ' '); }

void dumpExpr(std::ostream& os, const Expr* e, int depth) {
  indent(os, depth);
  os << "Expr(";
  switch (e->kind) {
    case ExprKind::IntLit: os << "Int " << e->ival; break;
    case ExprKind::FloatLit: os << "Float " << e->fval; break;
    case ExprKind::BoolLit: os << "Bool " << (e->ival ? "true" : "false"); break;
    case ExprKind::StrLit: os << "Str " << e->sval; break;
    case ExprKind::Var: os << "Var " << e->sval; break;
    case ExprKind::Aggregate: os << "Aggregate"; break;
    case ExprKind::Binary: os << "Binary op=" << e->op; break;
    case ExprKind::Unary: os << "Unary op=" << e->op; break;
    case ExprKind::Index: os << "Index"; break;
    case ExprKind::Member: os << "Member ." << e->sval; break;
    case ExprKind::Call: os << "Call " << e->sval; break;
  }
  if (e->ty) os << " : " << e->ty->describe();
  if (e->builtin != Builtin::None) os << " builtin=" << int(e->builtin);
  os << ")\n";
  for (const Expr* a : e->args) dumpExpr(os, a, depth + 1);
}

void dumpStmt(std::ostream& os, const Stmt* s, int depth) {
  indent(os, depth);
  os << "Stmt(";
  switch (s->kind) {
    case StmtKind::Block: os << "Block"; break;
    case StmtKind::Let: os << "Let " << s->name; break;
    case StmtKind::VarDecl: os << "Var " << s->name; break;
    case StmtKind::Assign: os << "Assign"; break;
    case StmtKind::If: os << "If"; break;
    case StmtKind::While: os << "While"; break;
    case StmtKind::ForIn: os << "ForIn " << s->name; break;
    case StmtKind::Break: os << "Break"; break;
    case StmtKind::Continue: os << "Continue"; break;
    case StmtKind::Return: os << "Return"; break;
    case StmtKind::ExprStmt: os << "ExprStmt"; break;
  }
  if (s->declaredType) os << " : " << s->declaredType->describe();
  os << ")\n";
  if (s->init) dumpExpr(os, s->init, depth + 1);
  if (s->cond) dumpExpr(os, s->cond, depth + 1);
  if (s->lhs) dumpExpr(os, s->lhs, depth + 1);
  if (s->rhs) dumpExpr(os, s->rhs, depth + 1);
  if (s->iterExpr) dumpExpr(os, s->iterExpr, depth + 1);
  if (s->body) dumpStmt(os, s->body, depth + 1);
  if (s->elseBody) dumpStmt(os, s->elseBody, depth + 1);
  for (const Stmt* c : s->stmts) dumpStmt(os, c, depth + 1);
}

}  // namespace

void dumpAst(std::ostream& os, const AstModule& m) {
  os << "; Spatial-ML AST\n";
  for (const EntityDecl* d : m.entities) {
    os << "entity " << d->name << " {\n";
    for (const Param& f : d->fields)
      os << "  " << f.name << " : " << f.ty->describe() << ";\n";
    os << "}\n";
  }
  for (const SpaceDecl* d : m.spaces) {
    os << "space " << d->name << " : Space<" << d->ndim << ", " << d->entityName
       << "> = [";
    for (std::size_t i = 0; i < d->dims.size(); ++i) {
      if (i) os << ", ";
      os << d->dims[i];
    }
    os << "];\n";
  }
  for (const FnDecl* f : m.functions) {
    os << "fn " << (f->exported ? "@" : "") << f->name << "(";
    for (std::size_t i = 0; i < f->params.size(); ++i) {
      if (i) os << ", ";
      os << f->params[i].name << ": " << f->params[i].ty->describe();
    }
    os << ") -> " << f->ret->describe() << "\n";
    dumpStmt(os, f->body, 1);
  }
}

}  // namespace smlc
