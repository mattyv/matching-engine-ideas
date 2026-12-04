#!/usr/bin/env bash
# Mutation-tests include/lob/rt16_engine.hpp with Mull: builds the fuzz test in FuzzTest's
# unit-test mode with Mull's Clang plugin, then runs mull-runner (mull.yml limits mutants to
# the header). Report: results/header_check/mull/.
#   scripts/x86.sh 'scripts/mutate_header.sh [minimum_timeout_ms]'
set -euo pipefail
MIN_TIMEOUT_MS=${1:-5000}
OUT=results/header_check/mull
BUILD=build/mutate_header
mkdir -p "$OUT"
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

MULL_LLVM_VERSION=19  # scripts/Dockerfile.clang pins mull-19 to match its plain `clang`
PLUGIN=/usr/lib/mull-ir-frontend-$MULL_LLVM_VERSION
# Debian's Clang defaults to the distro's older libstdc++; point it at the container's GCC 16 one.
CLANG_GCC="--gcc-install-dir=$(dirname "$(g++ -print-libgcc-file-name)")"
DEPS_CACHE="$PWD/build/test_header/_deps"  # shared FetchContent checkout with test_header.sh

rm -rf "$BUILD"
if CC=clang CXX=clang++ cmake -S . -B "$BUILD" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="$CLANG_GCC" \
      -DLOB_MULL_PLUGIN="$PLUGIN" -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" \
      > "$OUT/cmake.log" 2>&1 &&
   cmake --build "$BUILD" --target rt16_engine_fuzz_test >> "$OUT/cmake.log" 2>&1; then
  pass "build"
else
  fail "build (see $OUT/cmake.log)"
fi

BIN="$BUILD/rt16_engine_fuzz_test"
if [ -x "$BIN" ]; then
  if mull-runner --timeout 60000 --minimum-timeout "$MIN_TIMEOUT_MS" --workers "$(nproc)" \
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
