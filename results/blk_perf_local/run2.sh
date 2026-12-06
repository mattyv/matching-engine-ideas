#!/bin/bash
# cycles-only (no multiplexing) and a 4-event fills run, both engines interleaved, 2 passes.
set -u
S=/tmp/claude-1000/s/185312014118/scratchpad/perf_blk
PERF="sudo -n -u matt -g perf_users /usr/local/lib/perf-users/perf"
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included' EXIT
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
one() { # tag eng events...
  tag=$1; eng=$2; shift 2
  DIR=/dev/shm/aeron-perf-$tag; rm -rf $DIR
  AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
    AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
    taskset -c 5 build/aeron/bin/aeronmd >$S/$tag.driver.log 2>&1 &
  DRV=$!; sleep 1
  $PERF record -C 2 -o $S/$tag.data "$@" -- env AERON_DIR=$DIR taskset -c 0-23 ./build/aeron_e2e 500 load=1M burst=1000 only=$eng csv=$S/$tag.csv > $S/$tag.txt 2>&1
  kill $DRV 2>/dev/null; wait $DRV 2>/dev/null; rm -rf $DIR
}
for pass in 7 8 9; do
  for eng in rt16td+pfc rt16blk; do
    e=${eng//+/_}
    one fill_${e}_p$pass $eng -e cycles/period=1000000/ -e ls_dmnd_fills_from_sys.local_l2/period=2000/ -e ls_dmnd_fills_from_sys.local_ccx/period=2000/ -e ls_dmnd_fills_from_sys.dram_io_near/period=1000/
  done
done
