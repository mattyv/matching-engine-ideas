#!/bin/bash
# Latency by type and orders swept, lat=1: one shared C clock object (lfence;rdtsc), one-request blocks, no look-ahead. 4k = huge pages off.
cd ~/benchmarks/rattle_2026-12-20/round5
no_huge="python3 -c 'import ctypes,os,sys;ctypes.CDLL(None).prctl(41,1,0,0,0);os.execv(sys.argv[1],sys.argv[1:])'"
echo "governor $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) load $(cut -d' ' -f1 /proc/loadavg)"
for w in es books; do
 if [ $w = es ]; then A="$HOME/data/replay/es_2026-11-05"; else A="$PWD/../round4/books1 instruments=500 from=00:00:00"; fi
 for p in 1 2 3 4 5; do for v in rattle clang_rt16_blocks_nolook clang_rt16_blocks_nolook_4k clang_classic clang_classic_4k; do
  b=${v%_4k}; case $v in rattle) X="./rattle_clocked $A lat=1";; *_4k) X="$no_huge ./clang $A lat=1 variant=${b#clang_}";; *) X="./clang $A lat=1 variant=${b#clang_}";; esac
  eval taskset -c 4 $X | grep -E '^(LAT|RESULT)' | sed "s/^/$w $p $v /"; done; done
done > latency2.txt
grep -c OK latency2.txt
