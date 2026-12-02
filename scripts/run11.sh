#!/usr/bin/env bash
# Run 11: can bm256 have the tail cache without paying for it on cancels? Two fixes, measured apart:
# a store that never loads the cache entry (ts), and the cache inside the level entry (tl).
# table=all throughout (see run 9). Three passes plus the churn test.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run11.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
SET=noop,classic+pfc,classicm+pfc,bm256+pfc,bm256t+pfc,bm256ts+pfc,bm256tl+pfc,rt16+pfc,rt16tb+pfc,bm256d+pfc,bm256td+pfc,bm256tsd+pfc,bm256tld+pfc,rt16d+pfc,rt16td+pfc
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
stamp "correctness, every variant, 1 and 100 books"
taskset -c "$CORE" ./lob_bench 1 100 only=all timed=200000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1
if grep -q MISMATCH "$OUT/quick_all.txt" || ! grep -q " OK$" "$OUT/quick_all.txt"; then
  stamp "CORRECTNESS FAILED: $(grep MISMATCH "$OUT/quick_all.txt" | awk '{print $1}' | sort | uniq -c | tr '\n' ' ')"; exit 2
fi
stamp "OK: $(grep -c ' OK$' "$OUT/quick_all.txt") rows"
for p in 1 2 3; do
  mkdir -p "$OUT/pass$p"; stamp "pass $p, 500 books"
  taskset -c "$CORE" ./lob_bench 500 "only=$SET" "csv=$OUT/pass$p/full.csv" > "$OUT/pass$p/full.txt" 2>&1 || stamp "pass $p exited non-zero"
done
mkdir -p "$OUT/churn10"; stamp "churn test, 500 books at churn=10"
taskset -c "$CORE" ./lob_bench 500 churn=10 "only=$SET" "csv=$OUT/churn10/full.csv" > "$OUT/churn10/full.txt" 2>&1 || stamp "churn exited non-zero"
stamp "RUN11 DONE"
