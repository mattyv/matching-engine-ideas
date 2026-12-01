#!/usr/bin/env bash
# Run 6 follow-up: the rt8 and prefetch variants against classic and rt16.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run_bare_metal_exp.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
SET=noop,classic,rt16,rt16t,rt8,rt8t,classic+pfc,rt16+pfc,rt16t+pfc,rt8+pfc,rt8t+pfc,classic+pf,rt16+pf,rt8+pf
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
stamp "correctness pass, every variant"
taskset -c "$CORE" ./lob_bench 1 100 500 only=all timed=300000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1
if grep -q MISMATCH "$OUT/quick_all.txt" || ! grep -q " OK$" "$OUT/quick_all.txt"; then stamp "CORRECTNESS FAILED"; exit 2; fi
stamp "all variants OK ($(grep -c ' OK$' "$OUT/quick_all.txt") rows)"
for p in 1 2; do
  mkdir -p "$OUT/pass$p"; stamp "pass $p: full benchmark, experiment set"
  taskset -c "$CORE" ./lob_bench 1 100 500 "only=$SET" "csv=$OUT/pass$p/full.csv" > "$OUT/pass$p/full.txt" 2>&1 || stamp "pass $p exited non-zero"
done
stamp "perf counters at 500 books"
CORE="$CORE" OUT="$OUT/perf" VARIANTS="noop classic classic+pfc rt16 rt16+pfc rt8t rt8t+pfc" scripts/run_perf.sh ./lob_bench 500 2> "$OUT/perf.log" || stamp "perf exited non-zero"
stamp "EXP DONE"
