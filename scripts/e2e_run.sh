#!/bin/bash
# Usage: scripts/e2e_run.sh AERON_DIR ARGS...   (runs build/aeron_e2e against a fresh driver)
# The media driver runs on CPU 5 (a compact core), shared threading, log buffers pre-touched.
set -u
DIR=$1; shift
rm -rf "$DIR"
AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
  AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
  taskset -c 5 build/aeron/bin/aeronmd >"$DIR.driver.log" 2>&1 &
DRV=$!
sleep 1
AERON_DIR=$DIR taskset -c 0-23 ./build/aeron_e2e "$@"
rc=$?
kill $DRV 2>/dev/null; wait $DRV 2>/dev/null
rm -rf "$DIR"
exit $rc
