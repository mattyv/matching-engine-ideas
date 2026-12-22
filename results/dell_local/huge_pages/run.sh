#!/bin/bash
cd ~/benchmarks/allhuge-20261222/final || exit 1
export CXX_BENCH=/opt/rh/gcc-toolset-16/root/usr/bin/g++ CLANGXX=clang++ CLANG=clang MACHINE=box
R=results/dell_local; mkdir -p $R/rattle
echo "thp $(cat /sys/kernel/mm/transparent_hugepage/enabled); $(grep HugePages_Total /proc/meminfo); $(uname -r)"
rr() { env GXX=$CXX_BENCH RATTLE_BIN=$PWD/rattle_final CORE=4 VARIANTS="rattle cpp_rt16 cpp_classic" OUT=$PWD/rout "$@" bash rattle/replay/run.sh; }
echo "rattle start $(date +%T)"
rr PASSES=5 > $R/rattle/es.txt 2>&1; echo "rattle es $?"
rr PASSES=5 DATA=$HOME/benchmarks/rattle_2026-12-20/round4/books1 INSTRUMENTS=500 > $R/rattle/books500.txt 2>&1; echo "rattle books $?"
rr PASSES=3 LAT=1 > $R/rattle/es_lat.txt 2>&1; echo "rattle es lat $?"
rr PASSES=3 LAT=1 DATA=$HOME/benchmarks/rattle_2026-12-20/round4/books1 INSTRUMENTS=500 > $R/rattle/books500_lat.txt 2>&1; echo "rattle books lat $?"
echo "latency start $(date +%T) memlock=$(ulimit -l)"
bash scripts/latency_runset.sh $R/latency; echo "latency exit $? $(date +%T)"
for p in 1 2 3 4 5; do echo "== pass $p"; taskset -c 4 build/replay_bench ~/data/replay/es_2026-11-24; done > $R/es_wholeday.txt 2>&1; echo "wholeday $?"
PASSES=3 TRIM=1 bash scripts/replay_runset.sh $R/replay; echo "replay exit $? $(date +%T)"
echo "queue finished"
