//===----------------------------------------------------------------------===//
// back.hpp - x86-64 code generation.
//
// Register allocation follows Poletto & Sarkar, "Linear Scan Register
// Allocation", TOPLAS 21(5), 1999, with an explicit caller-saved save/restore
// sequence around calls and per-value home slots (a standard spill-everywhere
// refinement). Out-of-SSA translation uses parallel copies on CFG edges; values
// participating in phis are pinned to distinct home slots, which makes the set
// of copies trivially parallel. See Boissinot et al., CGO 2009, for the
// coalescing alternative this design deliberately trades away.
//
// ABI: System V AMD64. Aggregates are passed by pointer, aggregate returns use
// a hidden sret pointer in rdi, f64 arguments/returns use xmm0..xmm7/xmm0.
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/ir.hpp"

namespace smlc {

enum class RegClass : uint8_t { GPR, SSE, None };

struct LiveInterval {
  Value* value = nullptr;
  uint32_t start = 0;
  uint32_t end = 0;
  RegClass cls = RegClass::GPR;
  int reg = -1;         // physical register index, -1 when spilled
  bool spilled = true;
  uint32_t home = 0;    // byte offset below rbp
};

struct RegAllocResult {
  std::unordered_map<Value*, int> phys;
  std::unordered_map<Value*, uint32_t> home;
  std::unordered_map<Inst*, int64_t> slotOffset;  // Op::Slot frame offsets
  std::vector<LiveInterval> intervals;
  uint32_t frameSize = 0;
  uint32_t spills = 0;
  uint32_t argTempBase = 0;
  uint32_t maxCallArgs = 0;
  /// Number of 8-byte stack slots reserved at the bottom of the frame for
  /// arguments that do not fit in the SysV register files. Keeping this area
  /// disjoint from the staged-argument temporaries prevents a stack-argument
  /// write from clobbering a temp that has not been read yet.
  uint32_t maxStackArgs = 0;
};

RegClass regClassOf(const Type* ty);
RegAllocResult allocateRegisters(Function& fn);

struct CodegenStats {
  uint32_t functions = 0;
  uint32_t instructions = 0;
  uint32_t spills = 0;
  uint32_t frameBytes = 0;
  uint32_t calls = 0;
  uint32_t phiCopies = 0;
  uint32_t floatConstants = 0;
  uint32_t globals = 0;
};

struct CodegenResult {
  std::string asmText;
  CodegenStats stats;
};

/// Emit a complete GNU-as translation unit for the whole module.
CodegenResult emitX86_64(Module& m, CompileStats* stats = nullptr);

}  // namespace smlc
