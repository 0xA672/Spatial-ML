# Research Foundations and Prior Work

This document maps each compiler component to the literature that informs it
and to the exact place in the code where the idea appears. It also states,
explicitly, which well-known techniques are **not** implemented, so the design
is not overclaimed.

---

## 1. Parsing, types, and diagnostics

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Pratt, V. R., "Top down operator precedence", *SJCC / ACM*, 1973 | Binding-power expression parsing instead of a large precedence grammar | `src/front.cpp :: Parser::parseExpr` |
| Aho, Lam, Sethi, Ullman, *Compilers: Principles, Techniques, and Tools*, 2nd ed., 2006 | Recursive descent for statements, two-pass semantic analysis, scope stacks, caret diagnostics | `src/front.cpp` |
| Hanson, D. R., "Fast allocation and deallocation of memory based on object lifetimes", *Software: Practice and Experience* 20(1), 1990 | Region (arena) allocation of AST/IR nodes with compile-session lifetime | `src/support.cpp :: Region` |
| Cardelli, L. & Wegner, P., "On understanding types, data abstraction, and polymorphism", *Computing Surveys* 17(4), 1985 | Nominal typing for `Handle<E>`, `Space<N,E>`, `Iter<E>` | `TypeContext`, `Sema` |

The two-pass declaration strategy (declare all module-level names first, then
check bodies) is the standard fix for forward references in a single-pass
language. Aggregate-literal type inference with `i64 -> f64` promotion follows
the usual subtyping-free coercion rule; the declared type is written back onto
the literal so lowering can select f64 stores.

---

## 2. Dataflow, SSA, and analysis

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Kildall, G. A., "A unified approach to global program optimization", *POPL*, 1973 | Lattice-based dataflow framework | `SCCPEngine`, `joinLattice` |
| Lengauer, T. & Tarjan, R. E., "A fast algorithm for finding dominators in a flowgraph", *TOPLAS* 1(1), 1979 | Near-linear-time dominators with semidominators, `eval`/`compress`, and an Euler tour for O(1) dominance queries | `src/ir.cpp :: DominatorTree` |
| Cytron, R., Ferrante, J., Rosen, B. K., Wegman, M. N. & Zadeck, F. K., "Efficiently computing static single assignment form and the control dependence graph", *TOPLAS* 13(4), 1991 | Dominance frontiers, iterated DF phi placement, dominator-tree renaming (mem2reg), trivial-phi elimination | `DominanceFrontier`, `runMem2Reg` |
| Wegman, M. N. & Zadeck, F. K., "Constant propagation with conditional branches", *TOPLAS* 13(2), 1991 | Sparse conditional constant propagation with executable-edge tracking and optimistic phi evaluation | `src/opt.cpp :: SCCPEngine` |
| Allen, F. E. & Cocke, J., "A catalogue of optimizing transformations", 1971; Muchnick, *Advanced Compiler Design and Implementation*, 1997 | Natural-loop (back-edge) recognition, preheaders, loop-invariant code motion | `LoopInfo`, `passLICM` |
| Cooper & Torczon, *Engineering a Compiler*, 2nd ed., 2011 | Pass ordering, fixpoint iteration, verify-after-every-pass discipline | `PassManager::run`, `normalize()` |

**Implementation note worth recording.** The dominator implementation indexes
every auxiliary array by DFS number, never by basic-block index. Mixing the
two produces a tree that is silently wrong: unreachable blocks are skipped,
some loops report spurious idom parents, and mem2reg then leaves loads
un-renamed. This class of bug is why the verifier runs by default and why the
regression suite compares output at all five optimization levels.

Likewise, trivial-phi elimination must require **all** non-self operands to be
the same value; treating constants as ignorable collapses loop induction
variables into their initial value and turns a terminating loop into an
infinite one. Both bugs were found and fixed during this project's test work.

---

## 3. Value-based optimizations

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Briggs, P., Cooper, K. D. & Simpson, L. T., "Value numbering", *Software: Practice and Experience* 27(6), 1997 | Dominator-scoped value numbering with commutative-key normalization | `passGVN` |
| Click, C., "Global code motion / global value numbering", *PLDI*, 1995 | Hash-consing style value numbers (contrast: our simpler scoped table) | `passGVN` (contrast only) |
| Muchnick, *Advanced Compiler Design and Implementation*, 1997 | Algebraic identities, strength reduction of `x * 2^k`, dead-code mark-sweep from side-effect roots | `passInstCombine`, `passStrengthReduction`, `passDCE` |
| Scheifler, R. W., "An analysis of inline substitution for a structured programming language", *CACM* 20(9), 1977 | Cost-model gated inlining of small leaf functions | `passInliner` |

The pass schedule is a fixed sequence of rounds (2 at `-O2`, 3 at `-O3`), not
a general equality-saturation or e-graph system. `normalizePhis()` re-derives
phi predecessor lists after every CFG rewrite, preserving known incoming
values; this is the standard correctness requirement for any edge-rewriting
pass on SSA form.

---

## 4. Spatial indexing and the language-level idea

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Morton, G. M., "A computer oriented geodetic data base and a new technique in file sequencing", IBM Canada, 1966 | Z-order (Morton) bit interleaving for locality-preserving linearization of an N-D lattice | `sml_morton_encode`, `passSpatialSpecialization` |
| Guttman, A., "R-trees: a dynamic index structure for spatial searching", *SIGMOD*, 1984 | Minimum-bounding-rectangle grouping and pruning of whole blocks before testing entities | `sml_space.c` MBR blocks, `box_min_dist2` |
| Bentley, J. L., "Multidimensional binary search trees used for associative searching", *CACM* 18(9), 1975 | kd-tree with branch-and-bound kNN | `sml_space.c` kd-tree path |
| de Berg et al., *Computational Geometry: Algorithms and Applications*, 3rd ed., 2008 | Lower-bound distance from a query point to an MBR for pruning | `box_min_dist2` |
| Samet, H., *Foundations of Multidimensional and Metric Data Structures*, 2006 | Quadtree/region-query framing and the dense-directory vs. sparse-index trade-off | `docs/ARCHITECTURE.md` scaling limits |

The characteristic design choice is that spatial queries are **language
primitives**, not library calls: the front end type-checks `Space<N,E>` and
`Iter<E>`, the optimizer recognizes `sml_query_range` / `sml_query_radius`
with constant geometry, and the compiler emits a private sorted Morton-key
table plus a call to `sml_query_codes`. The runtime then reads the dense
coordinate directory with zero runtime geometry computation. This is closer to
compile-time query planning in spatial databases than to a general optimizer
pass, and it is the main research-flavoured contribution of the project.

The dense directory is `O(cells)` in memory with O(1) point queries. Morton
order groups nearby coordinates into 8-entity MBR blocks for range/radius
pruning. The kd-tree handles kNN. These three structures share one arena of
byte-exact entity records.

---

## 5. Register allocation, out-of-SSA, and ABI

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Poletto, M. & Sarkar, V., "Linear scan register allocation", *TOPLAS* 21(5), 1999 | Live intervals sorted by start, expiry-driven free pool, furthest-end spilling; separate GPR/SSE scans | `src/back.cpp :: allocateRegisters` |
| Boissinot, B., Darmaillacq, A., Dinechin, B. de, Guillon, C., Herrmann, J. & Rastello, F., "Revisiting out-of-SSA translation for correctness, code quality, and efficiency", *CGO*, 2009 | Parallel copies on CFG edges; our pinned-home scheme is the deliberately conservative alternative to full coalescing | `emitPhiCopies`, `include/smlc/back.hpp` header comment |
| Appel, A. W., *Modern Compiler Implementation in C*, 1998 | Spill-everywhere home slots, caller-saved save/restore around calls | `writeResult`, `emitCall` |
| "System V Application Binary Interface, AMD64 Architecture Processor Supplement" | Integer args in `rdi rsi rdx rcx r8 r9`, f64 in `xmm0..xmm7`, hidden sret, 16-byte stack alignment | `abiGpr`, `emitCall`, `src/driver.cpp` |
| Intel 64 and IA-32 Architectures Software Developer's Manuals; SSE2 | `movsd/addsd/ucomisd/cvtsi2sd/cvttsd2si`, `cqo`+`idivq` | `emitInst`, `emitCompare` |

Pinning all phi-related values to distinct home slots eliminates register-
location cycles at edges, at the cost of extra moves. The number of phi copies
is reported in `--stats` so the trade-off is measurable. See
`docs/CODEGEN_AND_ABI.md` for the exact frame layout and instruction table.

---

## 6. Verification and testing methodology

| Reference | Idea used | Anchor |
| --- | --- | --- |
| Necula, G. C. et al., proof-carrying / translation-validation tradition; LLVM `opt -verify` practice | An in-pipeline SSA verifier that fails the build rather than emitting a wrong executable | `verifyModule`, called after every pass and at end of pipeline (enabled by default) |
| Appel, *Modern Compiler Implementation*; Cooper & Torczon, *Engineering a Compiler* | Golden output tests across optimization levels as the semantic-preservation oracle | `tests/run_tests.sh`, `tests/golden/` |
| McConnell, S., *Code Complete*, 2nd ed., 2004 (negative-test practice) | Negative compile tests asserting exact diagnostic substrings, not just a nonzero exit | `tests/cases/*.sml` |

Differential testing across five optimization levels caught three real defects
in this codebase: the trivial-phi rule, the dominator DFS/index mismatch, and
missing `i64 -> f64` promotion on scalar and aggregate initializers. Each is
documented in `docs/TESTING.md`.

---

## 7. Related systems and what is deliberately out of scope

| System / technique | Relation |
| --- | --- |
| LLVM (Lattner & Adve, *CGO*, 2004) | Same SSA/pass/verifier philosophy. `smlc` owns its IR, passes and native backend; an **optional** textual LLVM IR emitter (`src/llvmir.cpp`) reuses the same optimised module. LLVM is not an SDK/link dependency of the compiler binary — only an optional lowering tool on the target machine |
| MLIR / polyhedral compilers: Feautrier, "Some efficient solutions to the affine scheduling problem", *IJPP*, 1992; Bondhugula et al., PLuTo, *PLDI*, 2008 | Inform the *idea* of compile-time spatial reasoning; **not implemented** as a general affine scheduler |
| Halide (Ragan-Kelley et al., *PLDI*, 2013) | Similar separation of algorithm from schedule for dense domains; no schedule language here |
| Equality saturation / e-graphs (Tate et al., *POPL*, 2009) | **Not implemented**; fixed pass schedule instead |
| Graph-coloring register allocation (Chaitin, 1982; Briggs et al., 1994) | **Not implemented**; conservative linear scan with pinned homes instead |
| SROA / aggregate promotion, instruction scheduling, auto-vectorization | **Not implemented**; aggregates always live in memory, scalar SSE2 only |

The polyhedral literature is cited as motivation, not as a claimed capability.
`passSpatialSpecialization` is a specialized constant-geometry transformation
over a bounded cell count, not an ILP-based loop scheduler. Any statement in
the README about "spatial query specialization" refers precisely to this pass.

---

## 8. Reproducibility

Every claim in this document has a code anchor or a command that reproduces it:

```bash
make test                          # 95 checks: golden, diagnostics, verifier,
                                   # ABI probes, spatial oracle, LLVM round-trip
bash tools/bench.sh                # performance, including the specialization delta
./build/smlc -O3 --force-spatial-specialize --emit-ir-opt \
    --keep-asm --asm /tmp/a.s examples/attention.sml
grep -n 'sml_query_codes\|sml_qcodes_' /tmp/a.s
./build/smlc --emit-llvm -O2 -o /tmp/hello.ll examples/hello.sml
bash tests/llvm_ir_check.sh build/smlc "$(command -v llvm-as || true)" examples
```

Bibliographic entries are standard, widely available publications. No results
or citations are invented; where a technique is only *related* rather than
*used*, the table says so explicitly.
