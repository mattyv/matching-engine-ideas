#!/bin/bash
# rt16blk vs classicblk through Aeron IPC, 5 passes, variant order alternated per pass.
set -u
cd /home/matt/Code/matching-engine-ideas
OUT=results/aeron_local
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; powerswitch --performance off --restore-auto >/dev/null; echo "included, profile restored $(date +%T)" >> $OUT/run.log' EXIT
powerswitch --performance on >/dev/null
git rev-parse --short HEAD >> $OUT/run.log
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for p in 1 2 3 4 5; do
  if [ $((p % 2)) = 1 ]; then L=classicblk,rt16blk; else L=rt16blk,classicblk; fi
  echo "pass $p $L $(date +%T)" >> $OUT/run.log
  DIR=/dev/shm/aeron-cmp-$p; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 build/aeron_e2e 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$p only=$L csv=$OUT/p$p.csv > $OUT/p$p.txt 2>&1
  kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
done
echo done >> $OUT/run.log
