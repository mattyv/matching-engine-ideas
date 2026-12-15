#!/usr/bin/env bash
# Mutation-tests include/lob/rt16/engine.hpp (and rt16/node.hpp, rt16/stats.hpp, via mull.yml) with Mull: builds the fuzz test in FuzzTest's
# unit-test mode with Mull's Clang plugin and ASan+UBSan (so a mutant that only reads out of
# bounds is killed, not survived), then runs mull-runner (mull.yml limits mutants to
# the header). Report: results/header_check/mull/.
# Runs natively on the compact cores (CPUs 4-11,16-23):  scripts/mutate_header.sh [minimum_timeout_ms]
set -euo pipefail
cd "$(dirname "$0")/.."
CORES=${CORES:-4-11,16-23}
if [ -z "${LOB_PINNED:-}" ]; then LOB_PINNED=1 exec taskset -c "$CORES" "$0" "$@"; fi
MIN_TIMEOUT_MS=${1:-5000}
# MULL_OUT picks the report directory; LOB_EXTRA_FLAGS adds compiler flags, for example
# LOB_EXTRA_FLAGS=-DLOB_RT16_FORCE_AVX2 MULL_OUT=results/header_check/mull_avx2 scripts/mutate_header.sh
OUT=${MULL_OUT:-results/header_check/mull}
BUILD=build/mutate_header
mkdir -p "$OUT"
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

MULL_LLVM_VERSION=19  # the installed Mull plugin is mull-19; Clang must match it
GXX=${GXX:-g++-16}
PLUGIN=/usr/lib/mull-ir-frontend-$MULL_LLVM_VERSION
# Point Clang at GCC 16's libstdc++ (the system default g++ is older).
CLANG_GCC="--gcc-install-dir=$(dirname "$($GXX -print-libgcc-file-name)") ${LOB_EXTRA_FLAGS:-}"
DEPS_CACHE="$PWD/build/test_header/_deps"  # shared FetchContent checkout with test_header.sh

rm -rf "$BUILD"
if CC=clang-$MULL_LLVM_VERSION CXX=clang++-$MULL_LLVM_VERSION cmake -S . -B "$BUILD" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="$CLANG_GCC" \
      -DLOB_MULL_PLUGIN="$PLUGIN" -DLOB_SANITIZE=on -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" \
      > "$OUT/cmake.log" 2>&1 &&
   cmake --build "$BUILD" --target rt16_engine_fuzz_test >> "$OUT/cmake.log" 2>&1; then
  pass "build"
else
  fail "build (see $OUT/cmake.log)"
fi

BIN="$BUILD/rt16_engine_fuzz_test"
if [ -x "$BIN" ]; then
  if mull-runner-$MULL_LLVM_VERSION --timeout 60000 --minimum-timeout "$MIN_TIMEOUT_MS" --workers "$(nproc)" \
       --report-dir "$OUT" --reporters IDE --reporters SQLite --ide-reporter-show-killed \
       "$BIN" > "$OUT/mull_runner.txt" 2> "$OUT/mull_runner.err"; then
    pass "mutation run (see $OUT/mull_runner.txt and the SQLite report in $OUT/)"
  else
    fail "mutation run -- surviving mutant(s) or a runner error (see $OUT/mull_runner.txt, $OUT/mull_runner.err)"
  fi
else
  fail "mutation run (no binary)"
fi

exit $FAIL
