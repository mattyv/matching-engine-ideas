#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Can rt16 get its ES speed back at -O3 with link-time optimisation? rt16 and classic, both treated the same:
#   plain    -O3 -flto, as every release build is now
#   inl      the same, with four small functions forced inline (build/briefs/item_d_always_inline.patch)
#   pgo      the same, and the compiler is shown a profile of both engines on ANOTHER day (24 Nov, 14:30-14:45)
#   inl_pgo  both
#   o2       -O2 without link-time optimisation, for reference
# Tested on 5 Nov, 15:50-16:05, back to back; seven passes, order rotated. CPU 4; builds and training runs on 8-15.
cd "$(dirname "$0")/../../.." || exit 1
OUT=$PWD/results/dell_local/es_fixes; CORE=4; BIN=$PWD/build/es_fixes; INL=$BIN/inl_src; PLAIN=$PWD
[ ! -e "$OUT/raw" ] || { echo "$OUT already has results"; exit 1; }
[ "$(cat /sys/devices/system/cpu/nohz_full)" = 4-6 ] || { echo "nohz_full is not 4-6"; exit 1; }
mkdir -p "$OUT/raw" "$BIN" "$INL" && tar -xzf build/inl_src.tgz -C "$INL" || exit 1
CXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++; COMMON="-march=native -std=c++26 -DNDEBUG -Iinclude -Wl,-rpath,/usr/lib64"
compile() {  # compile SOURCE_DIR NAME FLAGS...
  local source=$1 name=$2; shift 2; echo "build $name: $*"
  (cd "$source" && taskset -c 8-15 $CXX "$@" $COMMON bench/replay_bench.cpp -o "$BIN/$name") || exit 1
}
train() {  # train SOURCE_DIR NAME: profile a run of both engines on the other day, then build with it
  local source=$1 name=$2
  compile "$source" ${name}_train -O3 -flto=4 -fprofile-generate -fprofile-dir="$BIN/$name.prof" -fprofile-update=single
  taskset -c 8-15 "$BIN/${name}_train" ~/data/replay/es_2026-11-24 variants=rt16blk,classicblk from=14:30:00 to=14:45:00 speed=max > "$BIN/$name.train.txt" 2>&1 || { echo "training failed"; exit 1; }
  (cd "$source" && taskset -c 8-15 $CXX -O3 -flto=4 -fprofile-use="$BIN/$name.prof" -fprofile-partial-training -Wmissing-profile $COMMON bench/replay_bench.cpp -o "$BIN/$name") || exit 1
  find "$BIN/$name.prof" -name '*.gcda' | head -3
}
compile "$PLAIN" o2 -O2; compile "$PLAIN" plain -O3 -flto=4; compile "$INL" inl -O3 -flto=4
train "$PLAIN" pgo; train "$INL" inl_pgo
sha256sum "$BIN"/{o2,plain,inl,pgo,inl_pgo}
sleep 60
box_state() {
  local cpu=/sys/devices/system/cpu
  echo "$(date +%T) state $1 governor=$(cat $cpu/cpu$CORE/cpufreq/scaling_governor) no_turbo=$(cat $cpu/intel_pstate/no_turbo) throttled=$(cat $cpu/cpu$CORE/thermal_throttle/{core,package}_throttle_count | tr '\n' '/') load=$(cut -d' ' -f1 /proc/loadavg)"
}
builds=(o2 plain inl pgo inl_pgo)
for pass in 1 2 3 4 5 6 7; do for ((step = 0; step < ${#builds[@]}; ++step)); do
  build=${builds[$(((step + pass - 1) % ${#builds[@]}))]}
  if ((pass % 2)); then engines="rt16blk classicblk"; else engines="classicblk rt16blk"; fi
  for engine in $engines; do
    name=${build}_${engine}_$pass; box_state "before $name"
    taskset -c $CORE "$BIN/$build" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/raw/$name.csv > "$OUT/raw/$name.txt" 2>&1
    echo "exit $? $name"; box_state "after $name"
  done
done; done
echo "fixes finished $(date +%T)"
