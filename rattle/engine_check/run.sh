#!/bin/bash
# The whole correctness run of the Rattle engine, on the compact cores, timing nothing:
#   1. engine_check, two builds: the plain O3 build (the code the benchmark times, with no bounds or overflow checks) and a
#      checked build (the same source with #![dialect(Rust)], which panics on any overflow, shift or bad index). Several
#      seeds each, at least MIN_TOTAL requests per build in all.
#   2. compare_cpp.sh: the day hash, merge counts and nodes used against the C++ engine on both ES days and two stress
#      streams (engine_check cannot see merging: an engine that never merges passes it).
#
#   rattle/engine_check/run.sh
#
# Environment: SEEDS (default "1 2 3"), REQUESTS (per configuration, per mode, per seed; default 160000, so about 24
# configurations x 3 seeds = 11M requests per build), MIN_TOTAL (default 10000000; the run fails if a build checked fewer),
# SKIP_COMPARE=1 to leave out step 2, JOBS (default 4), CORES (default 4-11,16-23).
# PREBUILT=1 uses existing outputs, including the generated checked copy.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
SEEDS=${SEEDS:-"1 2 3"}
REQUESTS=${REQUESTS:-160000}
MIN_TOTAL=${MIN_TOTAL:-10000000}
JOBS=${JOBS:-4}
spare="taskset -c ${CORES:-4-11,16-23}"
cd "$repo/rattle"
if [ "${PREBUILT:-0}" != 1 ]; then
  "$here/make_checked.sh" "$repo/rattle" engine_check/checked
  $spare bazel build --jobs="$JOBS" //engine:with_proofs //engine_check:engine_check //engine_check/checked/engine_check:engine_check >&2
fi
status=0
for build in plain checked; do
  if [ "$build" = plain ]; then binary=bazel-bin/engine_check/engine_check; else binary=bazel-bin/engine_check/checked/engine_check/engine_check; fi
  total=0
  for seed in $SEEDS; do
    output=$($spare "$binary" requests="$REQUESTS" seed="$seed") || { echo "$output" | tail -5; echo "engine_check ($build, seed $seed): FAILED"; exit 1; }
    count=$(grep -o 'engine_check: [0-9]* requests, ALL OK' <<<"$output" | grep -o '[0-9]*' | head -1)
    total=$((total + count))
    echo "engine_check $build seed $seed: $count requests, ALL OK"
  done
  echo "engine_check $build: $total requests in all"
  [ "$total" -ge "$MIN_TOTAL" ] || { echo "engine_check $build: fewer than $MIN_TOTAL requests (raise REQUESTS or SEEDS)"; status=1; }
done
if [ "${SKIP_COMPARE:-0}" != 1 ]; then
  "$here/compare_cpp.sh" || status=1
fi
[ $status = 0 ] && echo "rattle engine run: ALL OK" || echo "rattle engine run: FAILED"
exit $status
