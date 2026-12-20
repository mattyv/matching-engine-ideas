#!/bin/bash
# Prefetch and huge pages, on ES (in cache) and on 500 books (46 MB, out of cache). "4k" = huge pages off for that process.
cd ~/benchmarks/rattle_2026-12-20/round4
no_huge="python3 -c 'import ctypes,os,sys;ctypes.CDLL(None).prctl(41,1,0,0,0);os.execv(sys.argv[1],sys.argv[1:])'"
run() { local v=$1; shift; case $v in
 rattle_*) taskset -c 4 ./$v "$@";;
 *_4k) v=${v%_4k}; eval taskset -c 4 "$no_huge" ./${v%%_*} "$@" variant=${v#*_};;
 *) taskset -c 4 ./${v%%_*} "$@" variant=${v#*_};; esac; }
V="rattle_stock rattle_prefetch clang_rt16 clang_rt16_4k clang_rt16_blocks_nolook clang_rt16_blocks_nolook_4k clang_classic clang_classic_4k gcc_rt16 gcc_classic"
echo "governor $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) load $(cut -d' ' -f1 /proc/loadavg)"
for w in es books; do
 if [ $w = es ]; then A="$HOME/data/replay/es_2026-11-24"; else A="$PWD/books1 instruments=500 from=00:00:00"; fi
 for p in 1 2 3 4 5; do for v in $V; do echo "$v $(run $v $A | grep ^RESULT)"; done; done > $w.txt
 echo "== $w"; for v in $V; do grep "^$v " $w.txt | grep -c OK | tr '\n' ' '; grep "^$v " $w.txt | grep -o 'ns_per_msg=[0-9.]*' | cut -d= -f2 | sort -n | tr '\n' ' '; echo " $v"; done
 grep -o 'window_hash=[0-9a-f]*' $w.txt | sort | uniq -c
done
