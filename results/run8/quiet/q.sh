#!/usr/bin/env bash
# Run 8, part 2: the calmer merge trigger (q) against the eager one (m) and no merging, one build.
cd ~/lob; O=out/quiet; mkdir -p $O
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a $O/timeline.log; }
while ! grep -qE "RUN8 DONE|FAILED" out/timeline.log; do sleep 5; done
SET=noop,classic,classicm,bm256,bm256m,bm256q,rt16,rt16m,rt16q,ck8,ck8m,ck8q,classic+pfc,classicm+pfc,bm256+pfc,bm256q+pfc,rt16+pfc,rt16q+pfc,ck8+pfc,ck8q+pfc
stamp "quick correctness, 1 and 100 books"
taskset -c 23 ./lob_bench_q 1 100 only=$SET timed=200000 csv=$O/quick.csv > $O/quick.txt 2>&1
stamp "mismatches: $(grep -c MISMATCH $O/quick.txt)  ok rows: $(grep -c " OK$" $O/quick.txt)"
mkdir -p $O/pass1 $O/churn10
stamp "pass: 1 100 500 books"
taskset -c 23 ./lob_bench_q 1 100 500 only=$SET csv=$O/pass1/full.csv > $O/pass1/full.txt 2>&1
stamp "churn test: 500 books at churn=10"
taskset -c 23 ./lob_bench_q 500 churn=10 only=$SET csv=$O/churn10/full.csv > $O/churn10/full.txt 2>&1
cp q.sh $O/; stamp "QUIET DONE"
