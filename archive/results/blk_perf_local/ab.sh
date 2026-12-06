#!/bin/bash
set -u
S=/tmp/claude-1000/s/185312014118/scratchpad/perf_blk
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included' EXIT
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
one() { tag=$1; bin=$2; eng=$3
  DIR=/dev/shm/aeron-ab-$tag; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
    AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >/dev/null 2>&1 &
  DRV=$!; sleep 1
  AERON_DIR=$DIR taskset -c 0-23 $bin 500 load=1M,10M burst=1,100,1000 only=$eng csv=$S/ab_$tag.csv > $S/ab_$tag.txt 2>&1
  kill $DRV 2>/dev/null; wait $DRV 2>/dev/null; rm -rf $DIR
}
for p in 1 2 3; do
  one blk_orig_p$p $S/aeron_e2e_orig rt16blk
  one blk_noid_p$p $S/aeron_e2e_noid rt16blk
  one td_p$p $S/aeron_e2e_orig rt16td+pfc
done
