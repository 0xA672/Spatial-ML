# Testing and Verification

`make test` runs `tests/run_tests.sh`, which currently reports **50 passed,
0 failed**. This document explains what is checked, why each category exists,
and how to extend the suite.

```bash
make test
# or directly, with an explicit compiler and runtime path
bash tests/run_tests.sh build/smlc runtime
```

The script is POSIX-bash, takes `<smlc> <runtime-dir>`, uses a `mktemp` work
directory with an `EXIT` trap, and exits non-zero if any check fails. CMake
registers the same command through `enable_testing()` / `add_test`.

---

## 1. Test matrix

| Category | Count | What it asserts |
| --- | --- | --- |
| Golden output, 5 programs x 5 levels | 25 | Optimizations preserve semantics |
| Negative compile tests | 6 | Invalid programs are rejected with a precise diagnostic |
| SSA verification at `-O3` | 5 | The optimized IR passes `verifyModule` |
| Spatial specialization | 2 | Constant queries really lower to `sml_query_codes` |
| Optimization effectiveness | 4 | `-O3` measurably shrinks IR |
| Driver flag smoke tests | 8 | Every dump flag and `--version` / `--help` works |
| **Total** | **50** | |

All compilation steps use `timeout` (20–30 s) so a regression that hangs the
compiler or produces a non-terminating executable fails the suite instead of
blocking CI. The script precompiles `sml_region.c` / `sml_space.c` once into
its temp directory and exports `SML_RUNTIME_OBJS`, so the driver links the two
object files rather than recompiling them for each of the ~50 invocations;
without this the suite spends most of its time in `cc1`. The driver ignores the
variable if the objects are missing and falls back to the C sources, so the
optimization is transparent to normal CLI use.

---

## 2. Golden output tests

Five `.sml` programs in `examples/`, each with a matching
`tests/golden/<name>.expected`:

| Program | Coverage |
| --- | --- |
| `hello.sml` | entity/space declaration, `alloc`, `at`, `dot`, minimal straight-line pipeline |
| `attention.sml` | allocation, `radius` iterator, `for ... in`, `while` with loop-carried phis, user functions, `knn`, `dist`, `sum`, aggregate returns |
| `control_flow.sml` | `if/else`, nested `if`, `break`/`continue`, short-circuit `&&`/`\|\|`, recursion (`fib`), `str` printing, `i64 -> f64` promotion |
| `optimize.sml` | SCCP, LICM, strength reduction, GVN, constant folding, `min/max/pow/floor/fabs/sqrt` |
| `range_query.sml` | `range` query, allocation loop, compile-time Morton decomposition |

Each program is compiled and executed at `-O0 -O1 -O2 -O3 -Os`; stdout must
match the golden file byte-for-byte. This is the single most valuable property
in the suite: **optimization levels must never change program behaviour**.

Expected values are derivable by hand — e.g. `optimize.sml` prints
`720 + 10*(40*8+3) = 3950`, `attention.sml` prints the sum of biases
`0.25+0.50+0.75 = 1.5` and `fib(10) = 89` — so the golden files are not
copies of whatever the compiler happened to emit.

---

## 3. Negative compile tests

Each file in `tests/cases/` starts with a machine-readable expectation:

```sml
// EXPECT: use of undeclared identifier
fn @main() -> i64 {
  print(missing);
  return 0;
}
```

The harness asserts two things: the compiler exits non-zero **and** the
expected substring appears in stdout/stderr. Checking the message (not just
the exit code) catches regressions where a different, less useful error
silently replaces the intended one.

| Case | Expected diagnostic |
| --- | --- |
| `type_mismatch.sml` | `expected i64, got Coord<3>` |
| `undeclared_var.sml` | `use of undeclared identifier` |
| `immutable_assign.sml` | `assignment to immutable binding` |
| `bad_coord_extent.sml` | `Coord extent must not exceed 8` |
| `no_return.sml` | `may fall off the end without a return` |
| `duplicate_fn.sml` | `duplicate function` |

---

## 4. SSA verification

For every example, `-O3 --verify` must succeed with no `verifier` /
`error:` text in the output. `verifyModule` checks terminator placement,
leading phi groups, phi arity vs. CFG predecessors, non-null operands, and
dominance of definitions over uses. Because verification is on by default in
the driver, this category also guards against someone disabling it.

The verifier uses O(1) dominator-tree Euler-interval queries, so it is cheap
enough to keep in the default pipeline.

---

## 5. Spatial specialization and IR reduction

- For `attention.sml` and `range_query.sml`, `-O3 --keep-asm` output must
  contain both `sml_qcodes_*` (the emitted Morton key table) and
  `call sml_query_codes`. This checks the pass end-to-end through the backend,
  not just that a stats counter incremented.
- For four programs, `--stats` must report a strict decrease in IR instruction
  count. Current values: `attention 207 -> 173`, `optimize 63 -> 27`,
  `range_query 89 -> 67`, `control_flow 95 -> 57`.

---

## 6. Driver flags

`--emit-tokens`, `--emit-ast`, `--emit-ir`, `--emit-ir-opt`, `--emit-asm`,
`--stats` must each exit 0 and produce non-empty output on `hello.sml`;
`--version` and `--help` must print the expected header text.

---

## 7. Defects caught during development

Differential testing across optimization levels and the verifier caught three
real bugs. They are recorded here because they justify the suite's structure.

### 7.1 Trivial-phi elimination collapsed induction variables

`isTrivialPhi` originally skipped non-constant operands when looking for a
replacement, treating a phi with one constant operand as foldable. In a loop
header `%i = phi 0, %next`, that removed the loop-carried definition, folded
the condition to a constant, and produced a non-terminating executable
(`while` test hung under `timeout`). Fix: a phi is trivial only when **every**
non-self operand denotes the same value; constants are not privileged.

### 7.2 Dominator tree mixed DFS numbers with block indices

Auxiliary arrays in the Lengauer–Tarjan implementation were indexed partly by
DFS number and partly by `fn.blocks` index, so the resulting tree was wrong for
CFGs where the two orders differ. Symptom: `mem2reg` visited only 8 of 18
blocks in `control_flow.sml`, left loads un-renamed, and the verifier reported
`operand has no parent`. Fix: all arrays are indexed by DFS number; an Euler
tour supplies O(1) dominance queries.

### 7.3 Missing `i64 -> f64` promotion

`let z: f64 = 2;` stored the raw integer bit pattern into an f64 slot, so
`print(z)` emitted `4.587334925e+199` instead of `2`. The same issue existed
for all-integer aggregate literals initializing `Tensor<f64,N>`, call
arguments, assignments, and returns. Fix: `lowerCoerced()` inserts `I2F`
whenever the declared/expected type is `f64` and the expression type is `i64`;
`Sema` writes the declared aggregate type back onto the literal so IR
generation selects f64 element stores.

Each bug would have been invisible in a single-level "-O3 only" test. The
five-level golden matrix, the verifier, and the negative tests together make
them fail loudly.

---

## 8. Adding a test

**New example / golden:**

```bash
# write examples/myprog.sml with deterministic print output
./build/smlc -O0 --run examples/myprog.sml > tests/golden/myprog.expected
# verify by hand, then run the suite; the harness auto-discovers examples/*.sml
make test
```

**New negative test:**

```bash
cat > tests/cases/my_error.sml <<'EOF'
// EXPECT: exact diagnostic substring here
fn @main() -> i64 { ...invalid... }
EOF
make test
```

The harness auto-discovers `tests/cases/*.sml` and `examples/*.sml`; no test
registry needs editing. If the new program needs a longer runtime, raise the
`timeout 30` in the golden loop.

---

## 9. Known gaps in the suite

Honest accounting of what is **not** covered:

- No fuzzing / random program generation; all inputs are hand-written.
- No runtime sanitizer build (ASan/UBSan) of the generated executables or the
  C runtime in CI, though both compile clean with `-Wall -Wextra -Wpedantic`.
- No differential testing against an interpreter or a reference implementation
  of Spatial-ML. Golden values are derived by hand, which is stronger than
  self-comparison but still finite.
- No cross-platform coverage: the backend emits x86-64 GNU `as` syntax and the
  suite assumes an x86-64 Linux host with `gcc`, `as`, and `ld`.
- No test that asserts exact register allocation or frame sizes, because those
  are implementation details; `--stats` exposes them for manual inspection.
- The suite checks outputs, not compile-time memory use or compile time.

These are documented as limitations in `README.md` as well. The suite's purpose
is to make every correctness claim in the documentation checkable with one
command, not to claim exhaustive verification.
