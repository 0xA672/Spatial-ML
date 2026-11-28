# smlc — The Spatial-ML Compiler
<img width="1536" height="1024" alt="image" src="https://github.com/user-attachments/assets/d04d3de4-6df2-4962-a46b-c3fcb9b44920" />

A research-grade, self-contained compiler for **Spatial-ML**, a statically
typed systems language in which memory is an integer coordinate lattice.
Entity allocation, spatial queries, and ML-style numeric kernels are language
primitives. There are two code-generation paths:

* **Native (default).** Emits **x86-64 (System V AMD64)** assembly via GNU
  `as`/`ld` and links against a small C runtime. No external code generator,
  no third-party libraries.
* **LLVM IR (optional).** Emits a portable textual `.ll` translation unit
  from the *same* optimised SSA module. Producing that text needs no LLVM
  installation; lowering it does, and can be delegated to `clang` (or to
  LLVM's in-process API via `tools/llvm_cc.py`).

```
source.sml ──▶ lexer ──▶ Pratt parser ──▶ semantic analysis ──▶ AST
           ──▶ SSA IR generation ──▶ mem2reg ──▶ optimization pipeline
           ──▶ IR verifier (after every pass) ──┬──▶ linear-scan RA ──▶ x86-64 asm ──▶ gcc/as/ld
                                               └──▶ LLVM IR text ──▶ clang / LLVM ──▶ native ELF
```

## Quick start

Requirements: `g++` with C++17, `gcc` with C11, GNU `as`/`ld`, GNU `make`,
`libm`, an x86-64 Linux host. (CMake ≥ 3.16 is optional.) The optional LLVM
path additionally needs `clang` on the target machine — **not** on the machine
that only emits `.ll`.

```bash
make                        # builds build/smlc
make test                   # runs the full regression suite (95 cases)
./build/smlc --help

./build/smlc -O3 --stats --run examples/attention.sml
./build/smlc -O2 --emit-ir-opt --emit-asm examples/range_query.sml
./build/smlc -O0 --emit-tokens --emit-ast examples/hello.sml
bash tools/bench.sh         # reproducible performance harness

# LLVM backend
./build/smlc --emit-llvm -O2 -o hello.ll examples/hello.sml   # text only
./build/smlc --llvm -O2 -o hello examples/hello.sml            # via clang
./build/smlc --llvm --llvm-cc "python3 tools/llvm_cc.py" \
    -o hello examples/hello.sml                                # via llvmlite
```

The compiler defaults to `-O2`. Use `--asm <file>` and `--keep-asm` to inspect
the generated assembly; `-o <file>` controls the executable (or the `.ll` file
in IR-only mode). Under `--run`, `smlc` returns the compiled program's exit
status, so it can be used directly in CI.

## A program

```sml
entity Feature {
  at:   Coord<3>;
  ext:  Coord<3>;
  data: Tensor<f64, 4>;
  bias: f64;
}

space grid : Space<3, Feature> = [32, 32, 8];

fn weighted(q: Tensor<f64, 4>, w: f64) -> f64 {
  return sum(q) * w + 0.5;
}

fn @main() -> i64 {
  let one: Coord<3> = [1, 1, 1];
  let c:   Coord<3> = [3, 3, 0];
  let t:   Tensor<f64, 4> = [1.0, 0.0, 0.0, 0.0];
  let h: Handle<Feature> = alloc(grid, c, one, t, 0.5);

  var total: f64 = 0.0;
  let q: Iter<Feature> = radius(grid, c, 2.0);
  for e in q {
    total = total + e.bias;      // entity fields resolve through the arena
  }
  print(total);
  print(weighted(t, 2.0));
  return 0;
}
```

`Space<N,E>` is a compile-time descriptor. `alloc` places an entity record into
the coordinate space and returns an opaque `Handle<E>`. `at`, `range`,
`radius`, and `knn` return `Iter<E>` values consumed by `for ... in`. Fields of
a handle are loaded by byte offset from the runtime arena; there is no pointer
arithmetic in the source language.

## What is implemented

| Area | Content |
| --- | --- |
| Front end | Hand-written lexer (diagnostics with caret), recursive-descent + Pratt parser, two-pass semantic analysis with a nominal type system and error recovery |
| IR | Typed three-address SSA, explicit CFG, use-def lists, IR verifier, textual IR printer |
| Analyses | Lengauer–Tarjan dominators with Euler-interval dominance queries, dominance frontiers, natural-loop recognition |
| SSA construction | Cytron-style mem2reg with iterated dominance frontiers and trivial-phi elimination |
| Optimizations | SCCP, instruction combining, GVN, DCE, safe LICM, strength reduction, cost-model inlining, CFG simplification, **profitability-gated compile-time spatial query specialization** |
| Back end | Linear-scan register allocation, caller-saved save/restore, parallel-copy out-of-SSA translation, full SysV AMD64 stack-argument handling, hidden sret, integer/SSE register classes, 16-byte stack alignment |
| LLVM backend | Textual LLVM IR emitter (opaque `ptr` / typed `i8*`), optional clang or llvmlite lowering, verifier-checked IR for every example |
| Runtime | Region allocator, dense coordinate directory, Morton Z-order keys, MBR block pruning, re-entrant kd-tree kNN with a bounded max-heap, lazy index rebuild, query iterators |
| Tooling | Five optimization levels, AST/IR/assembly/LLVM dumps, per-pass statistics, verifier after every pass, 95-case regression suite, ABI probes, spatial oracle, performance harness, Makefile + CMake |

## Verification status

`make test` currently reports **95 passed, 0 failed** on this machine
(g++ 11.4.0, gcc 11.4.0, x86-64 Linux). The suite checks:

- golden program output at all five optimization levels (semantic preservation),
- six negative compile tests with exact diagnostic substrings,
- SSA verifier acceptance for every example at `-O3`, and per-pass verification,
- that constant spatial queries lower to `sml_query_codes` when forced, and
  that the profitability gate declines cold queries,
- that `-O3` measurably shrinks IR (e.g. `optimize.sml` 63 → 27 instructions),
- **ABI conformance**: an assembly-level probe loads sentinels into
  `rbx/r12–r15` across a generated call; 12 integer and 9 f64 parameters are
  passed intact at every level; `sret` returns `rax`,
- **runtime correctness**: a C oracle cross-checks `range`/`radius` against the
  dense directory before *and after* `knn`, plus `k` clamping,
- **front end / CLI**: aggregate promotion in call args, assignments and
  returns; 4-D Morton budgets; `--run` exit-code propagation; visible warnings
  and working `-Werror`; dotted directory names,
- **LLVM**: IR emission, verifier acceptance, and a codegen round-trip that
  matches the native golden output where an LLVM installation is available.

See `docs/TESTING.md` and `docs/PERFORMANCE.md` for methodology and measured
numbers. Reproduce with `bash tools/bench.sh`.

## Documentation

| Document | Contents |
| --- | --- |
| `docs/LANGUAGE_SPEC.md` | Full grammar, type system, typing rules, builtins, memory model, semantics |
| `docs/ARCHITECTURE.md` | Pipeline, IR instruction set, analyses, pass ordering, design rationale |
| `docs/CODEGEN_AND_ABI.md` | Register allocation, frame layout, calling convention, out-of-SSA translation |
| `docs/RESEARCH.md` | Papers and prior systems that inform each component, with code anchors |
| `docs/PERFORMANCE.md` | Benchmark methodology, measured results, honest analysis |
| `docs/TESTING.md` | Regression suite, golden files, negative tests, how to extend |

All source comments are English by project convention.

## Repository layout

```
include/smlc/     public headers (support, front, ir, opt, back, llvmir, driver)
src/              compiler implementation (9 translation units)
runtime/          C runtime + public ABI header
examples/         five language examples with golden outputs
tools/            benchmark harness/workloads, llvm_cc.py clang shim
tests/            run_tests.sh, llvm_ir_check.sh, golden/, cases/,
                  repro/ (bug reproductions), abi/ (C/assembly probes)
docs/             English design and reference documentation
Makefile          primary build (CMakeLists.txt is an equivalent alternative)
```

## Scope and honest limitations

This is a complete, working optimizing compiler for a deliberately small
language, not a general-purpose production toolchain. Known boundaries:

- Target is **x86-64 Linux only**; there is no ARM backend, no object-file
  writer of our own (we emit GNU `as` syntax), and no linker of our own.
- No separate compilation, modules, generics, closures, exceptions, GC, or
  concurrency primitives. Each invocation compiles one translation unit.
- Aggregate values always live in memory; there is no SROA or aggregate
  register promotion. `knn` uses a kd-tree in the runtime, not a compile-time
  index.
- The dense coordinate directory is `O(cells)` in memory. Very large or very
  sparse spaces should use a sparse index (documented in `docs/ARCHITECTURE.md`).
- Register allocation uses conservative single-range live intervals with
  pinned phi homes; spills are correct but not minimal. There is no instruction
  scheduling, no vectorization beyond scalar SSE2, and no peephole pass on
  machine code.
- Optimization is heuristic (fixed pass schedule, no profile-guided or
  polyhedral code generation). The polyhedral literature informs the spatial
  specialization pass but is not implemented as a general ILP scheduler.
- The LLVM path uses `fptosi`, which is poison for NaN/out-of-range `f2i`
  values, while the native `cvttsd2si` returns `INT64_MIN`. Constant folding
  now refuses such values; runtime `f2i` on non-finite input remains a
  documented backend difference.
- A 64-bit Morton key can only specialise queries whose coordinates fit
  `floor(64/ndim)` bits. Higher-dimensional spaces still work through the
  generic runtime query path; they simply do not get a compile-time table.

These are documented rather than hidden: the verifier, the golden suite, and
the benchmark harness exist precisely so that every claim is checkable.
