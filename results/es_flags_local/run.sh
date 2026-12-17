#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# The laptop's copy of results/dell_local/es_flags/run.sh: the same commit built six ways, rt16 and classic on the
# ES replay, seven passes. Here rt16 uses its AVX-512 node operations, so it shows whether the slowdown from
# -O2 to -O3 with link-time optimisation belongs to the code or to the box. CPU 2, isolated with tuna.
# The source is a clean export of COMMIT, because the working tree is being edited. Other agents hold their builds
# while build/TIMING_IN_PROGRESS exists; the script waits for any that are already running.
cd "$(dirname "$0")/../.." || exit 1
REPO=$PWD; OUT=$REPO/results/es_flags_local; WORK=$REPO/build/es_flags_laptop; COMMIT=3ec90f2; LOCK=$REPO/build/TIMING_IN_PROGRESS
[ ! -e "$OUT/raw" ] || { echo "$OUT already has results"; exit 1; }
. scripts/power_state.sh
turned_on=0; isolated=0
restore() {
  [ $isolated = 1 ] && sudo -n /usr/bin/tuna include -c 2,14
  [ $turned_on = 1 ] && /usr/bin/python3 ~/.local/bin/powerswitch --performance off --restore-auto > /dev/null
  rm -f "$LOCK"; echo "restored $(date +%T) profile $(cat /sys/firmware/acpi/platform_profile)"
}
trap restore EXIT
mkdir -p "$OUT/raw" "$WORK/src" "$WORK/bin"
git archive $COMMIT include bench | tar -x -C "$WORK/src"
CXX=$HOME/opt/gcc-16.2/bin/g++-16.2
COMMON="-march=native -std=c++26 -DNDEBUG -Iinclude -Wl,-rpath,$HOME/opt/gcc-16.2/lib64"
ALIGN="-falign-functions=64 -falign-loops=64"
declare -A flags=([o2]="-O2" [o3]="-O3" [o2_lto]="-O2 -flto=1" [o3_lto]="-O3 -flto=1" [o2_align]="-O2 $ALIGN" [o3_lto_align]="-O3 -flto=1 $ALIGN")
builds=(o2 o3 o2_lto o3_lto o2_align o3_lto_align)
for build in "${builds[@]}"; do
  echo "build $build ${flags[$build]}"
  (cd "$WORK/src" && taskset -c 4-11,16-23 $CXX ${flags[$build]} $COMMON bench/replay_bench.cpp -o "$WORK/bin/$build") || exit 1
done
sha256sum "$WORK"/bin/*
touch "$LOCK"
quiet=0  # seconds in a row with no compiler, check or fuzz run
while [ $quiet -lt 20 ]; do
  if pgrep -x "cc1plus|cc1|lto1|lto1-ltrans|ld|clang|clang\+\+|clang-22|ninja|make" > /dev/null || pgrep -f "_engine_check|node_ops_chec[k]|price_ladder_chec[k]|rt_engine_fuz[z]|test_heade[r]" > /dev/null; then quiet=0; else quiet=$((quiet + 5)); fi
  sleep 5
done
[ "$(cat /sys/class/power_supply/AC*/online | head -1)" = 1 ] || { echo "on battery: not timing"; exit 1; }
if [ "$(cat /sys/firmware/acpi/platform_profile)" != performance ]; then /usr/bin/python3 ~/.local/bin/powerswitch --performance on > /dev/null; turned_on=1; sleep 3; fi
[ "$(cat /sys/firmware/acpi/platform_profile)" = performance ] || { echo "not on the performance profile: not timing"; exit 1; }
sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1; isolated=1
echo "timing starts $(date +%T)"
for pass in 1 2 3 4 5 6 7; do
  for ((step = 0; step < ${#builds[@]}; ++step)); do
    build=${builds[$(((step + pass - 1) % ${#builds[@]}))]}
    if ((pass % 2)); then engines="rt16blk classicblk"; else engines="classicblk rt16blk"; fi
    for engine in $engines; do
      name=${build}_${engine}_$pass
      power_state "before $name"
      taskset -c 2 "$WORK/bin/$build" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/raw/$name.csv > "$OUT/raw/$name.txt" 2>&1
      echo "exit $? $name"
      power_state "after $name"
    done
  done
done
echo "flags finished $(date +%T)"
