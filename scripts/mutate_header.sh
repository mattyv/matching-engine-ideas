#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Mutation-tests include/lob/rt/engine.hpp (and rt/node.hpp, rt/stats.hpp, via mull.yml) with Mull: builds the fuzz test in FuzzTest's
# unit-test mode with Mull's Clang plugin and ASan+UBSan (so a mutant that only reads out of
# bounds is killed, not survived), then runs mull-runner (mull.yml limits mutants to
# the header). Report: results/header_check/mull/.
# Runs natively on the compact cores (CPUs 4-11,16-23):  scripts/mutate_header.sh [minimum_timeout_ms]
# Memory: LOB_BUILD_JOBS (compiles at once) and LOB_MULL_WORKERS (parallel mutant runs) are capped; see below.
# Toolchain: Clang 22 and Mull 22 (the plugin must match Clang's major version), with GCC 16.2's
# libstdc++; named in toolchain.mk. The build directory is named after the exact compilers, and the
# downloaded FuzzTest sources (build/deps-src, shared with test_header.sh) are sources only.
set -euo pipefail
cd "$(dirname "$0")/.."
CORES=${CORES:-4-11,16-23}
if [ -z "${LOB_PINNED:-}" ]; then LOB_PINNED=1 exec taskset -c "$CORES" "$0" "$@"; fi
MIN_TIMEOUT_MS=${1:-5000}
# MULL_OUT picks the report directory; LOB_EXTRA_FLAGS adds compiler flags, for example
# LOB_EXTRA_FLAGS=-DLOB_RT_FORCE_AVX2 MULL_OUT=results/header_check/mull_avx2 scripts/mutate_header.sh
OUT=${MULL_OUT:-results/header_check/mull}
. scripts/toolchain.sh  # GXX, CLANGXX, MULL_RUNNER, MULL_PLUGIN, ... (stops here if GCC 16.2 is missing)
require_clang "$MULL_RUNNER"
[ -e "$MULL_PLUGIN" ] || { echo "error: Mull plugin $MULL_PLUGIN not found (install mull-$LLVM_VER)" >&2; exit 2; }
BUILD=build/mutate_header-$CLANG_TAG
mkdir -p "$OUT"

# Memory cap. On 15 Dec 2026 a parallel build of this test ran the laptop out of memory: ninja
# started one Clang compile per CPU plus two, and each compile of the FuzzTest sources (here with
# the Mull plugin and ASan+UBSan) takes a lot. So both phases are capped, as in test_header.sh:
#   LOB_BUILD_JOBS    compiles at once in the build (default 4: only this one build runs).
#   LOB_MULL_WORKERS  copies of the test binary that mull-runner runs at once, one mutant each
#                     (default 12). One run of the binary peaked at 830 MB resident
#                     (measured 16 Dec 2026 with /usr/bin/time -v, see docs/decisions.md), so
#                     12 workers need about 10 GB, under the 16 GB this machine
#                     can spare. Raise it only if workers x peak stays under that.
# A sampler writes the lowest MemAvailable seen (in MB) to $OUT/memavailable_min_mb.txt. It only
# records: it kills nothing.
BUILD_JOBS=${LOB_BUILD_JOBS:-4}
MULL_WORKERS=${LOB_MULL_WORKERS:-12}
start_memory_sampler "$OUT/memavailable_min_mb.txt"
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
   cmake --build "$BUILD" --target rt_engine_fuzz_test -- -j "$BUILD_JOBS" >> "$OUT/cmake.log" 2>&1; then
  pass "build"
else
  fail "build (see $OUT/cmake.log)"
fi

BIN="$BUILD/rt_engine_fuzz_test"
if [ -x "$BIN" ]; then
  if "$MULL_RUNNER" --timeout 60000 --minimum-timeout "$MIN_TIMEOUT_MS" --workers "$MULL_WORKERS" \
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
