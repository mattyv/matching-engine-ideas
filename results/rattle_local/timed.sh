#!/bin/bash
# Times the variants on CPU 4 with the agent's build (session 13146) paused; always resumes it on exit.
cd ~/benchmarks/rattle_2026-12-20
resume() { pkill -CONT -s 13146; echo "build resumed"; }
trap resume EXIT HUP INT TERM
pkill -STOP -s 13146; sleep 3
state() { echo "$1 $(date +%T) governor=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle=$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count)/$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/package_throttle_count) load=$(cut -d' ' -f1 /proc/loadavg)"; }
state before
for day in 2026-11-24 2026-11-05; do
  echo "== $day"
  CORE=4 PASSES=7 BUILD=0 MARCH=native RATTLE_BIN=$PWD/rattle_replay DATA=$HOME/data/replay/es_$day OUT=$PWD/rattle/replay/out bash rattle/replay/run.sh 2>$day.err
  grep -c OK $day.err; tail -2 $day.err | cut -c1-150
done
state after
