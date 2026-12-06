#!/bin/bash
# Client id in the node row: before vs after.
# A: in-process per-message timing (bins by orders swept), 4 engines, seeds 0-2.
# B: rt16blk through Aeron with vs without -fno-stack-protector, 5 passes, seed = pass.
set -u
OUT=results/clientrow_local
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for s in 0 1 2; do
  for v in before after; do
    echo "A seed $s $v $(date +%T)" >> $OUT/run.log
    taskset -c 2 $OUT/lob_$v 500 amend=0.2 seed=$s only=rt16blk csv=$OUT/A_${v}_seed$s.csv > $OUT/A_${v}_seed$s.txt 2>&1
  done
done
one() { v=$1; p=$2
  DIR=/dev/shm/aeron-cr-$v-$p; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 $OUT/aeron_e2e_$v 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$p only=rt16blk csv=$OUT/p${p}_${v}.csv > $OUT/p${p}_${v}.txt 2>&1
  kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
}
for p in 1 2 3 4 5; do
  echo "B pass $p $(date +%T)" >> $OUT/run.log
  if [ $((p % 2)) = 1 ]; then one before $p; one after $p; else one after $p; one before $p; fi
done
echo done >> $OUT/run.log
