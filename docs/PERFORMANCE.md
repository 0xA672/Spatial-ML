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
| `-O0` | 79 | 334 | 4.00 | 3.99 | no |
| `-O1` | 79 | 334 | 4.98 | 3.98 | no |
| `-O2` | 79 | 368 | 5.01 | 4.92 | yes |
| `-O3` | 79 | 368 | 4.99 | 4.00 | yes |
| `-Os` | 79 | 334 | 4.00 | 3.97 | no |

`O0/O3 = 0.802x`, `O1/O2 = 0.994x` — i.e. **no speedup, and `-O2/-O3` are
not faster than `-O0`** on this workload. This is an honest negative result,
and it is worth explaining rather than hiding:

1. The 400 000-iteration arithmetic loop is dominated by a handful of machine
   instructions that are already cheap; there is little for LICM, GVN, or
   strength reduction to win once the loop-carried accumulator is pinned to a
   home slot by the conservative allocator.
2. `-O2/-O3` enable spatial specialization, which emits a Morton key table and
   a `sml_query_codes` call in place of `sml_query_range`. With only 200
   queries over 32 entities, the extra global-table path does not pay for
   itself.
3. The generated executables are ~30 KB and dominated by process startup,
   runtime initialization, and the C runtime linked from source. At ~4 ms,
   sub-millisecond code-quality differences are below the noise floor.

### 2.3 Query-dominant workload (`tools/bench_spatial.sml`)

| Level | IR-opt | asm lines | median (ms) | min (ms) | specialized |
| --- | --- | --- | --- | --- | --- |
| `-O0` | 76 | 321 | 26.96 | 24.99 | no |
| `-O1` | 76 | 321 | 25.98 | 24.96 | no |
| `-O2` | 76 | 333 | 21.00 | 20.99 | yes |
| `-O3` | 76 | 333 | 21.02 | 20.91 | yes |
| `-Os` | 76 | 321 | 25.00 | 24.00 | no |

`O0/O3 = 1.283x`, `O1/O2 = 1.237x`. Here the difference is consistent and
well above the noise floor: **~1.24x attributable to compile-time spatial
specialization**. `-O1` and `-O2` produce the same static IR size (76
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

- Constant-geometry spatial specialization produces a measurable ~1.24x gain
  when queries dominate the workload.
- All five optimization levels produce identical program output on all five
  golden examples (see `docs/TESTING.md`), so the gain is not bought by
  changing semantics.
- The specialization is real, not a reporting artifact: the emitted assembly
  contains `sml_qcodes_*` data symbols and a `call sml_query_codes`, asserted
  by `tests/run_tests.sh`.

**Not established / limitations:**

- No claim of general speedup. The arithmetic workload shows none, and the
  harness prints the unflattering ratios rather than selecting favorable data.
- No claim about scalability beyond the tested lattice sizes. The dense
  directory is `O(cells)` in memory; a `256x256x16` space is ~1 M cells.
  Larger or sparser domains need a sparse index (see
  `docs/ARCHITECTURE.md`).
- No auto-vectorization (scalar SSE2 only), no instruction scheduling, and a
  conservative spill-everywhere allocator. Absolute performance is therefore
  well below what a production backend would achieve; the study measures
  *relative* effects of this compiler's own passes.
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
