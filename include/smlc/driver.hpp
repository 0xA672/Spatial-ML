//===----------------------------------------------------------------------===//
// driver.hpp - Top-level compilation driver.
//
// Orchestrates: source -> lexer -> parser -> semantic analysis -> IR
// generation -> SSA optimization -> verifier -> x86-64 assembly -> GNU as ->
// link with the C runtime -> native ELF.
//===----------------------------------------------------------------------===//

#pragma once

#include "smlc/back.hpp"
#include "smlc/front.hpp"
#include "smlc/ir.hpp"
#include "smlc/opt.hpp"
#include "smlc/support.hpp"

#include <string>
#include <vector>

namespace smlc {

#ifndef SML_RUNTIME_DIR
#define SML_RUNTIME_DIR "."
#endif

struct CompilerOptions {
  std::string inputPath;
  std::string outputPath;
  std::string asmPath;
  std::string runtimeDir = SML_RUNTIME_DIR;
  OptLevel level = OptLevel::O2;
  bool emitTokens = false;
  bool emitAst = false;
  bool emitIR = false;
  bool emitOptIR = false;
  bool emitAsm = false;
  bool verify = true;
  bool stats = false;
  bool run = false;
  bool keepAsm = false;
  bool verbose = false;
  bool warningsAsErrors = false;
  /// Bypass the profitability gate of spatial specialization (tests / demos).
  bool forceSpatialSpecialize = false;
  /// Emit LLVM IR text instead of (or in addition to) GNU as assembly.
  bool emitLLVM = false;
  /// Compile through the LLVM toolchain when available (clang / llc + gcc).
  bool useLLVM = false;
  /// Extra LLVM optimisation level handed to clang/opt, e.g. "-O3".
  std::string llvmOptLevel = "-O2";
  /// Emit typed `i8*` pointers for LLVM <= 14 instead of opaque `ptr`.
  bool llvmTypedPointers = false;
  /// Compiler used to lower the .ll file (default: clang from PATH).
  std::string llvmCC = "clang";
};

struct CompileReport {
  bool ok = false;
  int exitCode = 1;             // compilation status (0 on success)
  int programExitCode = 0;      // F17: status of the compiled program under --run
  std::string message;
  std::string asmPath;
  std::string elfPath;
  std::string programOutput;
  OptimizationReport optimization;
  CodegenStats codegen;
  VerifierResult verifier;
  CompileStats stats;
  uint32_t diagnosticCount = 0;
};

/// Compile a single translation unit. Diagnostics and progress are written to
/// `log`; the returned report contains all machine-readable results.
CompileReport compileFile(const CompilerOptions& options, std::ostream& log);

/// Helper used by the CLI and tests: run a compiled program and capture stdout.
std::string runProgram(const std::string& path, int& exitCode);

}  // namespace smlc
