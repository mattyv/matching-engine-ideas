#!/bin/bash
# Add/amend price-path prefetch in process(): rt16blk before vs after, rt16tdk+pfc reference.
# Aeron e2e, 20% amends, 3 interleaved passes. Isolates 1-3,13-15 and always gives them back.
set -u
OUT=results/addpf_rerun
ARGS="500 load=1M,10M burst=1,100,1000 amend=0.2"
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for p in 1 2 3 4 5; do
  echo "pass $p $(date +%T)" >> $OUT/run.log
  AERON_BIN=results/addpf_local/aeron_e2e_before
  # e2e_run.sh runs ./build/aeron_e2e; run the old binary through the same driver setup by hand
  DIR=/dev/shm/aeron-addpf-before-$p; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 & DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 $AERON_BIN $ARGS only=rt16blk csv=$OUT/p${p}_before_rt16blk.csv > $OUT/p${p}_before_rt16blk.txt 2>&1
  kill $DRV; wait $DRV 2>/dev/null; rm -rf $DIR
  scripts/e2e_run.sh /dev/shm/aeron-addpf-after-$p $ARGS only=rt16blk csv=$OUT/p${p}_after_rt16blk.csv > $OUT/p${p}_after_rt16blk.txt 2>&1
  scripts/e2e_run.sh /dev/shm/aeron-addpf-tdk-$p $ARGS only=rt16tdk+pfc csv=$OUT/p${p}_ref_rt16tdk.csv > $OUT/p${p}_ref_rt16tdk.txt 2>&1
done
echo done >> $OUT/run.log
