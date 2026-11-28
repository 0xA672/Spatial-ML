#!/usr/bin/env bash
# Reproducible benchmark harness.
# Usage: bash tools/bench.sh [path-to-smlc] [runtime-dir] [repetitions]
set -u

SMLC="${1:-build/smlc}"
RUNTIME="${2:-runtime}"
REPS="${3:-7}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

command -v python3 >/dev/null 2>&1 || { echo "python3 required"; exit 1; }
mkdir -p build/bench

SMLC="$SMLC" RUNTIME="$RUNTIME" REPS="$REPS" python3 - <<'PY'
import os, re, statistics, subprocess, time

smlc = os.environ["SMLC"]
runtime = os.environ["RUNTIME"]
reps = int(os.environ["REPS"])

workloads = [
    ("arithmetic", "tools/bench.sml"),
    ("query-dense", "tools/bench_spatial.sml"),
]

for name, src in workloads:
    print(f"\n### {name}  ({src})")
    print(f"{'level':6} {'IR':>6} {'IR-opt':>7} {'asm':>6} {'median(ms)':>11} {'min(ms)':>9} {'specialized':>12}")
    results = {}
    for lvl in ["-O0", "-O1", "-O2", "-O3", "-Os"]:
        tag = lvl[1:]
        exe = f"build/bench/{name}_{tag}.bin"
        asm = f"build/bench/{name}_{tag}.s"
        cp = subprocess.run(
            [smlc, lvl, "--stats", "--keep-asm", "--asm", asm,
             "--runtime-dir", runtime, "-o", exe, src],
            capture_output=True, text=True, timeout=120)
        if cp.returncode != 0:
            print(lvl, "compile failed", cp.stdout[-200:], cp.stderr[-200:])
            continue
        m = re.search(r"optimization: (\d+) -> (\d+) instructions", cp.stdout)
        before, after = (int(m.group(1)), int(m.group(2))) if m else (0, 0)
        asm_lines = sum(1 for _ in open(asm)) if os.path.exists(asm) else 0
        spec = "yes" if os.path.exists(asm) and "sml_query_codes" in open(asm).read() else "no"
        times = []
        outputs = set()
        for _ in range(reps):
            t = time.perf_counter()
            run = subprocess.run([exe], capture_output=True, timeout=120)
            times.append((time.perf_counter() - t) * 1000)
            outputs.add(run.stdout.decode().strip())
        med = statistics.median(times)
        results[lvl] = med
        print(f"{lvl:6} {before:6d} {after:7d} {asm_lines:6d} {med:11.2f} {min(times):9.2f} {spec:>12}")
        if len(outputs) != 1:
            print(f"  !! non-deterministic output across levels: {outputs}")
    if "-O0" in results and "-O3" in results and results["-O3"] > 0:
        print(f"  speedup O0/O3: {results['-O0'] / results['-O3']:.3f}x")
    if "-O1" in results and "-O2" in results and results["-O2"] > 0:
        print(f"  speedup O1/O2 (specialization): {results['-O1'] / results['-O2']:.3f}x")
PY
