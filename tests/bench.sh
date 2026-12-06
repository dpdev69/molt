#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MO="${1:-${SCRIPT_DIR}/../build/mo}"
BENCH_DIR="/tmp/mole-bench-$$"
NUM_DIRS=200
FILES_PER_DIR=100
TOTAL_FILES=$((NUM_DIRS * FILES_PER_DIR))
RUNS=3

if [[ ! -x "$MO" ]]; then
  echo "ERROR: binary not found or not executable: $MO" >&2
  exit 1
fi

for dep in python3 jq du; do
  if ! command -v "$dep" >/dev/null 2>&1; then
    echo "ERROR: required benchmark dependency missing: $dep" >&2
    exit 1
  fi
done

cleanup() {
  if [[ -n "$BENCH_DIR" && "$BENCH_DIR" == /tmp/mole-bench-* ]]; then
    rm -rf "$BENCH_DIR"
  fi
}
trap cleanup EXIT

echo "Preparing synthetic dataset: ${TOTAL_FILES} files across ${NUM_DIRS} directories in ${BENCH_DIR}..."
python3 - "$BENCH_DIR" "$NUM_DIRS" "$FILES_PER_DIR" <<'PYEOF'
import os
import sys

root = sys.argv[1]
num_dirs = int(sys.argv[2])
files_per_dir = int(sys.argv[3])
payload = b"mole-benchmark-payload-" * 4  # 92 bytes

os.makedirs(root, exist_ok=True)
for d in range(num_dirs):
    dpath = os.path.join(root, f"dir_{d:03d}")
    os.mkdir(dpath)
    for f in range(files_per_dir):
        fpath = os.path.join(dpath, f"file_{f:03d}.dat")
        with open(fpath, "wb") as fh:
            fh.write(payload)
PYEOF

echo "Benchmarking: ${MO} analyze ${BENCH_DIR} --no-tui --json (${RUNS} runs) vs du -sb..."
python3 - "$MO" "$BENCH_DIR" "$RUNS" "$TOTAL_FILES" <<'PYEOF'
import json
import statistics
import subprocess
import sys
import time

mo_bin = sys.argv[1]
bench_dir = sys.argv[2]
runs = int(sys.argv[3])
expected_files = int(sys.argv[4])

mo_wall_ms = []
mo_internal_ms = []
mo_files = 0
mo_bytes = 0

for i in range(1, runs + 1):
    t0 = time.perf_counter()
    proc = subprocess.run(
        [mo_bin, "analyze", bench_dir, "--no-tui", "--json"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        check=True,
    )
    wall = (time.perf_counter() - t0) * 1000.0
    data = json.loads(proc.stdout)
    internal = float(data.get("elapsed_ms", 0.0))
    mo_files = int(data.get("total_files", expected_files))
    mo_bytes = int(data.get("total_bytes", 0))
    mo_wall_ms.append(wall)
    mo_internal_ms.append(internal)
    print(f"  mo run {i}: wall={wall:.2f} ms, internal={internal:.2f} ms, files={mo_files}, bytes={mo_bytes}")

du_wall_ms = []
du_bytes = 0
for i in range(1, runs + 1):
    t0 = time.perf_counter()
    proc = subprocess.run(
        ["du", "-sb", bench_dir],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        check=True,
    )
    wall = (time.perf_counter() - t0) * 1000.0
    du_bytes = int(proc.stdout.strip().split()[0])
    du_wall_ms.append(wall)
    print(f"  du run {i}: wall={wall:.2f} ms, bytes={du_bytes}")

med_mo_wall = statistics.median(mo_wall_ms)
med_mo_internal = statistics.median(mo_internal_ms)
med_du_wall = statistics.median(du_wall_ms)

files_sec_wall = (mo_files / (med_mo_wall / 1000.0)) if med_mo_wall > 0 else 0.0
files_sec_internal = (mo_files / (med_mo_internal / 1000.0)) if med_mo_internal > 0 else 0.0
speedup = (med_du_wall / med_mo_wall) if med_mo_wall > 0 else 0.0

print("")
print("=== Molt Analyze Benchmark Summary ===")
print(f"Dataset:              {mo_files} files in 200 directories")
print(f"mo median wall:       {med_mo_wall:.2f} ms ({files_sec_wall:,.0f} files/sec)")
print(f"mo median elapsed_ms: {med_mo_internal:.2f} ms ({files_sec_internal:,.0f} files/sec)")
print(f"du -sb median wall:   {med_du_wall:.2f} ms")
print(f"Wall speedup vs du:   {speedup:.2f}x")
PYEOF
