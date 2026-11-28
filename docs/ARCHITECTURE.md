# Compiler Architecture

This document describes the internal design of `smlc`: the phase ordering, the
IR, the analyses, and the reasoning behind the main engineering decisions.
Source anchors refer to files under `include/smlc/` and `src/`.

---

## 1. Pipeline

```
                ┌──────────────────────────────────────────────────────┐
  SourceFile ──▶│ Lexer           src/front.cpp  :: lex                 │
                │ Parser          src/front.cpp  :: Parser::parse       │
                │ Sema            src/front.cpp  :: Sema::analyze       │
                │ IRGenerator     src/irgen.cpp  :: IRGenerator         │
                │ PassManager     src/opt.cpp    :: PassManager::run     │
                │ Verifier        src/ir.cpp     :: verifyModule         │
                │                  (once per pass, plus end of pipeline)│
                │ Emitter A       src/back.cpp   :: emitX86_64           │
                │ Emitter B       src/llvmir.cpp :: emitLLVMIR           │
                └───────────────────────────┬──────────────────────────┘
                       ┌─────────────────────┴────────────────────┐
                       │ GNU as syntax        │ LLVM IR text (.ll)  │
            gcc -no-pie┼──▶ native ELF        │ clang / LLVM ──▶ ELF│
                       │   + sml_region.c     │  + sml_region.c     │
                       └── + sml_space.c      └── + sml_space.c     ┘
```

`CompileReport` (`src/driver.cpp`) is the single machine-readable result object.
The driver never swallows a phase failure: lexing, parsing, semantic analysis,
IR generation, verification, and linking each have an explicit fail path with a
diagnostic message. `src/main.cpp` parses the CLI, maps `-O0..-O3/-Os` to an
`OptLevel`, and renders the report.

### Foundation (`include/smlc/support.hpp`, `src/support.cpp`)

- `SourceFile` keeps a line-start table so `DiagnosticEngine::print` renders a
  Clang-style caret at `file:line:column` in `O(log lines)`.
- `Region` is a bump allocator for all AST/IR/constant objects. Every object
  has compile-session lifetime; bulk reclamation removes per-object `delete`
  and keeps pointers stable across passes (the Hanson region pattern).
- `TypeContext` interns types by `(kind, extent, elem, name)`, so type equality
  is pointer equality in the common case and nominal names are stable.
- `CompileStats` / `ScopedTimer` feed `--stats` with per-pass counters and
  wall-clock timings.

---

## 2. Front end (`src/front.cpp`)

- **Lexer**: single pass, comments and string escapes handled inline, tokens
  carry `SourceLoc`. The token stream always ends in `Eof`.
- **Parser**: recursive descent for declarations and statements, Pratt parsing
  for expressions with the precedence table in the language spec. Parse errors
  recover at the next `;` or `}` inside blocks and at the next top-level
  declaration at module scope, so one bad statement does not hide the rest of
  the file.
- **Sema**: two passes. Pass 1 declares entities, spaces, and functions (so
  forward references work). Pass 2 type-checks bodies with a scope stack.
  `Sema` annotates every `Expr` with its `Type`, resolves builtins and callees,
  resolves entity field offsets, and enforces definite return, mutability, and
  loop constraints.
- **Aggregate literal inference**: an all-integer `[...]` is a `Coord<N>`; if
  any element is `f64` (or the declared type is `Tensor<f64,N>`) it is a
  `Tensor<f64,N>`. The declared type is written back onto the literal so IR
  generation emits f64 stores for every element. `Iter<E>` is accepted as a
  context-sensitive type constructor without removing `Iter` from the pool of
  legal identifiers.

### Error recovery contract

`Sema::analyze()` returns `false` on any error but continues checking to
collect as many diagnostics as possible. Poison (`TK::Error`) types prevent
cascades. The driver stops before IR generation when errors exist.

---

## 3. IR (`include/smlc/ir.hpp`, `src/ir.cpp`)

A typed three-address SSA IR with explicit basic blocks, arguments, globals,
and constants. Every `Inst` has: opcode, result type, operand vector, optional
phi predecessors, branch targets, callee symbol, and an immediate (slot size /
GEP scale / copy byte count).

### Instruction set

| Group | Opcodes |
| --- | --- |
| Memory | `Slot Load Store GEP Copy` |
| Integer | `Add Sub Mul Div Rem Neg Shl Shr And Or Xor Not` |
| Floating | `FAdd FSub FMul FDiv FNeg I2F F2I` |
| Compare | `ICmp{EQ,NE,LT,LE,GT,GE} FCmp{EQ,NE,LT,LE,GT,GE}` |
| SSA | `Phi Select` |
| Calls | `Call` |
| Control | `Br CondBr Ret` |

`Slot` yields the address of a frame slot; `Copy` is a fixed-size word-wise
memcpy used for aggregate assignment and `sret`. Aggregates are **never** SSA
values — their IR value is always a `ptr`. This mirrors the System V AMD64
classification of large aggregates and keeps register classes (GPR vs SSE)
unambiguous.

`Module` owns a uniqued constant pool (`intConsts`, `floatConsts` keyed by IEEE
bits, `strConsts` as private data symbols), the global list, and the function
linkage map. `Function::rebuildCFG`, `rebuildUses`, and `linearize` are called
after every mutating pass; use lists are rebuilt wholesale rather than patched
incrementally, which removes a large class of stale-use bugs.

### Verifier (`verifyModule`)

Checks: every block is non-empty and ends in exactly one terminator;
terminators are last; phis form a leading group (possibly several consecutive
phis) and their arity matches the CFG predecessor count; every operand is
non-null; definitions dominate uses (with the special phi rule that a phi
operand must dominate its corresponding predecessor); `CondBr` has two targets;
`Br` has one. Dominance queries are answered in O(1) by dominator-tree Euler
intervals.

---

## 4. Analyses

### Dominator tree — Lengauer & Tarjan (1979)

`src/ir.cpp :: DominatorTree`. All auxiliary arrays (`semi`, `parent`,
`ancestor`, `label`, `bucket`, `idom`, `tin`, `tout`, `children`) are indexed by
**DFS number**, never by block index — mixing the two is a classic source of
silently wrong dominator trees and was fixed during this project's regression
work. The implementation has the three standard phases: DFS numbering,
semidominator computation with `eval`/`compress` path compression, and
immediate-dominator derivation, followed by an Euler tour that gives O(1)
`dominates(a,b)` via `tin`/`tout` intervals.

### Dominance frontier — Cytron et al. (1991)

`DominanceFrontier` iterates each block with >= 2 predecessors up the idom
chain to its immediate dominator. Used by mem2reg and by natural-loop analysis.

### Natural loops — Allen & Cocke

`LoopInfo` (`src/opt.cpp`) finds back edges `b -> h` where `h dominates b`,
collects the loop body by reverse predecessor walk, and identifies a unique
preheader when one exists. Loops are sorted innermost-first for LICM.

---

## 5. SSA construction (`runMem2Reg`)

Cytron-style phi insertion followed by dominator-tree renaming:

1. Collect eligible 8-byte `Slot` instructions whose every use is a `Load` or
   `Store` and whose loaded type is a scalar. Aggregate slots stay in memory.
2. Compute iterated dominance frontiers of definition blocks; insert `phi`
   nodes with one operand per predecessor (initialized to `undef`).
3. Rename: walk the dominator tree, maintain one definition stack per promoted
   slot, replace loads with the reaching definition, push store values, and
   wire successor phi operands from the incoming-definition snapshot.
4. Eliminate trivial phis (all non-self operands identical) and erase dead
   loads, stores, and slots.

A phi is trivial only when **every** non-self operand denotes the same value;
constants are not privileged. A phi merging a constant with a loop-carried
definition must survive, otherwise the induction variable collapses and the
loop either becomes constant or never terminates. Phi results are pinned to
dedicated home slots by the register allocator, which makes the parallel copies
on CFG edges trivially safe.

---

## 6. Optimization pipeline (`src/opt.cpp`)

| Pass | Technique | Source anchor |
| --- | --- | --- |
| `mem2reg` | Cytron SSA construction | `runMem2Reg` |
| `sccp` | Sparse conditional constant propagation with a three-level lattice (Top / Constant / Bottom), executable-edge tracking, and optimistic phi evaluation | `SCCPEngine` |
| `instcombine` | Algebraic identities plus constant folding shared with SCCP (`foldLattice`) | `passInstCombine` |
| `licm` | Hoist loop-invariant **non-trapping** instructions to a single-successor preheader, with header-dominated body collection | `passLICM` |
| `strength-reduction` | `x * 2^k -> x << k`, exact-power-of-two `x / 2^k -> x * recip`, GEP folding | `passStrengthReduction` |
| `gvn` | Dominator-scoped value numbering with commutative-key normalization | `passGVN` |
| `inliner` | Cost-model gated inlining of straight-line leaf functions | `passInliner` |
| `spatial-specialization` | Profitability-gated, dominance-checked compile-time Morton decomposition | `passSpatialSpecialization` |
| `simplify-cfg` | Constant branch folding, trivial-phi removal, unreachable pruning, block merging | `passSimplifyCFG` |
| `dce` | Mark-sweep from side-effect roots | `passDCE` |

### Level schedules

| Level | Schedule |
| --- | --- |
| `-O0` | mem2reg (mandatory for the SSA backend), simplify-cfg, dce |
| `-O1` / `-Os` | sccp, instcombine, simplify-cfg, gvn, dce |
| `-O2` | 2 fixpoint rounds of sccp -> instcombine -> licm -> strength-reduction -> gvn -> inliner -> spatial-specialization -> simplify-cfg -> dce |
| `-O3` | 3 rounds, inline threshold 120 instead of 40 |

`normalize()` (CFG + use lists + linearization) runs after every pass inside
`PassManager::apply()`. That same wrapper calls `verifyModule` after each pass
when `--verify` is enabled and records the post-pass IR size in `PassResult`,
so a malformed IR is attributed to the pass that produced it rather than
discovered at the end. `normalizePhis()` re-derives phi predecessor lists from
the surviving CFG, preserving known incoming values — essential after any edge
rewrite. `OptimizationReport::summary()` emits the `--stats` instruction count,
per-pass change counters, per-pass IR sizes, and per-pass timings.

Passes that erase instructions collect the dead list first and erase after the
loop: `Function::eraseInst` mutates `bb->insts`, so in-loop erasure was
undefined behaviour (observable under `_GLIBCXX_DEBUG`). LICM additionally
restricts its loop body to header-dominated blocks and refuses to hoist
`Div`/`Rem`/`FDiv`/`I2F`/`F2I`, which can trap or change rounding on a
zero-trip loop. SCCP seeds every instruction's lattice cell with `Top` so a
loop-carried use is not pessimistically collapsed before its definition is
visited.

### Spatial specialization

For a `Call` to `sml_query_range` or `sml_query_radius` whose space descriptor,
coordinate slot(s), and radius are compile-time constants:

1. Recover constant coordinates by walking `Slot -> GEP(constant index) ->
   Store(constant)` chains, following `Copy` edges for let-bound aggregates.
   A slot with more than one `Copy`, or an element with multiple conflicting
   stores, is rejected; every recovered definition must dominate the query
   call. This prevents a `var` reassignment from baking a stale coordinate.
2. Clamp the query box to the space dimensions, compute the ball/box extent,
   and reject regions larger than 65 536 cells.
3. Reject coordinates that do not fit `floor(64/ndim)` Morton bits. Emitting a
   truncated key for a 4-D/8-D query would silently look up the wrong cell.
4. Apply a profitability gate: `estimateLoopTrips` recognises the canonical
   counted-loop shape and declines one-shot queries (threshold 1 024 dynamic
   queries). `--force-spatial-specialize` bypasses only this gate, which is how
   the regression suite keeps the fast path covered on small examples.
5. Derive the `sml_qcodes_N` id from the globals already in the module and
   clear the table before filling. `Module::global` returns the existing
   `Global*` for a duplicate symbol, and the pass runs 2–3 times per pipeline,
   so a counter that resets each round used to append a second table onto the
   first one.
6. Enumerate the region, filter points outside the ball, interleave bits into
   Morton keys, sort, deduplicate, emit a private global table, and rewrite the
   call in place to `sml_query_codes(desc, table, count)`. Rewriting in place
   preserves the SSA value identity and all uses.

The runtime then reads the dense directory directly with zero runtime geometry.
This is the concrete realization of "spatial queries as language primitives".

---

## 7. Back end (`src/back.cpp`)

See `docs/CODEGEN_AND_ABI.md` for the full register / frame / call contract. In
brief: `allocateRegisters` builds conservative live intervals, runs linear scan
independently for GPR and SSE pools, pins phi-related values to home slots, and
assigns frame offsets to every `Slot`. `emitX86_64` emits `.rodata` (FP
constants), `.data` (descriptors, strings, Morton tables), and `.text`, with a
per-function prologue/epilogue and parallel-copy emission on every edge. Call
arity and stack-argument counts are recomputed from the IR here, because the
inliner clones `Op::Call` without updating `Function::maxCallArgs`.

### 7.1 Optional LLVM IR emitter (`src/llvmir.cpp`)

`emitLLVMIR` consumes the same optimised `Module` and produces a textual `.ll`
translation unit. There is no SDK linkage: producing the text requires only a
C++17 compiler, while lowering it is delegated to an external tool. This was a
deliberate portability decision — the build environment may have no LLVM at
all, but a user's environment can still run `clang`/`llc`/`opt` on the output.

Key lowering decisions: opaque `ptr` by default (with `--llvm-typed-pointers`
for LLVM ≤ 14); all `Op::Slot` values hoisted to entry-block `alloca`s; `Copy`
expanded into word-wise load/store pairs rather than an `llvm.memcpy` intrinsic
whose mangling varies by LLVM version; external callees declared from their
first typed call site; `sret` returns copying through argument 0. See
`docs/CODEGEN_AND_ABI.md` §8.1 for flags and the documented `fptosi` semantic
difference.

---

## 8. Runtime (`runtime/`)

`sml_space.c` maintains three complementary structures:

1. **Dense directory** `coordinate -> handle`: computed row-major strides give
   O(1) point lookup. This is the "memory is a coordinate system" core.
2. **Morton-sorted entity order grouped into 8-entity MBR blocks**: range and
   radius queries prune whole blocks before touching entities. Rebuilt lazily
   on the first query after any allocation (`dirty` flag / bulk load). The kd
   tree owns a **separate** `kd_order` permutation: sorting `s->order` in place
   used to invalidate `blocks[].first/count` and their MBRs after any `knn`,
   producing false negatives in later range/radius queries.
3. **kd-tree over entity MBRs**: branch-and-bound kNN using `box_min_dist2` as
   the lower bound. The k-best set is a bounded max-heap of size
   `min(k, entity_count)` (`O(n log k)` instead of `O(n*k)`), `k` is clamped,
   and the pruning bound stays `INFINITY` until `k` candidates are found. The
   sort comparator is pure (axis baked into a `KDSortItem` key) so the build is
   re-entrant and uses no file-scope mutable state.

`resolve()` validates the dimension product, strides and every allocation
against overflow/`NULL` before touching the dense directory; a descriptor that
would exceed `2^24` cells is rejected rather than silently wrapping to an
out-of-bounds index. `tests/abi/spatial_oracle.c` cross-checks the composability
of these three structures.

Entity records live in a `SMLRegion` bump allocator. Handles are indices into a
global handle table; field access is `record + byte_offset`. Iterators are
either `IT_IDS` (eager snapshot of matched handles) or `IT_CODES` (lazy decode
of a compiler-emitted Morton table).

`sml_region.c` provides I/O, `sml_dist` / `sml_dot` / `sml_sum`, `rdtsc` via
`sml_cycle_count`, and the region allocator.

---

## 9. Key engineering decisions

- **SSA everywhere after IR generation.** Even `-O0` promotes scalars to SSA,
  because the register allocator and verifier assume SSA. This simplifies the
  backend at the cost of one analysis pass.
- **Wholesale use-def rebuild.** Passes mutate the IR freely; correctness comes
  from `rebuildUses()` rather than from error-prone incremental bookkeeping.
- **Verifier in the default pipeline, after every pass.** `--verify` is on by
  default and `PassManager::apply` calls `verifyModule` after each
  transformation. A broken pass fails loudly *and is named*, instead of
  producing a wrong executable or an end-of-pipeline mystery.
- **Memory-resident aggregates.** No SROA, no aggregate promotion. This is a
  deliberate simplification that keeps the register allocator's value classes
  simple and makes the ABI uniform.
- **Pinned phi homes instead of full coalescing.** Trading extra moves for a
  provably correct out-of-SSA translation. Phi copies are counted in `--stats`
  so the cost is visible.
- **Compiler-emitted GNU `as` text, not an object writer.** The toolchain's
  assembler and linker are reused; the compiler owns instruction selection,
  register allocation, and ABI lowering.
- **Semantic preservation enforced by golden tests at five optimization
  levels.** Every pass must produce identical program output.

### Scaling limits

The dense directory is `O(cells)` in memory and `O(1)` for point queries.
Spaces above roughly `2^24` cells per dimension are rejected by the front end.
For very large or very sparse domains, the correct next step is a sparse hash
index or an R-tree leaf layer (Guttman 1984) rather than a dense array; the MBR
block layer already provides the pruning machinery. A general polyhedral
scheduler (PLuTo / Feautrier) would replace the fixed pass schedule for loop
nests.
