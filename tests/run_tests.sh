#!/usr/bin/env bash
# Spatial-ML compiler regression suite.
# Usage: bash tests/run_tests.sh <path-to-smlc> <runtime-dir>
set -u

SMLC="${1:-build/smlc}"
RUNTIME_DIR="${2:-runtime}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Compile the C runtime once into object files and let the driver link those
# instead of recompiling two C translation units for every test case. The
# driver falls back to the .c sources automatically if this is unset.
gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -c \
    "$RUNTIME_DIR/sml_region.c" -o "$TMP/sml_region.o" 2>/dev/null
gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -c \
    "$RUNTIME_DIR/sml_space.c" -o "$TMP/sml_space.o" 2>/dev/null
if [ -f "$TMP/sml_region.o" ] && [ -f "$TMP/sml_space.o" ]; then
  export SML_RUNTIME_OBJS="$TMP/sml_region.o $TMP/sml_space.o"
fi

PASS=0
FAIL=0
FAILED_NAMES=()

report() {
  if [ "$1" -eq 0 ]; then
    printf '  [PASS] %s\n' "$2"
    PASS=$((PASS + 1))
  else
    printf '  [FAIL] %s\n' "$2"
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("$2")
  fi
}

section() { printf '\n=== %s ===\n' "$1"; }

# --------------------------------------------------------------------------
# 1. Golden output tests across every optimization level. This is the key
#    correctness property: optimization must never change program behaviour.
# --------------------------------------------------------------------------
section "golden programs (5 optimization levels)"
for src in examples/*.sml; do
  name="$(basename "$src" .sml)"
  expected="tests/golden/${name}.expected"
  [ -f "$expected" ] || { report 1 "$name: missing golden file"; continue; }
  for lvl in -O0 -O1 -O2 -O3 -Os; do
    out="$TMP/${name}_${lvl#-}.out"
    timeout 30 "$SMLC" "$lvl" --runtime-dir "$RUNTIME_DIR" --run \
        -o "$TMP/${name}_${lvl#-}.bin" "$src" > "$out" 2> "$TMP/err.txt"
    rc=$?
    if [ "$rc" -ne 0 ]; then
      report 1 "$name $lvl (exit $rc)"
      head -n 5 "$TMP/err.txt" | sed 's/^/         /'
    elif diff -u "$expected" "$out" > "$TMP/diff.txt"; then
      report 0 "$name $lvl"
    else
      report 1 "$name $lvl (output mismatch)"
      head -n 12 "$TMP/diff.txt" | sed 's/^/         /'
    fi
  done
done

# --------------------------------------------------------------------------
# 2. Diagnostics: malformed and ill-typed programs must be rejected with a
#    precise source location, never crash the compiler.
# --------------------------------------------------------------------------
section "diagnostics"
for src in tests/cases/*.sml; do
  name="$(basename "$src" .sml)"
  key="$(sed -n 's|^// EXPECT: ||p' "$src" | head -n 1)"
  timeout 20 "$SMLC" -O2 --runtime-dir "$RUNTIME_DIR" \
      -o "$TMP/diag.bin" "$src" > "$TMP/diag.out" 2> "$TMP/diag.err"
  rc=$?
  if [ "$rc" -eq 0 ]; then
    report 1 "$name: compiler accepted an invalid program"
  elif grep -q "$key" "$TMP/diag.out" || grep -q "$key" "$TMP/diag.err"; then
    report 0 "$name: rejected with '$key'"
  else
    report 1 "$name: expected diagnostic '$key'"
    head -n 6 "$TMP/diag.out" | sed 's/^/         /'
  fi
done

# --------------------------------------------------------------------------
# 3. IR verifier must accept the optimized IR of every example at -O3.
# --------------------------------------------------------------------------
section "SSA verification"
for src in examples/*.sml; do
  name="$(basename "$src" .sml)"
  timeout 20 "$SMLC" -O3 --verify --runtime-dir "$RUNTIME_DIR" \
      -o "$TMP/verify.bin" "$src" > "$TMP/verify.out" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ] && ! grep -qi 'verifier\|error:' "$TMP/verify.out"; then
    report 0 "$name: SSA form verified"
  else
    report 1 "$name: SSA verification failed"
    head -n 8 "$TMP/verify.out" | sed 's/^/         /'
  fi
done

# --------------------------------------------------------------------------
# 4. Compiler-emitted assembly inspection: -O2/-O3 must specialize constant
#    spatial queries into the Morton-key fast path.
# --------------------------------------------------------------------------
section "spatial specialization"
for pair in "attention:sml_query_codes" "range_query:sml_query_codes"; do
  name="${pair%%:*}"
  sym="${pair##*:}"
  asm="$TMP/${name}_spec.s"
  # The cost model only specializes HOT queries; force it here so the fast
  # path itself stays covered even for these one-shot example queries.
  timeout 20 "$SMLC" -O3 --force-spatial-specialize --keep-asm --asm "$asm" \
      --runtime-dir "$RUNTIME_DIR" -o "$TMP/${name}_spec.bin" \
      "examples/${name}.sml" > /dev/null 2>&1
  if [ -f "$asm" ] && grep -q "$sym" "$asm" && grep -q 'sml_qcodes_' "$asm"; then
    report 0 "$name: constant query lowered to $sym"
  else
    report 1 "$name: specialization did not fire"
  fi
done

# --------------------------------------------------------------------------
# 5. Optimization must strictly reduce IR size on the non-trivial programs.
# --------------------------------------------------------------------------
section "optimization effectiveness"
for name in attention optimize range_query control_flow; do
  line="$(timeout 20 "$SMLC" -O3 --stats --runtime-dir "$RUNTIME_DIR" \
      -o "$TMP/stats.bin" "examples/${name}.sml" 2>/dev/null | \
      grep '^optimization:' | head -n 1)"
  before="$(printf '%s' "$line" | sed -n 's/.*: \([0-9]*\) ->.*/\1/p')"
  after="$(printf '%s' "$line" | sed -n 's/.*-> \([0-9]*\) instructions.*/\1/p')"
  if [ -n "$before" ] && [ -n "$after" ] && [ "$after" -lt "$before" ]; then
    report 0 "$name: $before -> $after instructions"
  else
    report 1 "$name: no measurable reduction ($line)"
  fi
done

# --------------------------------------------------------------------------
# 6. Front-end / driver flags smoke test.
# --------------------------------------------------------------------------
section "driver flags"
for flag in --emit-tokens --emit-ast --emit-ir --emit-ir-opt --emit-asm --stats; do
  timeout 20 "$SMLC" -O2 "$flag" --runtime-dir "$RUNTIME_DIR" \
      -o "$TMP/flag.bin" examples/hello.sml > "$TMP/flag.out" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ] && [ -s "$TMP/flag.out" ]; then
    report 0 "$flag produced output"
  else
    report 1 "$flag failed (exit $rc)"
  fi
done
"$SMLC" --version > "$TMP/ver.out" 2>&1 && grep -q 'smlc' "$TMP/ver.out"
report $? "--version"
"$SMLC" --help > "$TMP/help.out" 2>&1 && grep -q 'Usage' "$TMP/help.out"
report $? "--help"

# --------------------------------------------------------------------------
# 7. Correctness reproductions (F1-F9, F17-F24, F26). These are the cases the
#    original 50-case suite did not cover: callee-saved preservation, >6 GPR /
#    >8 SSE arguments, aggregate promotion outside let declarations, query
#    composability, high-dimensional Morton budgets, and the CLI contract.
#    Each case must produce identical output at every optimization level --
#    -O3 inlining must not mask a backend bug.
# --------------------------------------------------------------------------
section "backend / runtime correctness reproductions"

expect_run() {
  local name="$1" expected="$2" src="$3"
  shift 3
  for lvl in -O0 -O1 -O2 -O3 -Os; do
    timeout 30 "$SMLC" "$lvl" "$@" --run \
        --runtime-dir "$RUNTIME_DIR" -o "$TMP/${name}_${lvl#-}.bin" \
        "tests/repro/${src}" > "$TMP/${name}.out" 2>&1
    local rc=$?
    local got
    got="$(tr '\n' '|' < "$TMP/${name}.out")"
    if [ "$rc" -eq 0 ] && [ "$got" = "$expected" ]; then
      report 0 "$name $lvl: $got"
    else
      report 1 "$name $lvl: expected '$expected', got '$got' (exit $rc)"
    fi
  done
}

expect_run "call12"      "78|"           "call12.sml"        # F2/F3: 12 GPR params
expect_run "fargs9"      "45|"           "fargs9.sml"        # F3: 9 SSE params
expect_run "agg_promote" "10|10|14|10|" "agg_promote.sml"   # F8/F9
expect_run "query_order" "3|16|"         "query_order.sml"   # F4: knn -> range
expect_run "ndim4"       "1|1|"          "ndim4.sml"         # F5/F24: 4-D
# Forcing specialization must NOT change any answer (F5/F6/F7 profitability
# and soundness gates must decline or emit an identical table).
expect_run "ndim4_force" "1|1|" "ndim4.sml" --force-spatial-specialize
expect_run "query_force" "3|16|" "query_order.sml" --force-spatial-specialize

# F17: `smlc --run` must propagate the compiled program's exit status.
timeout 30 "$SMLC" -O2 --run --runtime-dir "$RUNTIME_DIR" \
    -o "$TMP/exit7.bin" tests/repro/exit7.sml > "$TMP/exit7.out" 2>&1
rc=$?
[ "$rc" -eq 7 ] && [ ! -s "$TMP/exit7.out" ]
report $? "--run exit code is 7 (was silently 0)"

# F17: warnings must be printed, and -Werror must actually fail.
timeout 20 "$SMLC" --emit-llvm -o "$TMP/warn.ll" \
    tests/repro/warn_only.sml > "$TMP/warn.out" 2>&1
rc=$?
[ "$rc" -eq 0 ] && grep -qi 'warning' "$TMP/warn.out"
report $? "warning-only module prints its diagnostic"
timeout 20 "$SMLC" --emit-llvm -Werror -o "$TMP/werr.ll" \
    tests/repro/warn_only.sml > "$TMP/werr.out" 2>&1
rc=$?
[ "$rc" -ne 0 ] && grep -q 'warnings treated as errors' "$TMP/werr.out"
report $? "-Werror promotes warnings to a hard failure"

# F22: a dot in a DIRECTORY name must not be mistaken for a file extension.
mkdir -p "$TMP/dir.with.dot"
cp tests/repro/exit7.sml "$TMP/dir.with.dot/exit7.sml"
timeout 30 "$SMLC" -O2 --runtime-dir "$RUNTIME_DIR" \
    "$TMP/dir.with.dot/exit7.sml" > /dev/null 2>&1
[ -f "$TMP/dir.with.dot/exit7.out" ]
report $? "default ELF path respects dotted directory names"

# F1: a generated callee must preserve every callee-saved GPR. This is an
# assembly-level ABI probe from C, not a stdout-only comparison.
"$SMLC" -O0 --keep-asm --asm "$TMP/probe.s" \
    -o "$TMP/probe.bin" tests/abi/probe.sml > /dev/null 2>&1
gcc -no-pie -O1 -o "$TMP/abi_harness" tests/abi/callee_saved.S \
    "$TMP/probe.s" "$TMP/sml_region.o" "$TMP/sml_space.o" -lm \
    > "$TMP/abi_build.log" 2>&1
if [ -x "$TMP/abi_harness" ]; then
  timeout 10 "$TMP/abi_harness" > "$TMP/abi.out" 2>&1
  rc=$?
  [ "$rc" -eq 0 ] && grep -q '^OK$' "$TMP/abi.out"
  report $? "callee-saved rbx/r12-r15 preserved across generated call"
else
  report 1 "callee-saved ABI harness failed to build"
fi

# F4/F26: spatial oracle cross-checks range/radius against the dense
# directory before AND after a knn query, plus k clamping (F19/F20).
gcc -no-pie -O1 -std=c11 -Wall -Wextra -o "$TMP/spatial_oracle" \
    tests/abi/spatial_oracle.c "$TMP/sml_region.o" "$TMP/sml_space.o" \
    "-I$RUNTIME_DIR" -lm > "$TMP/oracle_build.log" 2>&1
if [ -x "$TMP/spatial_oracle" ]; then
  timeout 20 "$TMP/spatial_oracle" > "$TMP/oracle.out" 2>&1
  rc=$?
  [ "$rc" -eq 0 ] && grep -q '^OK$' "$TMP/oracle.out"
  report $? "spatial oracle: query composability + knn heap + k clamp"
else
  report 1 "spatial oracle failed to build"
fi

# --------------------------------------------------------------------------
# 8. Optional LLVM backend. `--emit-llvm` needs NO LLVM installation, so it is
#    always checked. When an LLVM verifier / toolchain is present we also
#    validate the IR and round-trip a program through LLVM's own codegen.
# --------------------------------------------------------------------------
section "LLVM IR backend"
timeout 20 "$SMLC" --emit-llvm -O2 --asm "$TMP/hello.ll" \
    examples/hello.sml > "$TMP/llvm_emit.out" 2>&1
rc=$?
[ "$rc" -eq 0 ] && [ -s "$TMP/hello.ll" ] && grep -q '^define ' "$TMP/hello.ll"
report $? "--emit-llvm produces a complete translation unit"

"$SMLC" --help > "$TMP/help2.out" 2>&1
grep -q -- '--llvm' "$TMP/help2.out" && grep -q -- '--emit-llvm' "$TMP/help2.out"
report $? "--help documents the LLVM backend"

if command -v llvm-as >/dev/null 2>&1 || \
   python3 -c 'import llvmlite.binding' >/dev/null 2>&1; then
  bash tests/llvm_ir_check.sh "$SMLC" "$(command -v llvm-as || true)" \
      examples > "$TMP/llvm_check.log" 2>&1
  rc=$?
  [ "$rc" -eq 0 ] && ! grep -q '^FAIL' "$TMP/llvm_check.log"
  report $? "LLVM verifier accepts the IR of every example"
else
  report 0 "LLVM verifier not installed (syntax check deferred to target machine)"
fi

if python3 -c 'import llvmlite.binding' >/dev/null 2>&1; then
  python3 tools/llvm_cc.py -O2 -no-pie -Wno-override-module \
      -o "$TMP/hello_llvm.bin" "$TMP/hello.ll" \
      "$RUNTIME_DIR/sml_region.c" "$RUNTIME_DIR/sml_space.c" \
      "-I$RUNTIME_DIR" -lm > "$TMP/llvm_link.log" 2>&1
  if [ -x "$TMP/hello_llvm.bin" ]; then
    timeout 10 "$TMP/hello_llvm.bin" > "$TMP/hello_llvm.out" 2>&1
    diff -u tests/golden/hello.expected "$TMP/hello_llvm.out" \
        > "$TMP/llvm_diff.out" 2>&1
    report $? "LLVM codegen round-trip matches the native golden output"
  else
    report 1 "LLVM codegen round-trip failed to link"
  fi
else
  report 0 "llvmlite absent (LLVM codegen smoke deferred to target machine)"
fi

# --------------------------------------------------------------------------
printf '\n======== %d passed, %d failed ========\n' "$PASS" "$FAIL"
if [ "$FAIL" -ne 0 ]; then
  printf 'failed cases:\n'
  for n in "${FAILED_NAMES[@]}"; do printf '  - %s\n' "$n"; done
  exit 1
fi
exit 0
