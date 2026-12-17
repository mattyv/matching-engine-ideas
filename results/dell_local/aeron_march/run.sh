#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Does building Aeron's own library for this CPU (-march=native) change anything? The engine code is the same in both.
#   generic  Aeron at -O3 with link-time optimisation, for any x86-64 (as in results/dell_local/latency)
#   native   the same plus -march=native
# rt16, classic and noop (Aeron and the machine alone) at 1M and 10M messages a second, single and in bursts of 100.
# Six passes, the two builds taking turns to go first; each uses its own media driver. CPUs as in ../stalls.
# Usage: run.sh GENERIC_TAG NATIVE_TAG (the build/aeron-TAG and build/e2e-TAG directories)
cd "$(dirname "$0")/../../.." || exit 1
OUT=$PWD/results/dell_local/aeron_march; declare -A tag=([generic]=${1:?} [native]=${2:?}); driver=
[ ! -e "$OUT/raw" ] || { echo "$OUT already has results"; exit 1; }
trap '[ -n "$driver" ] && kill $driver 2>/dev/null' EXIT
[ "$(cat /sys/devices/system/cpu/nohz_full)" = 4-6 ] || { echo "nohz_full is not 4-6"; exit 1; }
for build in generic native; do [ -x "build/e2e-${tag[$build]}/aeron_e2e" ] && [ -x "build/aeron-${tag[$build]}/bin/aeronmd" ] || { echo "missing $build"; exit 1; }; done
mkdir -p "$OUT/raw"; sha256sum build/e2e-{"$1","$2"}/aeron_e2e
for pass in 1 2 3 4 5 6; do
  if ((pass % 2)); then order="generic native"; engines=rt16blk,classicblk,noop; else order="native generic"; engines=noop,classicblk,rt16blk; fi
  for build in $order; do
    folder=/dev/shm/aeron-march-$build-$pass
    AERON_DIR=$folder AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 8 build/aeron-${tag[$build]}/bin/aeronmd > "$OUT/driver.log" 2>&1 & driver=$!; sleep 1
    echo "$(date +%T) before $build $pass governor=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) throttled=$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load=$(cut -d' ' -f1 /proc/loadavg)"
    AERON_DIR=$folder taskset -c 0-15 build/e2e-${tag[$build]}/aeron_e2e 500 mcore=4 pcore=5 ccore=9 load=1M,10M burst=1,100 amend=0.2 seed=$pass only=$engines csv=$OUT/raw/${build}_$pass.csv > "$OUT/raw/${build}_$pass.txt" 2>&1
    echo "exit $? $build $pass throttled=$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count)"
    kill $driver; wait $driver 2>/dev/null; driver=; rm -rf "/dev/shm/aeron-march-$build-$pass"
  done
done
echo "march finished $(date +%T)"
