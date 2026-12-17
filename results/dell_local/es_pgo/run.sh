#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# The PGO test that worked (../es_fixes and the first try here never loaded a usable profile). One object per build,
# a fixed -frandom-seed so that names inside anonymous namespaces match between the training build and the final one.
# Trained on both engines, 24 Nov 14:30-14:45; timed on 5 Nov 15:50-16:05 back to back, CPU 4, seven passes.
cd ~/code/matching-engine-ideas || exit 1
OUT=$PWD/results/dell_local/es_pgo; W=$PWD/build/pgo_try; rm -rf "$OUT/raw"; mkdir -p "$OUT/raw"
CXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++; C="-O3 -flto=4 -march=native -std=c++26 -DNDEBUG -Iinclude -frandom-seed=replay"
grep -oE "rt16_replay_policy>::(cancel_located|rest_order|match|amend|merge_waiting_node|merge_node)[^’]{0,40}" "$W/b/warn.txt" | sort | uniq -c
taskset -c 8-15 $CXX $C -fprofile-use -fprofile-partial-training "$W/b/r.o" -o "$W/pgo" && taskset -c 8-15 $CXX $C bench/replay_bench.cpp -o "$W/plain" && taskset -c 8-15 $CXX ${C/-O3 -flto=4/-O2} bench/replay_bench.cpp -o "$W/o2" || exit 1
sleep 10
for pass in 1 2 3 4 5 6 7; do for build in $( ((pass % 2)) && echo o2 plain pgo || echo pgo plain o2); do for engine in $( ((pass % 2)) && echo rt16blk classicblk || echo classicblk rt16blk); do
  echo "$(date +%T) $build $engine $pass governor=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) throttled=$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load=$(cut -d' ' -f1 /proc/loadavg)"
  taskset -c 4 "$W/$build" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/raw/${build}_${engine}_$pass.csv > "$OUT/raw/${build}_${engine}_$pass.txt" 2>&1; echo "exit $?"
done; done; done
