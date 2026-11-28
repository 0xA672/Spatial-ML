# smlc — The Spatial-ML Compiler

A production-style, self-contained compiler for **Spatial-ML**, a statically
typed systems language in which memory is an integer coordinate lattice.
Entity allocation, spatial queries, and ML-style numeric kernels are language
primitives. The compiler emits native **x86-64 (System V AMD64)** machine code
via GNU `as`/`ld` and links against a small C runtime. No LLVM, no external
code generator, no third-party libraries.

```
source.sml ──▶ lexer ──▶ Pratt parser ──▶ semantic analysis ──▶ AST
           ──▶ SSA IR generation ──▶ mem2reg ──▶ optimization pipeline
           ──▶ IR verifier ──▶ linear-scan register allocation
           ──▶ x86-64 assembly ──▶ gcc/as/ld ──▶ native ELF + C runtime
```

## Quick start

Requirements: `g++` with C++17, `gcc` with C11, GNU `as`/`ld`, GNU `make`,
`libm`, an x86-64 Linux host. (CMake ≥ 3.16 is optional.)

```bash
make                        # builds build/smlc
make test                   # runs the full regression suite
./build/smlc --help

./build/smlc -O3 --stats --run examples/attention.sml
./build/smlc -O2 --emit-ir-opt --emit-asm examples/range_query.sml
./build/smlc -O0 --emit-tokens --emit-ast examples/hello.sml
bash tools/bench.sh         # reproducible performance harness
```

The compiler defaults to `-O2`. Use `--asm <file>` and `--keep-asm` to inspect
the generated assembly; `-o <file>` controls the executable path.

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
| Optimizations | SCCP, instruction combining, GVN, DCE, LICM, strength reduction, cost-model inlining, CFG simplification, **compile-time spatial query specialization** |
| Back end | Linear-scan register allocation, caller-saved save/restore, parallel-copy out-of-SSA translation, System V AMD64 calling convention, hidden sret, integer/SSE register classes, prologue/epilogue, 16-byte stack alignment |
| Runtime | Region allocator, dense coordinate directory, Morton Z-order keys, MBR block pruning, kd-tree kNN, lazy index rebuild, query iterators |
| Tooling | Five optimization levels, AST/IR/assembly dumps, statistics, verifier, 50-case regression suite, performance harness, Makefile + CMake |

## Verification status

`make test` currently reports **50 passed, 0 failed** on this machine
(g++ 11.4.0, gcc 11.4.0, x86-64 Linux). The suite checks:

- golden program output at all five optimization levels (semantic preservation),
- six negative compile tests with exact diagnostic substrings,
- SSA verifier acceptance for every example at `-O3`,
- that constant spatial queries really lower to `sml_query_codes`,
- that `-O3` measurably shrinks IR (e.g. `optimize.sml` 63 → 27 instructions),
- all diagnostic/dump driver flags.

See `docs/TESTING.md` and `docs/PERFORMANCE.md` for methodology and measured
numbers. Reproduce with `bash tools/bench.sh`.

## Documentation (all English)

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
include/smlc/     public headers (support, front, ir, opt, back, driver)
src/              compiler implementation (8 translation units)
runtime/          C runtime + public ABI header
examples/         five language examples with golden outputs
tools/            reproducible benchmark harness and workloads
tests/            run_tests.sh, golden/*.expected, cases/*.sml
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

These are documented rather than hidden: the verifier, the golden suite, and
the benchmark harness exist precisely so that every claim is checkable.
