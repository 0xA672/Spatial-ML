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
  timeout 20 "$SMLC" -O3 --keep-asm --asm "$asm" --runtime-dir "$RUNTIME_DIR" \
      -o "$TMP/${name}_spec.bin" "examples/${name}.sml" > /dev/null 2>&1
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
printf '\n======== %d passed, %d failed ========\n' "$PASS" "$FAIL"
if [ "$FAIL" -ne 0 ]; then
  printf 'failed cases:\n'
  for n in "${FAILED_NAMES[@]}"; do printf '  - %s\n' "$n"; done
  exit 1
fi
exit 0
