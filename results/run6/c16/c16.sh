#!/usr/bin/env bash
# Run 6 follow-up 2: 16-byte classic order against the 32-byte one and the best node variants.
cd ~/lob; O=out/c16; mkdir -p $O
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a $O/timeline.log; }
while ! grep -qE "EXP DONE|FAILED" out/exp/timeline.log; do sleep 5; done
SET=noop,classic,classic16,rt16,rt8t,classic+pfc,classic16+pfc,rt16+pfc,rt8t+pfc
for p in 1 2; do mkdir -p $O/pass$p; stamp "c16 pass $p"
  taskset -c 23 ./lob_bench_c16 1 100 500 only=$SET csv=$O/pass$p/full.csv > $O/pass$p/full.txt 2>&1; done
stamp "c16 perf"
CORE=23 OUT=$O/perf VARIANTS="noop classic classic16 classic16+pfc" scripts/run_perf.sh ./lob_bench_c16 500 2> $O/perf.log
cp c16.sh $O/; stamp "C16 DONE"
