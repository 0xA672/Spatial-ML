//===----------------------------------------------------------------------===//
// main.cpp - smlc command-line driver.
//===----------------------------------------------------------------------===//

#include "smlc/driver.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {

const char* kUsage = R"USAGE(smlc - Spatial-ML compiler (x86-64 / System V AMD64)

Usage:
  smlc [options] <input.sml>

Optimization:
  -O0            SSA promotion + CFG cleanup + DCE only
  -O1            SCCP, instcombine, GVN, DCE
  -O2            (default) O1 + LICM, strength reduction, inlining,
                 spatial specialization, iterative fixpoint
  -O3            O2 with a larger inline threshold and extra rounds
  -Os            size-oriented pipeline (no inlining)

Output:
  -o <path>      output executable (default: <input>.out)
  --asm <path>   assembly output path (default: <output>.s)
  --keep-asm     keep the generated .s file
  --emit-tokens  dump the token stream
  --emit-ast     dump the typed AST
  --emit-ir      dump SSA IR before optimization
  --emit-ir-opt  dump SSA IR after optimization
  --emit-asm     print the generated x86-64 assembly
  --stats        print optimization and codegen statistics
  --verify       verify SSA IR after every pass (default)
  --no-verify    skip IR verification
  --run          execute the produced program and print its output
  --runtime-dir <dir>   directory containing the C runtime sources
  -v, --verbose  verbose driver trace
  -Werror        treat warnings as errors
  --force-spatial-specialize  bypass the query-specialization cost model

LLVM backend (optional; needs clang/LLVM on the TARGET machine only):
  --emit-llvm    emit LLVM IR into <input>.ll, no toolchain invoked
  --llvm         compile through clang/LLVM instead of GNU as
  --llvm-opt <flag>     optimisation flag for clang (default: -O2)
  --llvm-cc <path>      compiler used to lower .ll (default: clang)
  --llvm-typed-pointers use i8* instead of opaque ptr (LLVM <= 14)

  --version      print version
  -h, --help     print this message
)USAGE";

smlc::OptLevel parseLevel(const std::string& s) {
  if (s == "-O0") return smlc::OptLevel::O0;
  if (s == "-O1") return smlc::OptLevel::O1;
  if (s == "-O2") return smlc::OptLevel::O2;
  if (s == "-O3") return smlc::OptLevel::O3;
  if (s == "-Os") return smlc::OptLevel::Os;
  return smlc::OptLevel::O2;
}

}  // namespace

int main(int argc, char** argv) {
  smlc::CompilerOptions opt;
  std::vector<std::string> positional;
  bool showHelp = false, showVersion = false;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") showHelp = true;
    else if (a == "--version") showVersion = true;
    else if (a == "-O0" || a == "-O1" || a == "-O2" || a == "-O3" || a == "-Os")
      opt.level = parseLevel(a);
    else if (a == "-o" && i + 1 < argc) opt.outputPath = argv[++i];
    else if (a == "--asm" && i + 1 < argc) opt.asmPath = argv[++i];
    else if (a == "--runtime-dir" && i + 1 < argc) opt.runtimeDir = argv[++i];
    else if (a == "--emit-tokens") opt.emitTokens = true;
    else if (a == "--emit-ast") opt.emitAst = true;
    else if (a == "--emit-ir") opt.emitIR = true;
    else if (a == "--emit-ir-opt") opt.emitOptIR = true;
    else if (a == "--emit-asm") opt.emitAsm = true;
    else if (a == "--stats") opt.stats = true;
    else if (a == "--verify") opt.verify = true;
    else if (a == "--no-verify") opt.verify = false;
    else if (a == "--run") opt.run = true;
    else if (a == "--keep-asm") opt.keepAsm = true;
    else if (a == "-v" || a == "--verbose") opt.verbose = true;
    else if (a == "-Werror") opt.warningsAsErrors = true;
    else if (a == "--force-spatial-specialize") opt.forceSpatialSpecialize = true;
    else if (a == "--emit-llvm") opt.emitLLVM = true;
    else if (a == "--llvm") opt.useLLVM = true;
    else if (a == "--llvm-typed-pointers") opt.llvmTypedPointers = true;
    else if (a == "--llvm-opt" && i + 1 < argc) opt.llvmOptLevel = argv[++i];
    else if (a == "--llvm-cc" && i + 1 < argc) opt.llvmCC = argv[++i];
    else if (!a.empty() && a[0] == '-') {
      std::cerr << "smlc: unknown option '" << a << "'\n";
      return 2;
    } else {
      positional.push_back(a);
    }
  }

  if (showVersion) {
    std::cout << "smlc 1.0.0 (Spatial-ML compiler, x86_64-unknown-linux-gnu)\n";
    return 0;
  }
  if (showHelp || positional.empty()) {
    std::cout << kUsage;
    return positional.empty() && !showHelp ? 2 : 0;
  }
  if (positional.size() != 1) {
    std::cerr << "smlc: expected exactly one input file\n";
    return 2;
  }
  opt.inputPath = positional[0];

  smlc::CompileReport report = smlc::compileFile(opt, std::cout);
  if (opt.run && !report.programOutput.empty())
    std::cout << report.programOutput;
  if (!report.ok) {
    std::cerr << "smlc: " << report.message << "\n";
    return report.exitCode ? report.exitCode : 1;
  }
  if (opt.verbose)
    std::cerr << "smlc: " << report.message << " -> " << report.elfPath << "\n";
  // F17: a failing compiled program must fail the compiler invocation too.
  return opt.run ? report.programExitCode : report.exitCode;
}
