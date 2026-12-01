#!/usr/bin/env bash
# The whole bare-metal sequence: build, correctness pass over all variants, then N passes of
# (full benchmark + perf counters). Run from the repo root on the server, after prep_bare_metal.sh.
# Usage: scripts/run_bare_metal.sh OUT_DIR CORE [PASSES=2]
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; PASSES=${3:-2}
mkdir -p "$OUT"
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }

stamp "build"
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
{ g++ --version | head -1; echo "flags: -O2 -march=native -std=c++20"; g++ -march=native -Q --help=target | grep -E "^\s+-march=|^\s+-mtune="; } >> "$OUT/build.log" 2>&1

stamp "correctness pass, all variants"
taskset -c "$CORE" ./lob_bench 1 100 500 only=all timed=300000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1
if grep -q MISMATCH "$OUT/quick_all.txt" || ! grep -q " OK" "$OUT/quick_all.txt"; then
  stamp "CORRECTNESS FAILED (MISMATCH or no rows) - stopping before timed runs"; exit 2
fi
stamp "all variants OK ($(grep -c ' OK$' "$OUT/quick_all.txt") rows)"

for p in $(seq 1 "$PASSES"); do
  d="$OUT/pass$p"; mkdir -p "$d"
  stamp "pass $p: full benchmark 1 100 500"
  taskset -c "$CORE" ./lob_bench 1 100 500 "csv=$d/full.csv" > "$d/full.txt" 2>&1 || stamp "pass $p full run exited non-zero"
  stamp "pass $p: perf counters 100 500"
  CORE="$CORE" OUT="$d/perf" scripts/run_perf.sh ./lob_bench 100 500 2> "$d/perf.log" || stamp "pass $p perf exited non-zero"
done
grep -E "MemTotal|Huge" /proc/meminfo > "$OUT/meminfo_after.txt"
stamp "DONE"
