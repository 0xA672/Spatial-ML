//===----------------------------------------------------------------------===//
// support.hpp - Foundation services shared by every stage of the compiler.
//
// Contains: source location tracking, a structured diagnostic engine, a
// region (arena) allocator for compiler-lifetime objects, the interned type
// system, and a lightweight statistics/timing facility.
//
// The region allocator follows D. R. Hanson, "Fast allocation and deallocation
// of memory based on object lifetimes" (Software: Practice & Experience,
// 1990): every IR/AST object has compile-time lifetime, so individual frees
// are unnecessary and bulk reclamation is both faster and safer.
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace smlc {

//===----------------------------------------------------------------------===//
// Space limits (shared by Sema, specialization and the C runtime)
//===----------------------------------------------------------------------===//

/// A 64-bit interleaved Morton key holds floor(64/ndim) bits per dimension.
/// This is the only physically meaningful coordinate ceiling; Sema, IRGen,
/// the specialization pass and runtime/sml_space.c all derive from it.
inline uint32_t mortonBits(uint32_t ndim) { return 64u / (ndim ? ndim : 1u); }

inline int64_t maxSpaceDim(uint32_t ndim) {
  const uint32_t bits = mortonBits(ndim);
  const int64_t byMorton =
      bits >= 62 ? (int64_t(1) << 24) : ((int64_t(1) << bits) - 1);
  const int64_t byDecl = int64_t(1) << 24;
  return byMorton < byDecl ? byMorton : byDecl;
}

/// Dense directory cap: 2^24 cells * 8 bytes = 128 MiB. Must match
/// SML_MAX_CELLS in runtime/sml_space.c.
inline constexpr uint64_t kMaxSpaceCells = uint64_t(1) << 24;

//===----------------------------------------------------------------------===//
// Source locations
//===----------------------------------------------------------------------===//

struct SourceLoc {
  uint32_t line = 1;
  uint32_t column = 1;
  uint32_t offset = 0;

  bool operator<(const SourceLoc& o) const { return offset < o.offset; }
};

class SourceFile {
 public:
  SourceFile() = default;
  SourceFile(std::string path, std::string text);

  const std::string& path() const { return path_; }
  const std::string& text() const { return text_; }
  std::string_view view() const { return text_; }

  /// Return the (line, column) for a byte offset. Uses a precomputed line
  /// table so diagnostics are O(log lines).
  SourceLoc locate(uint32_t offset) const;
  /// Return the full text of a 1-based line without its terminating newline.
  std::string_view lineText(uint32_t line) const;
  uint32_t lineCount() const { return uint32_t(line_starts_.size()); }

 private:
  std::string path_;
  std::string text_;
  std::vector<uint32_t> line_starts_;
};

//===----------------------------------------------------------------------===//
// Diagnostics
//===----------------------------------------------------------------------===//

enum class Severity : uint8_t { Note, Warning, Error };

struct Diagnostic {
  Severity severity = Severity::Error;
  SourceLoc loc;
  std::string message;
};

class DiagnosticEngine {
 public:
  DiagnosticEngine() = default;
  DiagnosticEngine(const DiagnosticEngine&) = delete;
  DiagnosticEngine& operator=(const DiagnosticEngine&) = delete;

  void error(SourceLoc loc, std::string msg) { emit(Severity::Error, loc, std::move(msg)); }
  void warning(SourceLoc loc, std::string msg) { emit(Severity::Warning, loc, std::move(msg)); }
  void note(SourceLoc loc, std::string msg) { emit(Severity::Note, loc, std::move(msg)); }

  bool hasErrors() const { return errors_ != 0; }
  uint32_t errorCount() const { return errors_; }
  uint32_t warningCount() const { return warnings_; }
  const std::vector<Diagnostic>& diagnostics() const { return items_; }

  /// Render diagnostics in a Clang-like format with source excerpt and caret.
  void print(std::ostream& os, const SourceFile& file) const;

 private:
  void emit(Severity s, SourceLoc loc, std::string msg);
  std::vector<Diagnostic> items_;
  uint32_t errors_ = 0;
  uint32_t warnings_ = 0;
};

//===----------------------------------------------------------------------===//
// Region allocator
//===----------------------------------------------------------------------===//

class Region {
 public:
  explicit Region(std::size_t block_size = 1u << 16) : block_size_(block_size) {}
  Region(const Region&) = delete;
  Region& operator=(const Region&) = delete;

  void* allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t));

  template <typename T, typename... Args>
  T* make(Args&&... args) {
    void* mem = allocate(sizeof(T), alignof(T));
    return ::new (mem) T(std::forward<Args>(args)...);
  }

  template <typename T>
  T* makeArray(std::size_t count) {
    void* mem = allocate(sizeof(T) * count, alignof(T));
    T* p = static_cast<T*>(mem);
    for (std::size_t i = 0; i < count; ++i) ::new (p + i) T();
    return p;
  }

  /// Intern a string so that AST/IR names have stable pointers for the whole
  /// compilation session.
  std::string_view intern(std::string_view s);

  std::size_t bytesAllocated() const { return bytes_allocated_; }
  std::size_t blockCount() const { return blocks_.size(); }

  void reset();

 private:
  struct Block {
    std::unique_ptr<std::byte[]> data;
    std::size_t capacity = 0;
    std::size_t used = 0;
  };
  void grow(std::size_t min_bytes);

  std::vector<Block> blocks_;
  std::unordered_map<std::string_view, std::string_view> interned_;
  std::size_t block_size_ = 0;
  std::size_t bytes_allocated_ = 0;
};

//===----------------------------------------------------------------------===//
// Type system
//===----------------------------------------------------------------------===//

enum class TK : uint8_t {
  Void,
  I64,
  F64,
  Bool,
  Str,
  Ptr,       // untyped address value; semantic checking is done by Sema
  Coord,     // Coord<N>  : N x i64
  Tensor,    // Tensor<T,N> : N x T (T is i64 or f64)
  Space,     // Space<N,E> : runtime handle for a coordinate space
  Handle,    // Handle<E> : entity id, resolves through the runtime arena
  Iter,      // Iter<E>   : opaque spatial-query cursor, only used by for-in
  Entity,    // nominal entity record type (never a first-class value)
  Error      // poison type used for error recovery
};

struct Type {
  TK kind = TK::Error;
  uint32_t extent = 0;    // element count / space dimension
  const Type* elem = nullptr;  // element / entity / pointee type
  std::string_view name;  // nominal name for Entity / Space / Handle / Iter

  bool isScalar() const {
    return kind == TK::I64 || kind == TK::F64 || kind == TK::Bool ||
           kind == TK::Ptr || kind == TK::Str || kind == TK::Space ||
           kind == TK::Handle || kind == TK::Iter;
  }
  bool isAggregate() const { return kind == TK::Coord || kind == TK::Tensor; }
  bool isInteger() const { return kind == TK::I64 || kind == TK::Bool; }
  bool isFloating() const { return kind == TK::F64; }
  bool isVoid() const { return kind == TK::Void; }
  bool isError() const { return kind == TK::Error; }

  /// Number of 8-byte machine words occupied by a *value* of this type.
  /// Aggregates live in memory; the returned count is their element count.
  uint32_t words() const {
    if (isAggregate()) return extent;
    if (isVoid()) return 0;
    return 1;
  }
  uint32_t sizeBytes() const { return words() * 8u; }

  const Type* elementType() const;
  std::string describe() const;
};

class TypeContext {
 public:
  explicit TypeContext(Region& region);

  const Type* get(TK kind, uint32_t extent = 0, const Type* elem = nullptr,
                  std::string_view name = {});
  const Type* ptrTo(const Type* /*pointee*/) { return ptr_; }
  const Type* errorType() const { return err_; }

  const Type* voidTy() const { return void_; }
  const Type* i64Ty() const { return i64_; }
  const Type* f64Ty() const { return f64_; }
  const Type* boolTy() const { return bool_; }
  const Type* strTy() const { return str_; }
  const Type* ptrTy() const { return ptr_; }

  bool equal(const Type* a, const Type* b) const;
  /// Structural equality ignoring entity nominal names (used for builtin
  /// overload resolution where only shape matters).
  bool sameShape(const Type* a, const Type* b) const;

 private:
  struct Key {
    TK kind;
    uint32_t extent;
    const Type* elem;
    std::string_view name;
    bool operator==(const Key& o) const {
      return kind == o.kind && extent == o.extent && elem == o.elem &&
             name == o.name;
    }
  };
  struct KeyHash {
    std::size_t operator()(const Key& k) const {
      std::size_t h = std::hash<uint32_t>()(uint32_t(k.kind) * 131u + k.extent);
      h ^= std::hash<const Type*>()(k.elem) + 0x9e3779b9u + (h << 6) + (h >> 2);
      h ^= std::hash<std::string_view>()(k.name) + 0x9e3779b9u + (h << 6) + (h >> 2);
      return h;
    }
  };

  Region& region_;
  std::unordered_map<Key, const Type*, KeyHash> cache_;
  const Type* void_ = nullptr;
  const Type* i64_ = nullptr;
  const Type* f64_ = nullptr;
  const Type* bool_ = nullptr;
  const Type* str_ = nullptr;
  const Type* ptr_ = nullptr;
  const Type* err_ = nullptr;
};

//===----------------------------------------------------------------------===//
// Statistics and misc utilities
//===----------------------------------------------------------------------===//

class CompileStats {
 public:
  void addCounter(std::string key, uint64_t delta = 1) { counters_[std::move(key)] += delta; }
  void addTime(std::string key, double ms) { timings_[std::move(key)] += ms; }
  uint64_t counter(const std::string& key) const {
    auto it = counters_.find(key);
    return it == counters_.end() ? 0 : it->second;
  }
  void dump(std::ostream& os) const;

 private:
  std::unordered_map<std::string, uint64_t> counters_;
  std::unordered_map<std::string, double> timings_;
};

class ScopedTimer {
 public:
  ScopedTimer(CompileStats& stats, std::string key)
      : stats_(stats), key_(std::move(key)),
        start_(std::chrono::steady_clock::now()) {}
  ~ScopedTimer() {
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - start_)
                          .count();
    stats_.addTime(key_, ms);
  }

 private:
  CompileStats& stats_;
  std::string key_;
  std::chrono::steady_clock::time_point start_;
};

std::string stringPrintf(const char* fmt, ...);
inline std::size_t hashCombine(std::size_t a, std::size_t b) {
  return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
}
std::string readFile(const std::string& path, bool& ok);
bool writeFile(const std::string& path, const std::string& content);

}  // namespace smlc
