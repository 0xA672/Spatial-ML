//===----------------------------------------------------------------------===//
// driver.cpp - End-to-end compilation pipeline.
//===----------------------------------------------------------------------===//

#include "smlc/driver.hpp"
#include "smlc/llvmir.hpp"

#include <sys/wait.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace smlc {

namespace {

std::string shellQuote(const std::string& s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out += "'";
  return out;
}

/// Quote a *command with arguments* (e.g. `--llvm-cc "python3 tools/x.py"`).
/// Quoting the whole string would turn it into one executable name containing
/// a space; split on whitespace and quote each token individually instead.
std::string shellQuoteCommand(const std::string& s) {
  std::ostringstream out;
  std::istringstream iss(s);
  std::string tok;
  bool first = true;
  while (iss >> tok) {
    if (!first) out << ' ';
    out << shellQuote(tok);
    first = false;
  }
  return out.str();
}

std::string defaultAsmPath(const CompilerOptions& o) {
  if (!o.asmPath.empty()) return o.asmPath;
  const std::string ext = (o.emitLLVM || o.useLLVM) ? ".ll" : ".s";
  if (!o.outputPath.empty()) return o.outputPath + ext;
  return o.inputPath + ext;
}

std::string defaultElfPath(const CompilerOptions& o) {
  if (!o.outputPath.empty()) return o.outputPath;
  // Only a dot in the FILE NAME is an extension separator. Searching the
  // whole path turned `dir.with.dot/file.sml` into `dir.out` (F22).
  const std::size_t slash = o.inputPath.find_last_of('/');
  const std::size_t dot = o.inputPath.find_last_of('.');
  if (dot == std::string::npos ||
      (slash != std::string::npos && dot < slash))
    return o.inputPath + ".out";
  return o.inputPath.substr(0, dot) + ".out";
}

void dumpTokens(std::ostream& os, const std::vector<Token>& toks) {
  os << "; Tokens\n";
  for (const Token& t : toks) {
    os << t.loc.line << ":" << t.loc.column << "  " << std::left
       << std::setw(18) << tokenName(t.kind) << "  " << t.text << "\n";
    if (t.kind == Tok::Eof) break;
  }
  os << "\n";
}

}  // namespace

std::string runProgram(const std::string& path, int& exitCode) {
  std::string cmd = shellQuote(path) + " 2>&1";
  FILE* pipe = popen(cmd.c_str(), "r");
  if (!pipe) {
    exitCode = -1;
    return {};
  }
  std::string out;
  char buf[4096];
  while (fgets(buf, sizeof(buf), pipe)) out += buf;
  const int rc = pclose(pipe);
  exitCode = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
  return out;
}

CompileReport compileFile(const CompilerOptions& options, std::ostream& log) {
  CompileReport report;
  report.asmPath = defaultAsmPath(options);
  report.elfPath = defaultElfPath(options);
  // IR-only mode produces no executable, so let `-o` name the .ll file
  // directly instead of appending a second .ll suffix to it.
  if (options.emitLLVM && !options.useLLVM && !options.outputPath.empty())
    report.asmPath = options.outputPath;

  bool ok = false;
  std::string source = readFile(options.inputPath, ok);
  if (!ok) {
    report.message = "cannot read input file: " + options.inputPath;
    return report;
  }
  SourceFile file(options.inputPath, std::move(source));
  DiagnosticEngine diags;
  Region region;
  TypeContext types(region);
  SemanticInfo sema;

  if (options.verbose) log << "[driver] lexing " << options.inputPath << "\n";
  std::vector<Token> tokens = lex(file, diags);
  if (options.emitTokens) dumpTokens(log, tokens);
  if (diags.hasErrors()) {
    diags.print(log, file);
    report.message = "lexical analysis failed";
    report.diagnosticCount = diags.errorCount();
    return report;
  }

  Parser parser(file, std::move(tokens), region, types, diags);
  AstModule* ast = parser.parse();
  if (diags.hasErrors()) {
    diags.print(log, file);
    report.message = "parsing failed";
    report.diagnosticCount = diags.errorCount();
    return report;
  }
  if (options.emitAst) dumpAst(log, *ast);

  Sema semaCheck(*ast, types, sema, diags);
  const bool semaOk = semaCheck.analyze();
  const bool warnAsError =
      options.warningsAsErrors && diags.warningCount() > 0;
  if (!semaOk || diags.hasErrors() || warnAsError) {
    // Always render diagnostics when there is anything to show; previously
    // warning-only cases were silently dropped and -Werror was a no-op (F17).
    diags.print(log, file);
    report.message = (warnAsError && !diags.hasErrors() && semaOk)
                         ? "warnings treated as errors"
                         : "semantic analysis failed";
    report.diagnosticCount = diags.errorCount() + diags.warningCount();
    return report;
  }
  if (diags.warningCount() > 0) diags.print(log, file);
  if (options.verbose)
    log << "[driver] " << sema.functions.size() << " functions, "
        << sema.spaces.size() << " spaces, " << sema.entities.size()
        << " entities\n";

  Module module(region, types, sema);
  IRGenerator irgen(module, *ast, diags);
  if (!irgen.generate() || diags.hasErrors()) {
    diags.print(log, file);
    report.message = "IR generation failed";
    report.diagnosticCount = diags.errorCount();
    return report;
  }
  if (options.emitIR) {
    log << "; ===== IR before optimization =====\n";
    printModule(log, module);
  }

  PassManager pm(module, options.level, &report.stats,
                 options.forceSpatialSpecialize, options.verify);
  report.optimization = pm.run();
  if (options.stats) log << report.optimization.summary();
  if (!report.optimization.verifierErrors.empty()) {
    log << "IR verifier errors (per-pass):\n";
    for (const std::string& e : report.optimization.verifierErrors)
      log << "  " << e << "\n";
    report.message = "IR verification failed during optimization";
    return report;
  }

  if (options.verify) {
    report.verifier = verifyModule(module);
    if (!report.verifier.ok()) {
      log << "IR verifier errors:\n";
      for (const std::string& e : report.verifier.errors) log << "  " << e << "\n";
      report.message = "IR verification failed";
      return report;
    }
    if (options.verbose) log << "[driver] IR verifier: OK\n";
  }

  if (options.emitOptIR) {
    log << "; ===== IR after optimization =====\n";
    printModule(log, module);
  }

  const bool llvmMode = options.emitLLVM || options.useLLVM;
  CodegenResult cg = llvmMode
      ? emitLLVMIR(module, options.llvmTypedPointers, &report.stats)
      : emitX86_64(module, &report.stats);
  report.codegen = cg.stats;
  if (options.emitAsm || options.emitLLVM) log << cg.asmText;
  if (!writeFile(report.asmPath, cg.asmText)) {
    report.message = std::string("cannot write ") +
                     (llvmMode ? "LLVM IR" : "assembly") + ": " +
                     report.asmPath;
    return report;
  }
  if (options.verbose)
    log << "[driver] emitted " << cg.asmText.size() << " bytes of "
        << (llvmMode ? "LLVM IR" : "x86-64 asm") << "\n";

  auto dumpStats = [&]() {
    if (!options.stats) return;
    report.stats.dump(log);
    log << "codegen: " << report.codegen.instructions << " machine ops, "
        << report.codegen.calls << " calls, " << report.codegen.phiCopies
        << " phi copies, " << report.codegen.frameBytes << " max frame bytes, "
        << report.codegen.spills << " spilled values, "
        << report.codegen.floatConstants << " FP constants, "
        << report.codegen.globals << " globals\n";
  };

  // IR-only mode needs no LLVM installation: emit the .ll text and stop. This
  // lets a machine without clang/llc still produce an artifact that can be
  // compiled wherever LLVM *is* available (or validated with llvm-as/opt).
  if (options.emitLLVM && !options.useLLVM) {
    dumpStats();
    report.ok = true;
    report.exitCode = 0;
    report.message = "LLVM IR emitted (" + report.asmPath + ")";
    return report;
  }

  const std::string runtimeRegion = options.runtimeDir + "/sml_region.c";
  const std::string runtimeSpace = options.runtimeDir + "/sml_space.c";
  std::ostringstream cmd;
  if (options.useLLVM) {
    cmd << shellQuoteCommand(options.llvmCC) << " " << options.llvmOptLevel
        << " -no-pie -Wno-override-module -o " << shellQuote(report.elfPath)
        << " " << shellQuote(report.asmPath) << " ";
  } else {
    cmd << "gcc -no-pie -O2 -std=c11 -o " << shellQuote(report.elfPath) << " "
        << shellQuote(report.asmPath) << " ";
  }

  // A build system (or the regression harness) may precompile the C runtime
  // once and pass SML_RUNTIME_OBJS as a whitespace-separated list of .o paths.
  // Linking objects directly avoids recompiling two C translation units on
  // every single invocation. Fall back to the sources when the variable is
  // unset, malformed, or points at missing files.
  bool usedObjects = false;
  if (const char* env = std::getenv("SML_RUNTIME_OBJS")) {
    if (*env) {
      std::istringstream iss(env);
      std::vector<std::string> paths;
      std::string p;
      while (iss >> p) paths.push_back(p);
      bool allPresent = !paths.empty();
      for (const std::string& q : paths) {
        std::ifstream f(q, std::ios::binary);
        if (!f.good()) {
          allPresent = false;
          break;
        }
      }
      if (allPresent) {
        for (const std::string& q : paths) cmd << shellQuote(q) << " ";
        usedObjects = true;
      }
    }
  }
  if (!usedObjects)
    cmd << shellQuote(runtimeRegion) << " " << shellQuote(runtimeSpace) << " ";
  cmd << "-I" << shellQuote(options.runtimeDir) << " -lm 2>&1";
  if (options.verbose) log << "[driver] linking: " << cmd.str() << "\n";
  FILE* pipe = popen(cmd.str().c_str(), "r");
  std::string linkLog;
  if (pipe) {
    char buf[4096];
    while (fgets(buf, sizeof(buf), pipe)) linkLog += buf;
    const int rc = pclose(pipe);
    if (rc != 0) {
      report.message = options.useLLVM
          ? "LLVM toolchain failed (is '" + options.llvmCC +
                "' on PATH and able to read .ll?):\n" + linkLog
          : "assembler/linker failed:\n" + linkLog;
      return report;
    }
  } else {
    report.message = "failed to launch the assembler/linker";
    return report;
  }
  if (!linkLog.empty() && options.verbose) log << linkLog;

  if (!options.keepAsm && !options.emitLLVM)
    std::remove(report.asmPath.c_str());

  if (options.run) {
    int rc = 0;
    report.programOutput = runProgram(report.elfPath, rc);
    report.programExitCode = rc;  // compilation status stays separate (F17)
  }
  dumpStats();
  report.ok = true;
  report.exitCode = 0;
  report.message = "compilation succeeded";
  return report;
}

}  // namespace smlc
