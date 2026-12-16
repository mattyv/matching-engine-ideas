#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Usage: [E2E_CXX=g++-16] [POWER_CPU=2] scripts/e2e_run.sh AERON_DIR ARGS...
# Runs the aeron_e2e built by the compiler named in toolchain.mk (E2E_CXX picks another, which
# must have been built with make e2e E2E_CXX=...) against a fresh media driver built by those
# same compilers. It prints who built them and refuses to run if they are not the current ones.
# The media driver runs on CPU 5 (a compact core), shared threading, log buffers pre-touched.
set -u
cd "$(dirname "$0")/.." || exit 1
. scripts/toolchain.sh  # E2E_BIN and AERON_PREFIX: aeron_e2e and the media driver built by one compiler
require_e2e_built_by_current
. scripts/power_state.sh  # power_state: profile, mains, boost and clock
DIR=$1; shift
rm -rf "$DIR"
AERON_DIR=$DIR AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
  AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
  taskset -c 5 "$AERON_PREFIX"/bin/aeronmd >"$DIR.driver.log" 2>&1 &
DRV=$!
sleep 1
# The power state goes to this script's output, just before the run and just after it, for the
# matcher's CPU (POWER_CPU, default 2: pass mcore= to aeron_e2e and set POWER_CPU to match).
power_state "before aeron_e2e" "${POWER_CPU:-2}"
AERON_DIR=$DIR taskset -c 0-23 "$E2E_BIN" "$@"
rc=$?
power_state "after aeron_e2e" "${POWER_CPU:-2}"
kill $DRV 2>/dev/null; wait $DRV 2>/dev/null
rm -rf "$DIR"
exit $rc
