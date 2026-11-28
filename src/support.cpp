//===----------------------------------------------------------------------===//
// support.cpp - Implementation of compiler foundation services.
//===----------------------------------------------------------------------===//

#include "smlc/support.hpp"

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace smlc {

//===----------------------------------------------------------------------===//
// SourceFile
//===----------------------------------------------------------------------===//

SourceFile::SourceFile(std::string path, std::string text)
    : path_(std::move(path)), text_(std::move(text)) {
  line_starts_.push_back(0);
  for (uint32_t i = 0; i < text_.size(); ++i)
    if (text_[i] == '\n') line_starts_.push_back(i + 1);
}

SourceLoc SourceFile::locate(uint32_t offset) const {
  if (offset > text_.size()) offset = uint32_t(text_.size());
  auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), offset);
  const uint32_t idx = uint32_t(it - line_starts_.begin()) - 1u;
  SourceLoc loc;
  loc.line = idx + 1;
  loc.column = offset - line_starts_[idx] + 1;
  loc.offset = offset;
  return loc;
}

std::string_view SourceFile::lineText(uint32_t line) const {
  if (line == 0 || line > line_starts_.size()) return {};
  const uint32_t start = line_starts_[line - 1];
  uint32_t end = (line < line_starts_.size()) ? line_starts_[line] : uint32_t(text_.size());
  if (end > start && text_[end - 1] == '\n') --end;
  if (end > start && text_[end - 1] == '\r') --end;
  return std::string_view(text_).substr(start, end - start);
}

//===----------------------------------------------------------------------===//
// DiagnosticEngine
//===----------------------------------------------------------------------===//

void DiagnosticEngine::emit(Severity s, SourceLoc loc, std::string msg) {
  items_.push_back(Diagnostic{s, loc, std::move(msg)});
  if (s == Severity::Error) ++errors_;
  if (s == Severity::Warning) ++warnings_;
}

void DiagnosticEngine::print(std::ostream& os, const SourceFile& file) const {
  for (const Diagnostic& d : items_) {
    const char* sev = d.severity == Severity::Error
                          ? "error"
                          : (d.severity == Severity::Warning ? "warning" : "note");
    const char* colour = d.severity == Severity::Error
                             ? "\x1b[1;31m"
                             : (d.severity == Severity::Warning ? "\x1b[1;33m"
                                                                : "\x1b[1;36m");
    os << file.path() << ':' << d.loc.line << ':' << d.loc.column << ": " << colour
       << sev << "\x1b[0m: " << d.message << '\n';
    const auto line = file.lineText(d.loc.line);
    if (!line.empty()) {
      os << "  " << d.loc.line << " | " << line << '\n';
      os << "  " << std::string(std::to_string(d.loc.line).size(), ' ') << " | ";
      const uint32_t skip = std::min<uint32_t>(d.loc.column - 1, uint32_t(line.size()));
      os << std::string(skip, ' ') << "\x1b[1;32m^\x1b[0m\n";
    }
  }
}

//===----------------------------------------------------------------------===//
// Region
//===----------------------------------------------------------------------===//

void Region::grow(std::size_t min_bytes) {
  const std::size_t cap = std::max(block_size_, min_bytes);
  Block b;
  b.data = std::make_unique<std::byte[]>(cap);
  b.capacity = cap;
  b.used = 0;
  blocks_.push_back(std::move(b));
}

void* Region::allocate(std::size_t bytes, std::size_t alignment) {
  if (bytes == 0) bytes = 1;
  if (alignment == 0) alignment = 1;
  if (blocks_.empty()) grow(bytes + alignment);
  Block& b = blocks_.back();
  const std::size_t base = reinterpret_cast<std::uintptr_t>(b.data.get()) + b.used;
  const std::size_t aligned = (base + alignment - 1) & ~(alignment - 1);
  const std::size_t pad = aligned - base;
  if (b.used + pad + bytes > b.capacity) {
    grow(bytes + alignment);
    return allocate(bytes, alignment);
  }
  b.used += pad + bytes;
  bytes_allocated_ += pad + bytes;
  return reinterpret_cast<void*>(aligned);
}

std::string_view Region::intern(std::string_view s) {
  auto it = interned_.find(s);
  if (it != interned_.end()) return it->second;
  char* mem = static_cast<char*>(allocate(s.size() + 1, 1));
  std::memcpy(mem, s.data(), s.size());
  mem[s.size()] = '\0';
  std::string_view stored(mem, s.size());
  interned_.emplace(stored, stored);
  return stored;
}

void Region::reset() {
  blocks_.clear();
  interned_.clear();
  bytes_allocated_ = 0;
}

//===----------------------------------------------------------------------===//
// Type / TypeContext
//===----------------------------------------------------------------------===//

const Type* Type::elementType() const {
  if (kind == TK::Tensor) return elem ? elem : nullptr;
  if (kind == TK::Coord) return nullptr;  // implicitly i64
  return elem;
}

std::string Type::describe() const {
  switch (kind) {
    case TK::Void: return "void";
    case TK::I64: return "i64";
    case TK::F64: return "f64";
    case TK::Bool: return "bool";
    case TK::Str: return "str";
    case TK::Ptr: return "ptr";
    case TK::Coord: return "Coord<" + std::to_string(extent) + ">";
    case TK::Tensor:
      return "Tensor<" + (elem ? elem->describe() : "f64") + "," +
             std::to_string(extent) + ">";
    case TK::Space:
      return "Space<" + std::to_string(extent) + "," + std::string(name) + ">";
    case TK::Handle: return "Handle<" + std::string(name) + ">";
    case TK::Iter: return "Iter<" + std::string(name) + ">";
    case TK::Entity: return std::string(name);
    case TK::Error: return "<error>";
  }
  return "<unknown>";
}

TypeContext::TypeContext(Region& region) : region_(region) {
  void_ = get(TK::Void);
  i64_ = get(TK::I64);
  f64_ = get(TK::F64);
  bool_ = get(TK::Bool);
  str_ = get(TK::Str);
  ptr_ = get(TK::Ptr);
  err_ = get(TK::Error);
}

const Type* TypeContext::get(TK kind, uint32_t extent, const Type* elem,
                             std::string_view name) {
  Key key{kind, extent, elem, name};
  auto it = cache_.find(key);
  if (it != cache_.end()) return it->second;
  Type* t = region_.make<Type>();
  t->kind = kind;
  t->extent = extent;
  t->elem = elem;
  t->name = name.empty() ? std::string_view{} : region_.intern(name);
  cache_.emplace(key, t);
  return t;
}

bool TypeContext::equal(const Type* a, const Type* b) const {
  if (a == b) return true;
  if (!a || !b) return false;
  if (a->kind != b->kind || a->extent != b->extent || a->name != b->name)
    return false;
  // Entity-bearing types are nominal: the entity name is the identity, so
  // the (informational) `elem` pointer must not participate in equality.
  if (a->kind == TK::Tensor) return equal(a->elem, b->elem);
  return true;
}

bool TypeContext::sameShape(const Type* a, const Type* b) const {
  if (!a || !b) return false;
  if (a->kind != b->kind || a->extent != b->extent) return false;
  if (a->kind == TK::Tensor) return sameShape(a->elem, b->elem);
  return true;
}

//===----------------------------------------------------------------------===//
// Stats / utilities
//===----------------------------------------------------------------------===//

void CompileStats::dump(std::ostream& os) const {
  std::vector<std::string> keys;
  for (const auto& kv : counters_) keys.push_back(kv.first);
  std::sort(keys.begin(), keys.end());
  os << "counters:\n";
  for (const auto& k : keys)
    os << "  " << std::left << std::setw(38) << k << counters_.at(k) << '\n';
  std::vector<std::string> tkeys;
  for (const auto& kv : timings_) tkeys.push_back(kv.first);
  std::sort(tkeys.begin(), tkeys.end());
  os << "timings (ms):\n";
  for (const auto& k : tkeys)
    os << "  " << std::left << std::setw(38) << k << std::fixed
       << std::setprecision(3) << timings_.at(k) << '\n';
}

std::string stringPrintf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  va_list copy;
  va_copy(copy, ap);
  const int n = std::vsnprintf(nullptr, 0, fmt, copy);
  va_end(copy);
  std::string out;
  if (n > 0) {
    out.resize(static_cast<std::size_t>(n));
    std::vsnprintf(out.data(), out.size() + 1, fmt, ap);
  }
  va_end(ap);
  return out;
}

std::string readFile(const std::string& path, bool& ok) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    ok = false;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  ok = true;
  return ss.str();
}

bool writeFile(const std::string& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  return out.good();
}

}  // namespace smlc
