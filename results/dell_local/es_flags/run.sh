#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Why did rt16 slow down on the ES replay when the build went from -O2 to -O3 with link-time optimisation?
# One source tree, built six ways, rt16 and classic each, same data and window as ../run.sh:
#   o2, o3, o2_lto, o3_lto            which of the two changes does it
#   o2_align, o3_lto_align            every function and loop on a 64-byte boundary: if the gap closes, it is where
#                                     the code landed and not what the compiler made of it
# Seven passes, the order of the builds rotated each pass. Matcher on CPU 4; builds on 8-15 before any timing.
cd "$(dirname "$0")/../../.." || exit 1
OUT=$PWD/results/dell_local/es_flags; CORE=4; BIN=$PWD/build/es_flags
[ ! -e "$OUT/raw" ] || { echo "$OUT already has results"; exit 1; }
while pgrep -f "report_queue[.]sh" > /dev/null; do sleep 10; done
[ "$(cat /sys/devices/system/cpu/nohz_full)" = 4-6 ] || { echo "nohz_full is not 4-6: the CPU map has changed"; exit 1; }
mkdir -p "$OUT/raw" "$BIN"
CXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++
COMMON="-march=native -std=c++26 -DNDEBUG -Iinclude -Wl,-rpath,/usr/lib64"
ALIGN="-falign-functions=64 -falign-loops=64"
declare -A flags=([o2]="-O2" [o3]="-O3" [o2_lto]="-O2 -flto=4" [o3_lto]="-O3 -flto=4" [o2_align]="-O2 $ALIGN" [o3_lto_align]="-O3 -flto=4 $ALIGN")
builds=(o2 o3 o2_lto o3_lto o2_align o3_lto_align)
for build in "${builds[@]}"; do
  echo "build $build ${flags[$build]}"
  taskset -c 8-15 $CXX ${flags[$build]} $COMMON bench/replay_bench.cpp -o "$BIN/$build" || exit 1
done
git log --oneline -1; git status --short | head; sha256sum "$BIN"/*; size "$BIN"/*
sleep 120  # lets the box go quiet after the builds and the copy of the report's results
box_state() {
  local cpu=/sys/devices/system/cpu
  echo "$(date +%T) state $1 governor=$(cat $cpu/cpu$CORE/cpufreq/scaling_governor) no_turbo=$(cat $cpu/intel_pstate/no_turbo) throttled=$(cat $cpu/cpu$CORE/thermal_throttle/{core,package}_throttle_count | tr '\n' '/') load=$(cut -d' ' -f1 /proc/loadavg)"
}
for pass in 1 2 3 4 5 6 7; do
  for ((step = 0; step < ${#builds[@]}; ++step)); do
    build=${builds[$(((step + pass - 1) % ${#builds[@]}))]}
    if ((pass % 2)); then engines="rt16blk classicblk"; else engines="classicblk rt16blk"; fi
    for engine in $engines; do
      name=${build}_${engine}_$pass
      box_state "before $name"
      taskset -c $CORE "$BIN/$build" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/raw/$name.csv > "$OUT/raw/$name.txt" 2>&1
      echo "exit $? $name"
      box_state "after $name"
    done
  done
done
echo "flags finished $(date +%T)"
