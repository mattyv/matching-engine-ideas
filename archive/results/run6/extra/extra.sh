#!/usr/bin/env bash
# Extra passes for run 6: per-type mean latency (RDTSC is 10 ns-coarse on Zen), THP check, THP off.
set -uo pipefail
cd ~/lob; CORE=23; O=out/extra; mkdir -p $O
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a out/timeline.log; }
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench 2> $O/build.log || { stamp "EXTRA BUILD FAILED"; exit 1; }
for p in 3 4; do
  stamp "pass $p: full benchmark with per-type mean latency (THP always)"
  if [ $p = 3 ]; then ( while :; do echo "$(date -u +%H:%M:%S) $(grep AnonHugePages /proc/meminfo) $(grep -E '^AnonPages' /proc/meminfo)"; sleep 2; done ) > $O/thp_during_pass3.log & SP=$!; fi
  mkdir -p out/pass$p
  taskset -c $CORE ./lob_bench 1 100 500 csv=out/pass$p/full.csv > out/pass$p/full.txt 2>&1
  [ $p = 3 ] && kill $SP
done
stamp "THP never: full benchmark + perf at 500"
echo never > /sys/kernel/mm/transparent_hugepage/enabled
mkdir -p out/thp_never
cat /sys/kernel/mm/transparent_hugepage/enabled > out/thp_never/thp_setting.txt
taskset -c $CORE ./lob_bench 1 100 500 csv=out/thp_never/full.csv > out/thp_never/full.txt 2>&1
CORE=$CORE OUT=out/thp_never/perf VARIANTS="noop classic rt16 rt16t" scripts/run_perf.sh ./lob_bench 500 2> out/thp_never/perf.log
echo always > /sys/kernel/mm/transparent_hugepage/enabled
stamp "EXTRA DONE"
