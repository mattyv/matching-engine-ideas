#!/usr/bin/env bash
# Run 7: the mixed size mix, latency bins, prefetch on the bitmap designs, and the churn test.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run7.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
SET=noop,classic,classic16,node32,bm256,rt16,rt16t,rt8t,classic+pfc,classic16+pfc,node32+pfc,bm256+pfc,rt16+pfc,rt16t+pfc,rt8t+pfc
CH=noop,classic,classic16,node32,bm256,rt16,rt8t,classic+pfc,rt16+pfc,rt8t+pfc
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
echo "prefetch instructions in binary: $(objdump -d lob_bench | grep -c prefetch)" >> "$OUT/build.log"
stamp "correctness pass, every variant, 1 and 100 books"
taskset -c "$CORE" ./lob_bench 1 100 only=all timed=200000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1
if grep -q MISMATCH "$OUT/quick_all.txt" || ! grep -q " OK$" "$OUT/quick_all.txt"; then stamp "CORRECTNESS FAILED"; exit 2; fi
stamp "all variants OK ($(grep -c ' OK$' "$OUT/quick_all.txt") rows)"
for p in 1 2; do
  mkdir -p "$OUT/pass$p"; stamp "pass $p: 1 100 500 books, main set"
  taskset -c "$CORE" ./lob_bench 1 100 500 "only=$SET" "csv=$OUT/pass$p/full.csv" > "$OUT/pass$p/full.txt" 2>&1 || stamp "pass $p exited non-zero"
done
mkdir -p "$OUT/churn10"; stamp "churn test: 500 books at churn=10 (five times the default)"
taskset -c "$CORE" ./lob_bench 500 churn=10 "only=$CH" "csv=$OUT/churn10/full.csv" > "$OUT/churn10/full.txt" 2>&1 || stamp "churn run exited non-zero"
stamp "perf counters at 500 books"
CORE="$CORE" OUT="$OUT/perf" VARIANTS="noop classic classic16 node32 bm256 rt16 rt8t classic+pfc rt16+pfc rt8t+pfc" scripts/run_perf.sh ./lob_bench 500 2> "$OUT/perf.log" || stamp "perf exited non-zero"
stamp "RUN7 DONE"
