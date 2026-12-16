#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Mutation-tests include/lob/rt16/engine.hpp (and rt16/node.hpp, rt16/stats.hpp, via mull.yml) with Mull: builds the fuzz test in FuzzTest's
# unit-test mode with Mull's Clang plugin and ASan+UBSan (so a mutant that only reads out of
# bounds is killed, not survived), then runs mull-runner (mull.yml limits mutants to
# the header). Report: results/header_check/mull/.
# Runs natively on the compact cores (CPUs 4-11,16-23):  scripts/mutate_header.sh [minimum_timeout_ms]
# Toolchain: Clang 22 and Mull 22 (the plugin must match Clang's major version), with GCC 16.2's
# libstdc++; named in toolchain.mk. The build directory is named after the exact compilers, and the
# downloaded FuzzTest sources (build/deps-src, shared with test_header.sh) are sources only.
set -euo pipefail
cd "$(dirname "$0")/.."
CORES=${CORES:-4-11,16-23}
if [ -z "${LOB_PINNED:-}" ]; then LOB_PINNED=1 exec taskset -c "$CORES" "$0" "$@"; fi
MIN_TIMEOUT_MS=${1:-5000}
# MULL_OUT picks the report directory; LOB_EXTRA_FLAGS adds compiler flags, for example
# LOB_EXTRA_FLAGS=-DLOB_RT16_FORCE_AVX2 MULL_OUT=results/header_check/mull_avx2 scripts/mutate_header.sh
OUT=${MULL_OUT:-results/header_check/mull}
. scripts/toolchain.sh  # GXX, CLANGXX, MULL_RUNNER, MULL_PLUGIN, ... (stops here if GCC 16.2 is missing)
require_clang "$MULL_RUNNER"
[ -e "$MULL_PLUGIN" ] || { echo "error: Mull plugin $MULL_PLUGIN not found (install mull-$LLVM_VER)" >&2; exit 2; }
BUILD=build/mutate_header-$CLANG_TAG
mkdir -p "$OUT"
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

# Point Clang at GCC 16.2's libstdc++ and run path (no libc++ is installed).
CLANG_GCC="--gcc-install-dir=$GCC_INSTALL_DIR ${LOB_EXTRA_FLAGS:-}"
DEPS_CACHE="$PWD/build/deps-src"  # downloaded sources shared with test_header.sh (run it first if empty)
[ -d "$DEPS_CACHE/fuzztest-src" ] || { echo "error: $DEPS_CACHE has no sources: run scripts/test_header.sh once first" >&2; exit 2; }
[ "$(cat "$DEPS_CACHE/.pins" 2> /dev/null)" = "$(grep -E 'GIT_REPOSITORY|GIT_TAG|PATCH_COMMAND' CMakeLists.txt)" ] || { echo "error: $DEPS_CACHE was fetched for other pinned versions than CMakeLists.txt names: run scripts/test_header.sh once first" >&2; exit 2; }
DEP_OVERRIDES=()
for dep in abseil-cpp antlr_cpp fuzztest googletest re2; do
  DEP_OVERRIDES+=("-DFETCHCONTENT_SOURCE_DIR_$(echo "$dep" | tr a-z A-Z)=$DEPS_CACHE/$dep-src")
done

rm -rf "${BUILD:?}"
if CC=$CLANG CXX=$CLANGXX cmake -S . -B "$BUILD" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="$CLANG_GCC" -DCMAKE_EXE_LINKER_FLAGS="-Wl,-rpath,$GCC_LIBDIR" \
      -DLOB_MULL_PLUGIN="$MULL_PLUGIN" -DLOB_SANITIZE=on -DFETCHCONTENT_BASE_DIR="$PWD/$BUILD/_deps" "${DEP_OVERRIDES[@]}" \
      > "$OUT/cmake.log" 2>&1 &&
   cmake --build "$BUILD" --target rt16_engine_fuzz_test >> "$OUT/cmake.log" 2>&1; then
  pass "build"
else
  fail "build (see $OUT/cmake.log)"
fi

BIN="$BUILD/rt16_engine_fuzz_test"
if [ -x "$BIN" ]; then
  if "$MULL_RUNNER" --timeout 60000 --minimum-timeout "$MIN_TIMEOUT_MS" --workers "$(nproc)" \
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
