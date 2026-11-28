#!/usr/bin/env bash
# Validate that every example compiles to *syntactically valid* LLVM IR.
# Usage: bash tests/llvm_ir_check.sh <smlc> <llvm-as> <examples-dir>
# Falls back to llvmlite (Python LLVM bindings) when llvm-as is unavailable,
# so the check still runs on machines with LLVM but without the CLI tools.
set -u

SMLC="${1:-build/smlc}"
LLVM_AS="${2:-}"
EXAMPLES="${3:-examples}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

status=0
for src in "$EXAMPLES"/*.sml; do
  name="$(basename "$src" .sml)"
  ll="$TMP/$name.ll"
  if ! "$SMLC" --emit-llvm -O2 --asm "$ll" "$src" > "$TMP/$name.log" 2>&1; then
    echo "FAIL $name: --emit-llvm failed"; status=1; continue
  fi
  if ! grep -q '^define ' "$ll"; then
    echo "FAIL $name: no define in IR"; status=1; continue
  fi

  if [ -n "$LLVM_AS" ] && command -v "$LLVM_AS" >/dev/null 2>&1; then
    if "$LLVM_AS" "$ll" -o "$TMP/$name.bc" >> "$TMP/$name.log" 2>&1; then
      echo "PASS $name (llvm-as)"; continue
    fi
    echo "FAIL $name: llvm-as rejected IR"; status=1; continue
  fi

  if python3 - "$ll" <<'PY' >> "$TMP/$name.log" 2>&1
import sys
try:
    import llvmlite.binding as llvm
except ImportError:
    sys.exit(3)  # no validator available; not a failure
m = llvm.parse_assembly(open(sys.argv[1]).read())
m.verify()
PY
  then
    echo "PASS $name (llvmlite)"
  else
    rc=$?
    if [ "$rc" -eq 3 ]; then
      echo "SKIP $name (no LLVM validator installed)"
    else
      echo "FAIL $name: LLVM verifier rejected IR"; status=1
    fi
  fi
done
exit "$status"
