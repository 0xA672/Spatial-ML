//===----------------------------------------------------------------------===//
// llvmir.hpp - Optional LLVM IR text backend.
//
// This backend emits textual LLVM IR (.ll) from the same typed SSA Module used
// by the native x86-64 emitter. It deliberately has NO link-time dependency on
// the LLVM SDK: the compiler only produces text, and the driver hands that
// text to `clang` / `llc` when a toolchain is present. That makes the feature
// usable on machines without LLVM development headers while letting machines
// that DO have LLVM run their full optimisation and code-generation pipeline.
//
// Two pointer syntaxes are supported:
//   * opaque `ptr` (default; LLVM >= 15, clang >= 15)
//   * typed  `i8*` (compatibility mode for LLVM 14 and older)
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/back.hpp"

namespace smlc {

/// Emit a complete LLVM IR translation unit for the whole module.
/// `typedPointers` selects `i8*` instead of opaque `ptr`.
CodegenResult emitLLVMIR(Module& m, bool typedPointers = false,
                         CompileStats* stats = nullptr);

}  // namespace smlc
