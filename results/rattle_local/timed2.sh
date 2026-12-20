#!/bin/bash
# Why is Rattle ahead? The same C++ source by GCC -O3 LTO, GCC -O2 and Clang 22 -O3, against Rattle. Build paused, always resumed.
cd ~/benchmarks/rattle_2026-12-20
resume() { pkill -CONT -s 13146; echo "build resumed"; }
trap resume EXIT HUP INT TERM
pkill -STOP -s 13146; sleep 3
D=$HOME/data/replay/es_2026-11-24; T=rattle/replay/out/replay_twin-native
cmd() { case $1 in rattle) echo ./rattle_replay $D;; gccO3_*) echo $T $D variant=${1#gccO3_};; gccO2_*) echo ./twin_gcc_O2 $D variant=${1#gccO2_};; clang_*) echo ./twin_clang $D variant=${1#clang_};; esac; }
V="rattle gccO3_rt16 gccO2_rt16 clang_rt16 gccO3_classic gccO2_classic clang_classic"
echo "governor $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) load $(cut -d' ' -f1 /proc/loadavg)"
for p in 1 2 3 4 5; do for v in $V; do echo "$v $(taskset -c 4 $(cmd $v) | grep ^RESULT)"; done; done > compilers.txt
for v in $V; do grep "^$v " compilers.txt | grep -c OK | tr '\n' ' '; grep "^$v " compilers.txt | grep -o 'ns_per_msg=[0-9.]*' | cut -d= -f2 | sort -n | tr '\n' ' '; echo " $v"; done
grep -o 'window_hash=[0-9a-f]*' compilers.txt | sort | uniq -c
if command -v perf; then for v in rattle gccO3_rt16 clang_rt16 clang_classic; do echo "-- $v (whole process, both passes and loading)"; perf stat -e instructions:u,cycles:u,branch-misses:u,dTLB-load-misses:u taskset -c 4 $(cmd $v) 2>&1 | grep -E 'instr|cycles|branch|dTLB'; done; fi
