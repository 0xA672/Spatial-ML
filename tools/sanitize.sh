#!/usr/bin/env bash
# Reproducible hardened-build check.
#
#   bash tools/sanitize.sh [path-to-runtime-dir]
#
# Builds the compiler twice -- once with libstdc++ debug iterators
# (-D_GLIBCXX_DEBUG) and once with ASan+UBSan -- then compiles every example
# and reproduction through the full front end / optimiser / LLVM IR emitter.
# The LLVM-only mode is used because it exercises every compiler pass without
# invoking gcc/as/ld through popen (some container environments preload
# libraries in a way that confuses ASan in child processes).
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
RUNTIME="${1:-runtime}"
OUT="build/sanitize"
mkdir -p "$OUT"

SRCS="src/support.cpp src/front.cpp src/ir.cpp src/irgen.cpp src/opt.cpp
      src/back.cpp src/llvmir.cpp src/driver.cpp src/main.cpp"
CXXFLAGS="-std=c++17 -O1 -g -Wall -Wextra -Iinclude
          -DSML_RUNTIME_DIR=\"$ROOT/$RUNTIME\""

status=0
echo "=== 1/2 libstdc++ debug iterators ==="
g++ $CXXFLAGS -D_GLIBCXX_DEBUG $SRCS -o "$OUT/smlc_debug" || exit 1
for f in examples/*.sml tests/repro/*.sml; do
  timeout 40 "$OUT/smlc_debug" -O3 --emit-llvm --asm "$OUT/out.ll" "$f" \
      > "$OUT/debug.log" 2>&1
  rc=$?
  if [ "$rc" -ne 0 ] || grep -qi 'singular iterator\|debug assertion' \
      "$OUT/debug.log"; then
    echo "  FAIL $f (exit $rc)"; status=1
  else
    echo "  OK   $f"
  fi
done

echo "=== 2/2 ASan + UBSan ==="
g++ $CXXFLAGS -fsanitize=address,undefined -fno-omit-frame-pointer \
    $SRCS -o "$OUT/smlc_asan" || exit 1
export ASAN_OPTIONS=detect_leaks=0
export UBSAN_OPTIONS=print_stacktrace=1
# Some hosts need libasan first in the initial library list.
ASAN_LIB="$(g++ -print-file-name=libasan.so)"
[ -f "$ASAN_LIB" ] && export LD_PRELOAD="$ASAN_LIB${LD_PRELOAD:+:$LD_PRELOAD}"
for f in examples/*.sml tests/repro/*.sml; do
  timeout 40 "$OUT/smlc_asan" -O3 --emit-llvm --asm "$OUT/out.ll" "$f" \
      > "$OUT/asan.log" 2>&1
  rc=$?
  hits=$(grep -c 'runtime error\|ERROR: AddressSanitizer' "$OUT/asan.log")
  if [ "$rc" -ne 0 ] || [ "$hits" -ne 0 ]; then
    echo "  FAIL $f (exit $rc, sanitizer findings $hits)"; status=1
  else
    echo "  OK   $f"
  fi
done

if [ "$status" -eq 0 ]; then
  echo "=== hardened builds: clean ==="
else
  echo "=== hardened builds: FAILURES ==="
fi
exit "$status"
