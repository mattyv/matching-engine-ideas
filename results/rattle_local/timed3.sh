#!/bin/bash
# Like for like: blocks of 64 with the C++ look-ahead on and off, against Rattle (whose look-ahead compiles to nothing). Build paused, always resumed.
cd ~/benchmarks/rattle_2026-12-20
resume() { pkill -CONT -s 13146; echo "build resumed"; }
trap resume EXIT HUP INT TERM
pkill -STOP -s 13146; sleep 3
D=$HOME/data/replay/es_2026-11-24
cmd() { case $1 in rattle) echo ./rattle_replay $D;; gcc_*) echo ./fair_gcc $D variant=${1#gcc_};; clang_*) echo ./fair_clang $D variant=${1#clang_};; esac; }
V="rattle clang_rt16 clang_rt16_far clang_classic clang_classic_far gcc_rt16 gcc_rt16_far gcc_classic gcc_classic_far"
echo "governor $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) load $(cut -d' ' -f1 /proc/loadavg)"
for p in 1 2 3 4 5; do for v in $V; do echo "$v $(taskset -c 4 $(cmd $v) | grep ^RESULT)"; done; done > lookahead.txt
for v in $V; do grep "^$v " lookahead.txt | grep -c OK | tr '\n' ' '; grep "^$v " lookahead.txt | grep -o 'ns_per_msg=[0-9.]*' | cut -d= -f2 | sort -n | tr '\n' ' '; echo " $v"; done
grep -o 'window_hash=[0-9a-f]*' lookahead.txt | sort | uniq -c
