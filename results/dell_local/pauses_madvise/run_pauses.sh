#!/bin/bash
# Are the pauses gone with huge pages on madvise? sysjitter, then the paced ES replay of
# results/dell_local/replay (same binary, windows, speeds 1 and 10, 3 passes).
out=~/benchmarks/pauses_madvise_2026-12-17; mkdir -p "$out/replay"
binary=~/code/matching-engine-ideas/results/dell_local/replay/bin/replay_bench
state() { echo "$1 $(date +%T) gov $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle $(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load $(cut -d' ' -f1 /proc/loadavg) thp $(grep -o '\[.*\]' /sys/kernel/mm/transparent_hugepage/enabled) collapses $(awk '/^thp_collapse_alloc /{print $2}' /proc/vmstat)" >> "$out/run.log"; }
sha256sum "$binary" >> "$out/run.log"
for pass in 1 2 3; do
  state "before jitter_$pass"
  ~/.local/bin/sysjitter --cores 4 --runtime 60 1000 > "$out/jitter_$pass.txt" 2>&1
  echo "exit $? jitter_$pass" >> "$out/run.log"
  state "after jitter_$pass"
done
orders=("rt16blk classicblk noopblk" "classicblk noopblk rt16blk" "noopblk rt16blk classicblk")
windows=("busy15 2026-11-05 15:50:00 16:05:00" "busy15b 2026-11-24 14:30:00 14:45:00" "quiet1h 2026-11-24 04:00:00 05:00:00")
speeds=("s1 1 100us" "s10 10 1ms")
for pass in 1 2 3; do
  for window in "${windows[@]}"; do
    read -r window_name day from_time to_time <<< "$window"
    for speed_entry in "${speeds[@]}"; do
      read -r speed_name speed gap <<< "$speed_entry"
      for variant in ${orders[$((pass - 1))]}; do
        stem=$out/replay/P${pass}_${window_name}_${speed_name}_${variant}
        state "before $(basename "$stem")"
        taskset -c 4 "$binary" ~/data/replay/es_$day variants=$variant from=$from_time to=$to_time speed=$speed max_gap=$gap hist=1 csv="$stem.csv" > "$stem.txt" 2>&1
        echo "exit $? $(basename "$stem")" >> "$out/run.log"
        state "after $(basename "$stem")"
      done
    done
  done
done
echo done >> "$out/run.log"
