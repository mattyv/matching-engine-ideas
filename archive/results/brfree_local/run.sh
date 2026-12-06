#!/bin/bash
# Branch-free merge trigger in cancel_located(): before vs brfree.
# Aeron e2e, 20% amends, 5 interleaved passes. Isolates 1-3,13-15 and always gives them back.
set -u
OUT=results/brfree_local
ARGS="500 load=1M,10M burst=1,100,1000 amend=0.2"
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
one() { v=$1; p=$2
  DIR=/dev/shm/aeron-brf-$v-$p; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 $OUT/aeron_e2e_$v $ARGS only=rt16blk csv=$OUT/p${p}_${v}.csv > $OUT/p${p}_${v}.txt 2>&1
  kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
}
for p in 1 2 3 4 5; do
  echo "pass $p $(date +%T)" >> $OUT/run.log
  if [ $((p % 2)) = 1 ]; then one before $p; one brfree $p; else one brfree $p; one before $p; fi
done
echo done >> $OUT/run.log
