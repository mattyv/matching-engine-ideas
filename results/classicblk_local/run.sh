#!/bin/bash
# Fair baseline: classicblk (classic_engine.hpp behind process()) vs rt16blk, plus the bench engines.
# A: in-process per-message timing, seeds 0-2. B: Aeron, 5 passes, seed = pass.
set -u
OUT=results/classicblk_local
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for s in 0 1 2; do
  echo "A seed $s $(date +%T)" >> $OUT/run.log
  taskset -c 2 $OUT/lob_bench_hdr 500 amend=0.2 seed=$s only=classic+pfc,classicblk,rt16td+pfc,rt16blk csv=$OUT/A_seed$s.csv > $OUT/A_seed$s.txt 2>&1
done
for p in 1 2 3 4 5; do
  echo "B pass $p $(date +%T)" >> $OUT/run.log
  if [ $((p % 2)) = 1 ]; then L=classicblk,rt16blk,classic+pfc; else L=rt16blk,classicblk,classic+pfc; fi
  DIR=/dev/shm/aeron-cb-$p; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 $OUT/aeron_e2e 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$p only=$L csv=$OUT/p${p}.csv > $OUT/p${p}.txt 2>&1
  kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
done
echo done >> $OUT/run.log
