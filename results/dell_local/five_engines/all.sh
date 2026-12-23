cd ~/benchmarks/five-final2-20261223
bash queue.sh lfence; bash queue.sh mfence
export GXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++ CORE=4 PASSES=4 OUT=$PWD/rout LAT=1 SLOW=2000 CLOCK=lfence
VARIANTS="cpp_rt16 cpp_classic" DATA=$HOME/data/replay/es_2026-11-24 bash rattle/replay/run.sh > slow_es.txt 2>&1
touch all.done
