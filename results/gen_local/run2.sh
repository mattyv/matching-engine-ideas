#!/bin/bash
# Round 2: old (5f1baae) vs new vs new with cancel() forced inline (inl), rotated order.
set -u
OUT=results/gen_local
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run2.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run2.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
ORDS=("old new inl" "new inl old" "inl old new" "old inl new" "new old inl")
for s in 0 1 2; do
  for v in ${ORDS[$s]}; do
    echo "A seed $s $v $(date +%T)" >> $OUT/run2.log
    taskset -c 2 $OUT/lob_bench_$v 500 amend=0.2 seed=$s only=rt16blk,classicblk csv=$OUT/R2A_${v}_seed$s.csv > $OUT/R2A_${v}_seed$s.txt 2>&1
  done
done
for p in 1 2 3 4 5; do
  if [ $((p % 2)) = 1 ]; then L=classicblk,rt16blk; else L=rt16blk,classicblk; fi
  for v in ${ORDS[$((p-1))]}; do
    echo "B pass $p $v $(date +%T)" >> $OUT/run2.log
    DIR=/dev/shm/aeron-gen2-$p-$v; rm -rf $DIR
    AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
      taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
    AERON_DIR=$DIR taskset -c 0-23 $OUT/aeron_e2e_$v 500 load=1M,10M burst=1,100 amend=0.2 seed=$p only=$L csv=$OUT/R2B_${v}_p${p}.csv > $OUT/R2B_${v}_p${p}.txt 2>&1
    kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
  done
done
echo done >> $OUT/run2.log
