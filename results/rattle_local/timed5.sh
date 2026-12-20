#!/bin/bash
# Latency by type and orders swept, lat=1 (clock_gettime pairs, one-request blocks so no look-ahead).
cd ~/benchmarks/rattle_2026-12-20/round4
V="rattle_stock clang_rt16_blocks_nolook clang_classic gcc_rt16 gcc_classic"
for w in es books; do
 if [ $w = es ]; then A="$HOME/data/replay/es_2026-11-05"; else A="$PWD/books1 instruments=500 from=00:00:00"; fi
 for p in 1 2 3 4 5; do for v in $V; do case $v in rattle_*) X="./$v $A lat=1";; *) X="./${v%%_*} $A lat=1 variant=${v#*_}";; esac; taskset -c 4 $X | grep -E '^(LAT|RESULT)' | sed "s/^/$w $p $v /"; done; done
done > latency.txt
wc -l latency.txt
