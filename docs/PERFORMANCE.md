# Performance Evaluation

All numbers in this document were produced by the repository's own harness on
this machine (x86-64 Linux, g++ 11.4.0, gcc 11.4.0). Reproduce with:

```bash
make
bash tools/bench.sh build/smlc runtime 9
```

The raw log from the run used below is preserved in `tools/BENCH_RESULTS.txt`.

---

## 1. Methodology

- **Workloads.** Two deterministic Spatial-ML programs in `tools/`:
  - `bench.sml` — arithmetic-dominant: 400 000 iterations of `acc += i*8`,
    plus 200 spatial range queries over 32 entities.
  - `bench_spatial.sml` — query-dominant: 2 048 allocated entities in a
    `256x256x16` lattice, followed by **20 000** constant-box range queries.
- **Compilation.** Each level (`-O0 -O1 -O2 -O3 -Os`) is compiled once with
  `--stats --keep-asm`. The same source is used for all levels.
- **Timing.** Nine runs per level; `subprocess` wall-clock around the whole
  executable, median and minimum reported in milliseconds. Output is captured
  and compared for determinism (all runs of all levels must agree).
- **Not measured.** Compile time is reported per pass by `--stats` but is not
  part of the benchmark; this is an execution-time study. There is no warm-up
  phase beyond the first discarded timing sample being included in the median
  of nine.

**Environment caveat.** These are short, single-process, single-threaded runs
on a shared machine. Median-to-minimum gaps of 1–3 ms are scheduling noise,
not real effects. Conclusions below are limited to differences that are
consistent across repetitions and larger than that noise floor.

---

## 2. Measured results

### 2.1 IR size (`--stats`, `-O3`)

| Program | IR before | IR after | Reduction |
| --- | --- | --- | --- |
| `optimize.sml` | 63 | 27 | 57.1% |
| `attention.sml` | 207 | 173 | 16.4% |
| `control_flow.sml` | 95 | 57 | 40.0% |
| `range_query.sml` | 89 | 67 | 24.7% |
| `bench.sml` | 110 | 79 | 28.2% |
| `bench_spatial.sml` | 106 | 76 | 28.3% |

The instruction count is a *static IR* metric, not an executed-instruction
count. It confirms the passes are doing work; it does not by itself predict
runtime.

### 2.2 Arithmetic-dominant workload (`tools/bench.sml`)

| Level | IR-opt | asm lines | median (ms) | min (ms) | specialized |
| --- | --- | --- | --- | --- | --- |
| `-O0` | 79 | 334 | 4.99 | 4.06 | no |
| `-O1` | 79 | 334 | 4.99 | 3.99 | no |
| `-O2` | 79 | 335 | 5.06 | 3.97 | no |
| `-O3` | 79 | 335 | 5.90 | 4.91 | no |
| `-Os` | 79 | 334 | 4.98 | 3.97 | no |

Harness ratios: `O0/O3 = 0.844x`, `O1/O2 = 0.986x`. **There is still no
measurable speedup on this workload**, and the ratios should not be read as a
regression either: four of the five minima lie between 3.97 and 4.06 ms, so the
`-O3` median of 5.90 ms is shared-machine scheduling noise, not code quality.
This remains an honest negative result:

1. The 400 000-iteration arithmetic loop is dominated by a handful of machine
   instructions that are already cheap; there is little for LICM, GVN, or
   strength reduction to win once the loop-carried accumulator is pinned to a
   home slot by the conservative allocator. Fixing that ceiling requires live
   range splitting and coalescing (see §5), not another peephole.
2. **The specialisation regression is gone.** Previously `-O2/-O3` specialised
   all 200 cold queries into a Morton key table (asm 368 lines) and lost time.
   The profitability model now estimates the loop trip count and declines
   specialisation below 1 024 dynamic queries: the `specialized` column is
   `no` at every level and the asm count is back to 334–335. This removes the
   optimisation-induced slowdown without touching semantics.
3. The generated executables are ~30 KB and dominated by process startup,
   runtime initialization, and the C runtime linked from source. At ~4 ms,
   sub-millisecond code-quality differences are below the noise floor.

### 2.3 Query-dominant workload (`tools/bench_spatial.sml`)

| Level | IR-opt | asm lines | median (ms) | min (ms) | specialized |
| --- | --- | --- | --- | --- | --- |
| `-O0` | 76 | 321 | 60.95 | 25.97 | no |
| `-O1` | 76 | 321 | 37.00 | 23.94 | no |
| `-O2` | 76 | 333 | 21.99 | 17.95 | yes |
| `-O3` | 76 | 333 | 20.01 | 17.01 | yes |
| `-Os` | 76 | 321 | 58.93 | 24.94 | no |

Harness ratios: `O0/O3 = 3.045x` (median), `O1/O2 = 1.683x`. The median spread
here is large and plainly noisy on a shared machine, so the defensible signal
is the **minimum**: 23.94–25.97 ms on the generic path versus 17.01–17.95 ms
on the specialised path, about **1.4x**. That difference is consistent across
repetitions and far above the 1–3 ms noise floor. Earlier measurements
reported ~1.24x; the runtime fix that gave the kd-tree its own permutation
(and a bounded max-heap) also removed stale-MBR work from mixed query
workloads, but this benchmark is pure `range` so the main effect remains
specialisation. `-O1` and `-O2` produce the same static IR size (76
instructions), so the extra passes at `-O2` do not further shrink this
program; the observable difference in generated code is that `-O2` runs
`spatial-specialization` and emits `sml_query_codes` with a private
`sml_qcodes_*` table, while `-O1` and `-Os` emit `sml_query_range`. (The two
levels also differ in pass rounds, LICM, strength reduction and inlining; the
assembly inspection confirms specialization is the change on this hot path.)

The mechanism: `sml_query_range` must clamp the box, enumerate cells, compute
Morton keys at runtime, and snapshot matched handles into an `IT_IDS`
iterator — on every one of the 20 000 queries. `sml_query_codes` receives a
compiler-emitted sorted key table and reads the dense directory lazily during
iteration, skipping all runtime geometry.

`-Os` deliberately excludes specialization (size-oriented schedule), so it
matches `-O0/-O1` here. That is a configuration choice, not a missed
optimization.

---

## 3. What the numbers do and do not establish

**Established:**

- Constant-geometry spatial specialization produces a defensible ~1.4x gain
  (min-of-9 basis) when queries dominate the workload; the median-based ratio
  is larger but noise-inflated.
- The profitability gate removes the optimisation-induced slowdown on cold
  queries without losing that gain: 20 000-query loops still specialise, the
  200-query benchmark no longer does.
- All five optimization levels produce identical program output on all five
  golden examples plus the seven reproduction programs (see
  `docs/TESTING.md`), so the gain is not bought by changing semantics.
- The specialization is real, not a reporting artifact: the emitted assembly
  contains `sml_qcodes_*` data symbols and a `call sml_query_codes`, asserted
  by `tests/run_tests.sh` with `--force-spatial-specialize`.

**Not established / limitations:**

- No claim of general speedup. The arithmetic workload shows none, and the
  harness prints the unflattering ratios rather than selecting favorable data.
- No claim about scalability beyond the tested lattice sizes. The dense
  directory is `O(cells)` in memory; a `256x256x16` space is ~1 M cells.
  Larger or sparser domains need a sparse index (see
  `docs/ARCHITECTURE.md`).
- No auto-vectorization (scalar SSE2 only), no instruction scheduling, and a
  conservative linear-scan allocator that pins every phi to memory (homes are
  written only for spilled values — the older "spill everywhere" description
  was inaccurate). Absolute performance is therefore well below what a
  production backend would achieve; the study measures *relative* effects of
  this compiler's own passes.
- The optional LLVM IR path has not been benchmarked here. It reuses the same
  optimised SSA module, so it is a portability/codegen-quality experiment,
  not a claim about additional speed.
- Timing is end-to-end wall clock including process startup. A future study
  should use `sml_cycle_count()` (already exported by the runtime) around the
  hot region for a cleaner signal, and pin the process to one core.

---

## 4. Reproduction and extension

```bash
# Full harness, 9 repetitions
bash tools/bench.sh build/smlc runtime 9

# Single level with compiler-side statistics
./build/smlc -O3 --stats --keep-asm --asm build/a.s tools/bench_spatial.sml

# Confirm the fast path is present
grep -n 'sml_query_codes\|sml_qcodes_' build/a.s

# Confirm semantic equivalence of the two paths
./build/smlc -O1 --run tools/bench_spatial.sml
./build/smlc -O2 --run tools/bench_spatial.sml
```

To add a workload: drop a `.sml` file in `tools/`, add its `(name, path)` to
the `workloads` list in `tools/bench.sh`, and ensure it `print`s a single
deterministic value — the harness asserts that all repetitions and all levels
agree on stdout.

To compare machine-code generators on the same optimised IR:

```bash
./build/smlc -O2 --emit-llvm -o build/bench_spatial.ll tools/bench_spatial.sml
./build/smlc -O2 --llvm -o build/bench_spatial_llvm tools/bench_spatial.sml
bash tools/bench.sh build/smlc runtime 9   # native path, for comparison
```

---

## 5. Headroom and roadmap

The audit that produced the correctness fixes also identified where the
remaining performance ceiling comes from. Ordered by payoff/effort:

1. **Register allocation (highest payoff).** Replace pin-all-phis and
   conservative single intervals with live-range splitting, parallel-copy
   out-of-SSA with coalescing, rematerialisation, and greedy/coloring-based
   eviction. This is the direct cause of the missing speedup in §2.2.
2. **Z-order interval decomposition.** Replace per-cell enumeration (65 536
   key cap) with BIGMIN/LITMAX intervals, which also removes the fixed 64-bit
   Morton budget for high-dimensional boxes.
3. **SROA + MemorySSA.** Aggregates currently always live in memory; scalarising
   small `Coord`/`Tensor` values unlocks uniform constant propagation and makes
   aggregate promotion an IR-level property rather than a Sema annotation.
4. **SIMD / vector IR.** Lower elementwise `Tensor` operations to vector
   opcodes and add AVX2/FMA runtime kernels with target-feature dispatch.
5. **Sparse spatial directory** to remove the `O(cells)` memory wall, and a
   bulk-loaded cache-oblivious kd-tree with longest-spread axis selection.

Already delivered from that list: sound SCCP optimism, type-safe constant
folding, non-trapping LICM, safe strength reduction, a bounded `O(n log k)`
kNN heap, idempotent and profitability-gated specialisation, per-pass
verification/statistics, and the optional LLVM IR backend. The remaining items
are deliberately *after* correctness in the work order: a faster allocator that
reintroduces out-of-SSA cycles would be a net loss.
