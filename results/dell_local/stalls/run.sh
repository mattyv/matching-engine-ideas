#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Does the performance box stall the way the laptop did (results/gcc162_local, results/stalls_after_reboot_local)?
# rt16, classic and noop (no engine: Aeron and the machine alone) through Aeron IPC at 1M and 10M messages a second, in bursts of 1, 100 and 1000.
# Matcher on CPU 4 and producer on CPU 5 (performance cores, timer tick off); Aeron's driver and the clients'
# own helper threads on the efficiency cores 8 to 10. Logins may lock only 8 MiB here, so mlockall fails and the
# program says so; its buffers are touched before timing, and swap is checked before and after each run.
cd "$(dirname "$0")/../../.." || exit 1
OUT=$PWD/results/dell_local/stalls; PASSES=${1:-10}; mkdir -p $OUT/raw
A=$(ls -d build/aeron-16.2.1-*/ | head -1); PROGRAM=$(readlink -f build/aeron_e2e); driver=
trap '[ -n "$driver" ] && kill $driver 2>/dev/null' EXIT
[ "$(cat /sys/devices/system/cpu/nohz_full)" = 4-6 ] || { echo "nohz_full is not 4-6: the CPU map has changed"; exit 1; }
box_state() {
  local cpu=/sys/devices/system/cpu
  echo "$(date +%T) state $1 governor=$(cat $cpu/cpu4/cpufreq/scaling_governor) no_turbo=$(cat $cpu/intel_pstate/no_turbo) throttled=$(cat $cpu/cpu4/thermal_throttle/{core,package}_throttle_count | tr '\n' '/') load=$(cut -d' ' -f1 /proc/loadavg) $(grep -E '^(MemAvailable|SwapFree)' /proc/meminfo | tr -s ' \n' ' ')$(grep -E '^(pswpin|pswpout|compact_stall) ' /proc/vmstat | tr '\n' ' ')"
  awk -v label="$1" 'NR>1 {printf "irq %s %s cpu4=%s cpu5=%s %s\n", label, $1, $6, $7, $NF}' /proc/interrupts | grep -v "cpu4=0 cpu5=0" >> $OUT/interrupts.log
}
sha256sum $PROGRAM; uname -r; uptime
for ((pass = 1; pass <= PASSES; ++pass)); do
  if ((pass % 2)); then engines=rt16blk,classicblk,noop; else engines=noop,classicblk,rt16blk; fi
  folder=/dev/shm/aeron-box-$pass
  AERON_DIR=$folder AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 8 $A/bin/aeronmd > $OUT/driver.log 2>&1 & driver=$!; sleep 1
  box_state before_$pass
  AERON_DIR=$folder taskset -c 0-15 $PROGRAM 500 mcore=4 pcore=5 ccore=9 load=1M,10M burst=1,100,1000 amend=0.2 seed=$pass only=$engines csv=$OUT/raw/pass_$pass.csv > $OUT/raw/pass_$pass.txt 2>&1
  echo "exit $? pass $pass"
  box_state after_$pass
  kill $driver; wait $driver 2>/dev/null; driver=; rm -rf "/dev/shm/aeron-box-$pass"
done
