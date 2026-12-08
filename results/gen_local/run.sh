#!/bin/bash
# Ticket generations + owner row: old (5f1baae) vs new binaries, interleaved.
# A: in-process per-message timing, seeds 0-2. B: Aeron, 5 passes, seed = pass.
set -u
OUT=results/gen_local
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for s in 0 1 2; do
  if [ $((s % 2)) = 0 ]; then ORD="old new"; else ORD="new old"; fi
  for v in $ORD; do
    echo "A seed $s $v $(date +%T)" >> $OUT/run.log
    taskset -c 2 $OUT/lob_bench_$v 500 amend=0.2 seed=$s only=rt16blk,classicblk csv=$OUT/A_${v}_seed$s.csv > $OUT/A_${v}_seed$s.txt 2>&1
  done
done
for p in 1 2 3 4 5; do
  if [ $((p % 2)) = 1 ]; then ORD="old new"; L=classicblk,rt16blk; else ORD="new old"; L=rt16blk,classicblk; fi
  for v in $ORD; do
    echo "B pass $p $v $(date +%T)" >> $OUT/run.log
    DIR=/dev/shm/aeron-gen-$p-$v; rm -rf $DIR
    AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
      taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
    AERON_DIR=$DIR taskset -c 0-23 $OUT/aeron_e2e_$v 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$p only=$L csv=$OUT/B_${v}_p${p}.csv > $OUT/B_${v}_p${p}.txt 2>&1
    kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
  done
done
echo done >> $OUT/run.log
