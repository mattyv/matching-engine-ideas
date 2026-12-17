#!/bin/bash
# Four aeron_e2e builds, 5 passes, order rotating; box cores as in scripts/machine.sh.
work=~/code/strided_fix_2026-12-17; out=$work/out; mkdir -p "$out"
driver_binary=$(readlink -f ~/code/matching-engine-ideas/build/aeron-16.2.1-ce99e099/bin/aeronmd)
declare -A binary
binary[old]=~/code/aeron_check_2026-12-17/old/build/e2e-16.2.1-ce99e099/aeron_e2e
for build in head offset address; do binary[$build]=$work/$build/build/e2e-16.2.1-ce99e099/aeron_e2e; done
state() { echo "$1 $(date +%T) gov $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle $(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load $(cut -d' ' -f1 /proc/loadavg) thp $(grep -o '\[.*\]' /sys/kernel/mm/transparent_hugepage/enabled) collapses $(awk '/^thp_collapse_alloc /{print $2}' /proc/vmstat)" >> "$out/run.log"; }
orders=("old head offset address" "address offset head old" "head address old offset" "offset old address head" "old offset head address")
for build in old head offset address; do sha256sum "${binary[$build]}" >> "$out/run.log"; done
for pass in 1 2 3 4 5; do
  for build in ${orders[$((pass - 1))]}; do
    dir=/dev/shm/strided-$pass-$build; rm -rf "$dir"
    AERON_DIR=$dir AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 8 "$driver_binary" >> "$out/aeronmd.log" 2>&1 &
    driver=$!; sleep 1
    state "before p${pass}_$build"
    AERON_DIR=$dir taskset -c 0-15 "${binary[$build]}" 500 mcore=4 pcore=5 ccore=9 load=10M burst=1,100 amend=0.2 seed=$pass only=rt16blk,classicblk csv="$out/p${pass}_$build.csv" > "$out/p${pass}_$build.txt" 2>&1
    echo "exit $? p${pass}_$build" >> "$out/run.log"
    state "after p${pass}_$build"
    kill $driver; wait $driver 2>/dev/null; rm -rf "$dir"
  done
done
echo done >> "$out/run.log"
