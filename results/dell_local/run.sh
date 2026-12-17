#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# rt16, rt32 and classic in process on the performance box (Dell OptiPlex, Intel i7-13700, Rocky 10.3).
# The same programs, data and order as results/rt32_local/run.sh on the laptop, so the two can be compared:
#   es      real ES order flow, 5 Nov 15:50-16:05 UTC, back to back: small orders
#   small   generated orders, the usual size mixes (wide=0)
#   big     the same, with 95% of adds and match sizes at 65,536-262,143 lots (wide=0.95)
# Five passes (a new seed each for the generated runs); one process per engine, order rotated.
# The matcher runs on CPU 4, a performance core with the timer tick off (nohz_full=4-6). Nothing here needs
# sudo: latency-mode (which limits deep sleep on CPU 4) asks for a password, so run this script inside it for that.
# The laptop's power_state.sh reads a battery and a power profile that this machine does not have, so the
# settings that matter here are logged by box_state, before and after each run and never during one.
cd "$(dirname "$0")/../.." || exit 1
OUT=${1:?give a new results folder, for example results/dell_local/o3_lto}; CORE=4; [ ! -e "$OUT/raw" ] || { echo "$OUT already has results"; exit 1; }; mkdir -p $OUT/raw
BIN=$(mktemp -d) && cp build/replay_bench build/lob_bench "$BIN" || exit 1
trap 'rm -rf "$BIN"' EXIT
box_state() {
  local cpu=/sys/devices/system/cpu
  echo "$(date +%T) state $1 governor=$(cat $cpu/cpu$CORE/cpufreq/scaling_governor) epp=$(cat $cpu/cpu$CORE/cpufreq/energy_performance_preference) no_turbo=$(cat $cpu/intel_pstate/no_turbo) nohz_full=$(cat $cpu/nohz_full) throttled=$(cat $cpu/cpu$CORE/thermal_throttle/{core,package}_throttle_count | tr '\n' '/') deep_sleep_off=$(cat $cpu/cpu$CORE/cpuidle/state*/disable | tr -d '\n') load=$(cut -d' ' -f1 /proc/loadavg)"
}
[ "$(cat /sys/devices/system/cpu/nohz_full)" = 4-6 ] || { echo "nohz_full is not 4-6: the CPU map has changed"; exit 1; }
timed() {  # timed NAME COMMAND...
  local name=$1; shift
  box_state "before $name"
  taskset -c $CORE "$@" > "$OUT/raw/$name.txt" 2>&1
  echo "exit $? $name"
  box_state "after $name"
}
git log --oneline -1; uname -r; sha256sum "$BIN"/*
orders=("rt16blk rt32blk classicblk" "rt32blk classicblk rt16blk" "classicblk rt16blk rt32blk" "rt32blk rt16blk classicblk" "classicblk rt32blk rt16blk")
for pass in 1 2 3 4 5; do
  for engine in ${orders[$((pass - 1))]}; do
    timed es_${engine}_$pass "$BIN/replay_bench" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/raw/es_${engine}_$pass.csv
  done
  for load in small:0 big:0.95; do for engine in ${orders[$((pass - 1))]}; do
    name=${load%:*}_${engine}_$pass
    timed $name "$BIN/lob_bench" 500 amend=0.2 wide=${load#*:} seed=$pass only=$engine csv=$OUT/raw/$name.csv
  done; done
done
