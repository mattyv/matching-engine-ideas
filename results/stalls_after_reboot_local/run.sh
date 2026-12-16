#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Do the stalls at 10M/s go away after a reboot? The same two programs and the same load as
# results/gcc162_local/stalls_old_new (15 Dec, before the reboot): the 10 Dec code against the 15 Dec code,
# both with Aeron built by Ubuntu's GCC 16, order alternated. Each pass is 12 runs of each program.
# Between runs, never during one, it logs the power state, memory, and interrupts on the timed cores.
cd /home/matt/Code/matching-engine-ideas || exit 1
OUT=$PWD/results/stalls_after_reboot_local; A=build/aeron-16.0.1-b84d2074; PASSES=${1:-10}
. scripts/power_state.sh
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
driver=
restore() { [ -n "$driver" ] && kill "$driver" 2>/dev/null; sudo -n /usr/bin/tuna include -c 1-3,13-15; $PROFILE --performance off; $PROFILE --status; }
trap restore EXIT
system_state() { echo "state $1 $(date +%T) $(grep -E '^(MemAvailable|SwapFree)' /proc/meminfo | tr -s ' \n' ' ') $(grep -E '^(pswpin|pswpout|compact_stall|allocstall_normal|thp_split_page) ' /proc/vmstat | tr '\n' ' ') load $(cut -d' ' -f1-3 /proc/loadavg)"; awk -v label="$1" 'NR>1 {total=$3+$4+$5+$15+$16+$17; if (total) printf "irq %s %s %s %s %s\n", label, $1, $3, $4, $5}' /proc/interrupts >> "$OUT/interrupts.log"; }
$PROFILE --performance on || exit 1
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3; uptime
for ((pass = 1; pass <= PASSES; ++pass)); do
  if ((pass%2)); then order="old new"; engines=rt16blk,classicblk; else order="new old"; engines=classicblk,rt16blk; fi
  for code in $order; do
    if [ $code = old ]; then program=build/stall_old/aeron_e2e_10dec; else program=build/e2e-16.0.1-b84d2074/aeron_e2e; fi
    folder=/dev/shm/aeron-reboot-$code-$pass
    AERON_DIR=$folder AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 5 $A/bin/aeronmd > "$OUT/driver.log" 2>&1 & driver=$!; sleep 1
    power_state "before ${code}_$pass" 2; system_state "before_${code}_$pass"
    AERON_DIR=$folder taskset -c 0-23 $program 500 load=10M burst=1,100,1000 amend=0.2 seed=$pass only=$engines csv="$OUT/${code}_$pass.csv" > "$OUT/${code}_$pass.txt" 2>&1; echo "exit $? $code $pass $(date +%T)"
    power_state "after ${code}_$pass" 2; system_state "after_${code}_$pass"
    kill $driver; wait $driver 2>/dev/null; driver=; rm -rf "/dev/shm/aeron-reboot-$code-$pass"
  done
done
