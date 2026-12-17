#!/bin/bash
# Seven interleaved passes of every variant, then seven of the every-message variants with a ring that never fills.
cd ~/code/instrument_2026-12-17
state() { echo "$1 $(date +%T) gov $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle $(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load $(cut -d" " -f1 /proc/loadavg) collapses $(awk "/thp_collapse_alloc /{print \$2}" /proc/vmstat) thp $(cat /sys/kernel/mm/transparent_hugepage/enabled)"; }
DATA=~/data/replay/es_2026-11-24
for pass in 0 1 2 3 4 5 6; do
  state "before main $pass"
  build/instrument_bench $DATA from=14:30:00 to=15:30:00 pass=$pass order=shuffle timers=$([ $pass = 0 ] && echo 1 || echo 0) csv=out/main.csv > out/main_$pass.txt 2>&1; echo "exit $?"
  state "after main $pass"
  build/instrument_bench_ring64m $DATA from=14:30:00 to=15:30:00 limit=500000 pass=$pass order=shuffle only=none,none_again,ts_rdtsc_msg,quill_msg,xtr_msg timers=0 csv=out/ring64m.csv > out/ring64m_$pass.txt 2>&1; echo "exit $?"
  state "after ring64m $pass"
done
echo done
