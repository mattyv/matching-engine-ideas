#!/usr/bin/env bash
# Run 9: everything with an ID-to-location table, sized to live orders. Tail caches, table-only
# controls, calmer and deferred merging, against classic with the same table.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run9.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
MAIN=noop,classic,classicm,bm256,bm256i,bm256q,bm256d,bm256t,bm256tq,rt16,rt16i,rt16q,rt16d,rt16tb,rt16tq,classic+pfc,classicm+pfc,bm256+pfc,bm256q+pfc,bm256d+pfc,bm256tq+pfc,rt16+pfc,rt16q+pfc,rt16d+pfc,rt16tq+pfc
CH=noop,classicm,bm256tq,rt16tq,classic+pfc,classicm+pfc,bm256+pfc,bm256q+pfc,bm256d+pfc,bm256tq+pfc,rt16+pfc,rt16q+pfc,rt16d+pfc,rt16tq+pfc
ALLT=noop,classicm,bm256q,rt16q,classicm+pfc,bm256q+pfc,rt16q+pfc
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
check() {  # $1 = file
  if grep -q MISMATCH "$1" || ! grep -q " OK$" "$1"; then
    stamp "CORRECTNESS FAILED in $1: $(grep MISMATCH "$1" | awk '{print $1}' | sort | uniq -c | tr '\n' ' ')"; return 1
  fi
  stamp "OK: $(grep -c ' OK$' "$1") rows in $1"
}
stamp "correctness, every variant, 1 and 100 books, table=all"
taskset -c "$CORE" ./lob_bench 1 100 only=all timed=200000 "csv=$OUT/quick_all.csv" > "$OUT/quick_all.txt" 2>&1; check "$OUT/quick_all.txt" || exit 2
stamp "correctness, every variant, 1 and 100 books, table=live"
taskset -c "$CORE" ./lob_bench 1 100 only=all timed=200000 table=live "csv=$OUT/quick_live.csv" > "$OUT/quick_live.txt" 2>&1; check "$OUT/quick_live.txt" || exit 2
mkdir -p "$OUT/live" "$OUT/live_churn10" "$OUT/all500"
stamp "main set, 1 and 500 books, table=live"
taskset -c "$CORE" ./lob_bench 1 500 table=live "only=$MAIN" "csv=$OUT/live/full.csv" > "$OUT/live/full.txt" 2>&1 || stamp "main exited non-zero"
stamp "table=all at 500 books, for the table-size comparison"
taskset -c "$CORE" ./lob_bench 500 "only=$ALLT" "csv=$OUT/all500/full.csv" > "$OUT/all500/full.txt" 2>&1 || stamp "all500 exited non-zero"
stamp "churn test: 500 books at churn=10, table=live"
taskset -c "$CORE" ./lob_bench 500 churn=10 table=live "only=$CH" "csv=$OUT/live_churn10/full.csv" > "$OUT/live_churn10/full.txt" 2>&1 || stamp "churn exited non-zero"
stamp "RUN9 DONE"
