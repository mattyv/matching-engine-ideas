#!/usr/bin/env bash
# Run 13: latency under load. Arrival-to-completion time at fixed arrival rates, evenly spaced and in
# bursts. The cancel prefetch only fires for messages that have already arrived.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run13.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
SET=noop,classic+pfc,classicm+pfc,rt16+pfc,rt16tb+pfc,bm256tl+pfc,rt16i+pfc,rt16td+pfc,bm256d+pfc
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
stamp "correctness, every active variant, 1 and 100 books"
taskset -c "$CORE" ./lob_bench 1 100 only=all timed=200000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1
if grep -q MISMATCH "$OUT/quick_all.txt" || ! grep -q " OK$" "$OUT/quick_all.txt"; then stamp "CORRECTNESS FAILED"; exit 2; fi
stamp "OK: $(grep -c ' OK$' "$OUT/quick_all.txt") rows"
stamp "reference pass (throughput and one-at-a-time latency), 1 and 500 books"
taskset -c "$CORE" ./lob_bench 1 500 "only=$SET" "csv=$OUT/ref.csv" > "$OUT/ref.txt" 2>&1 || stamp "ref exited non-zero"
for nb in 500 1; do
  stamp "load test, $nb book(s): rates 1M 10M 30M, bursts 1 100 1000"
  taskset -c "$CORE" ./lob_bench $nb "only=$SET" load=1M,10M,30M burst=1,100,1000 "csv=$OUT/load$nb.csv" > "$OUT/load$nb.txt" 2>&1 || stamp "load $nb exited non-zero"
  stamp "load $nb: $(grep -c MISMATCH "$OUT/load$nb.txt") mismatches"
done
stamp "RUN13 DONE"
