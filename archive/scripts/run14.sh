#!/usr/bin/env bash
# Run 14: is it the clock? The same machine at full speed and capped (default 2.0 GHz), same build.
# For each speed: one throughput pass at 1 and 500 books, then the load test at 500 books.
# Usage (repo root, on the server, after prep_bare_metal.sh): scripts/run14.sh OUT_DIR CORE [CAP_KHZ]
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; CAP=${3:-2000000}; mkdir -p "$OUT"
SET=noop,classic+pfc,classicm+pfc,rt16+pfc,rt16tb+pfc,bm256tl+pfc,rt16i+pfc,rt16td+pfc,bm256d+pfc
F=/sys/devices/system/cpu/cpu$CORE/cpufreq
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> "$OUT/build.log" || { stamp "BUILD FAILED"; exit 1; }
stamp "driver $(cat $F/scaling_driver) governor $(cat $F/scaling_governor) max $(cat $F/cpuinfo_max_freq) min $(cat $F/cpuinfo_min_freq)"
FULL=$(cat $F/scaling_max_freq)
measure() {  # $1 = label: prints the clock the pinned core really runs at, from cycles over task time
  taskset -c "$CORE" perf stat -x, -e cycles,task-clock -o "$OUT/freq_$1.csv" ./lob_bench 1 only=classic timed=2000000 > /dev/null 2>&1
  awk -F, '$3=="cycles"{c=$1} $3 ~ /task-clock/{t=$1} END{ if (t>0) printf "%.2f GHz\n", c/t/1e6*1e3/1e3; else print "unknown" }' "$OUT/freq_$1.csv"
}
for mode in full capped; do
  if [ $mode = capped ]; then echo "$CAP" > $F/scaling_max_freq; sleep 1; else echo "$FULL" > $F/scaling_max_freq; fi
  stamp "$mode: scaling_max_freq $(cat $F/scaling_max_freq), measured $(measure $mode)"
  mkdir -p "$OUT/$mode"
  taskset -c "$CORE" ./lob_bench 1 500 "only=$SET" "csv=$OUT/$mode/thr.csv" > "$OUT/$mode/thr.txt" 2>&1 || stamp "$mode thr exited non-zero"
  stamp "$mode: throughput pass done, $(grep -c MISMATCH "$OUT/$mode/thr.txt") mismatches"
  taskset -c "$CORE" ./lob_bench 500 "only=$SET" load=1M,5M,10M,20M burst=1,100,1000 "csv=$OUT/$mode/load.csv" > "$OUT/$mode/load.txt" 2>&1 || stamp "$mode load exited non-zero"
  stamp "$mode: load test done, $(grep -c MISMATCH "$OUT/$mode/load.txt") mismatches"
done
echo "$FULL" > $F/scaling_max_freq
stamp "RUN14 DONE"
