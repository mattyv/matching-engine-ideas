#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Tests include/lob/rt16/engine.hpp (and the rt16/node.hpp and rt16/stats.hpp it includes):
#   1. The directed tests (once, in unit-test mode) and FuzzTest fuzzing mode (Clang, ASan+UBSan, asserts on) -- every FUZZ_TEST in
#      tests/rt16_fuzz_*.cpp (one test binary, built from several files in parallel), each for $1 seconds, plus bench/rt16_engine_check.cpp under the
#      same sanitizers.
#   2. A release build with asserts off (-DNDEBUG, -Werror) of the header-only TU and the check
#      program, built by GCC 16.2 (toolchain.mk).
#   3. Coverage of the headers (rt16/engine, rt16/node, rt16/stats, common/request, common/ticket_table,
#      common/price_ladder) under Clang source-based coverage (llvm-cov): the fuzz tests in fuzzing mode
#      plus the plain directed tests, run twice, normal and with -DLOB_RT16_FORCE_AVX2, because the
#      node operations have an AVX-512 and an AVX2 version. A line counts as covered if either run
#      executed it. The record (never-executed lines per header, totals) is written to
#      results/header_check/coverage/ and the step FAILS for any never-executed line that is not
#      listed in results/header_check/coverage/accepted.md (matched by source text). See
#      scripts/coverage_gate.py.
# Runs natively on this machine, on the compact cores only (CPUs 4-11,16-23) so it never disturbs
# timing on the Zen 5 cores:  scripts/test_header.sh [seconds_per_test]
# Independent steps run at the same time (see "running in parallel" below): phase 1 builds the
# fuzz binary and both coverage binaries while the sanitizer check and the release step run; phase 2
# is the 16-process fuzz run on its own; phase 3 runs the two coverage modes together, then the gate.
# Toolchain: Clang and LLVM 22 (matches mull-22 in scripts/mutate_header.sh) with GCC 16.2's libstdc++,
# and GCC 16.2 for the release step; named in toolchain.mk (override as it describes, or GXX=). Every
# binary comes entirely from one compiler: the build directory is named after the Clang and GCC that
# fill it, and the downloaded FuzzTest sources are shared but nothing compiled is. Logs: out/test_header/ (cov_normal/, cov_avx2/ for step 3). Exits non-zero if any PASS/FAIL step fails.
set -uo pipefail
cd "$(dirname "$0")/.."
CORES=${CORES:-4-11,16-23}
if [ -z "${LOB_PINNED:-}" ]; then LOB_PINNED=1 exec taskset -c "$CORES" "$0" "$@"; fi
. scripts/toolchain.sh  # GXX, CLANGXX, LLVM_VER, LLVM_COV, ... (stops here if GCC 16.2 is missing)
require_clang          # also sets CLANG_TAG
export CC=$CLANG CXX=$CLANGXX
SECONDS_PER_TEST=${1:-5}
OUT=out/test_header
BUILD=build/test_header-$CLANG_TAG
mkdir -p "$OUT"

# Memory cap. Each Clang compile of the FuzzTest sources takes a lot of memory. Phase 1 runs three
# ninja builds at once (the fuzz build and the two coverage builds), plus one sanitizer compile
# and one release compile, so ninja gets BUILD_JOBS compiles each (default 1, instead of one per
# CPU plus two): at most 3 x BUILD_JOBS + 2 = 5 compiles at a time. Raise LOB_BUILD_JOBS only if
# 3 x jobs + 2 stays within what the machine can hold. A sampler writes the lowest MemAvailable
# seen (in MB) to $OUT/memavailable_min_mb.txt. It only records: it kills nothing.
BUILD_JOBS=${LOB_BUILD_JOBS:-1}
(
  lowest=
  while sleep 2; do
    available=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
    if [ -z "$lowest" ] || [ "$available" -lt "$lowest" ]; then
      lowest=$available
      echo "$lowest" > "$OUT/memavailable_min_mb.txt"
    fi
  done
) &
MEM_SAMPLER=$!
trap 'kill $MEM_SAMPLER 2>/dev/null' EXIT
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

# LOB_EXTRA_FLAGS adds compiler flags to every build here, e.g.
# LOB_EXTRA_FLAGS=-DLOB_RT16_FORCE_AVX2 scripts/test_header.sh 5   (tests the AVX2 node operations).
EXTRA_FLAGS=${LOB_EXTRA_FLAGS:-}
COMMON="-march=native -std=c++26 -Iinclude -Wall -Wextra $EXTRA_FLAGS"
# Point Clang at GCC 16.2's libstdc++ and run path (no libc++ is installed).
CLANG_GCC="--gcc-install-dir=$GCC_INSTALL_DIR $EXTRA_FLAGS"
LINK_RPATH="-Wl,-rpath,$GCC_LIBDIR"  # linking only: the binaries run on GCC 16.2's libstdc++
# The downloaded FuzzTest, Abseil, GoogleTest and RE2 sources, shared by every build here and by
# scripts/mutate_header.sh. Sources only: nothing compiled is kept in it, so a build by another
# compiler can never pick up objects from this one (see fetch_sources).
DEPS_CACHE="$PWD/build/deps-src"

# LOB_ONLY_COVERAGE=1 skips steps 1 and 2 (to iterate on tests and the accepted list).
ONLY_COVERAGE=
if [ "${LOB_ONLY_COVERAGE:-0}" = 1 ]; then ONLY_COVERAGE=1; fi  # "0" or unset: run everything

# ------------------------------------------------------------------- running in parallel
# Steps that do not depend on each other run at the same time, as background jobs. A job is a
# shell function run in a subshell: its PASS/FAIL lines go to $OUT/job_<name>.txt and its exit
# status is 1 if it printed a FAIL (a subshell cannot set FAIL in this shell). join_jobs waits for
# every job, prints their lines in the order the jobs were started, and sets FAIL here if any job
# failed or died without saying why. Nothing leaves the taskset mask: children inherit it.
JOB_NAMES=()
JOB_PIDS=()
start_job() {  # start_job NAME FUNCTION [ARGUMENT...]
  local name=$1
  shift
  ( FAIL=0; "$@"; exit "$FAIL" ) > "$OUT/job_$name.txt" 2>&1 &
  JOB_NAMES+=("$name")
  JOB_PIDS+=($!)
}
join_jobs() {
  local index status
  for index in "${!JOB_PIDS[@]}"; do
    wait "${JOB_PIDS[$index]}"
    status=$?
    cat "$OUT/job_${JOB_NAMES[$index]}.txt"
    if [ "$status" != 0 ]; then
      FAIL=1
      if ! grep -q '^FAIL' "$OUT/job_${JOB_NAMES[$index]}.txt"; then
        echo "FAIL: job ${JOB_NAMES[$index]} exited with status $status (see $OUT/job_${JOB_NAMES[$index]}.txt)"
      fi
    fi
  done
  JOB_NAMES=()
  JOB_PIDS=()
}

# The three CMake builds (fuzz, and the two coverage modes) are configured one after another,
# here, and only built at the same time. They share the downloaded sources of FuzzTest and its
# dependencies in $DEPS_CACHE (downloaded once, by the first configure that finds the cache empty),
# but each compiles them into its own build directory: FETCHCONTENT_SOURCE_DIR_<name> points at the
# shared source, FETCHCONTENT_BASE_DIR at the build's own directory, so no two ninja runs write the
# same files.
DEP_NAMES="abseil-cpp antlr_cpp fuzztest googletest re2"
# The pins are the lines of CMakeLists.txt that say what to download (repository, commit, patch).
# They are written next to the sources; if CMakeLists.txt changes them, the sources are fetched again.
pins() { grep -E 'GIT_REPOSITORY|GIT_TAG|PATCH_COMMAND' CMakeLists.txt; }
fetch_sources() {  # download the dependency sources once; leaves no build products behind
  local name have_sources=1
  for name in $DEP_NAMES; do
    [ -d "$DEPS_CACHE/$name-src" ] || have_sources=0
  done
  if [ "$have_sources" = 1 ] && [ "$(cat "$DEPS_CACHE/.pins" 2> /dev/null)" = "$(pins)" ]; then
    return 0
  fi
  [ "$have_sources" = 0 ] || echo "NOTE: the pinned dependency versions changed: fetching the sources again" >&2
  for name in $DEP_NAMES; do
    rm -rf "${DEPS_CACHE:?}/$name-src"
  done
  mkdir -p "$DEPS_CACHE" "$BUILD/fetch"
  cmake -S . -B "$BUILD/fetch" -G Ninja -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" > "$OUT/cmake_fetch.log" 2>&1 || return 1
  rm -rf "${BUILD:?}/fetch"
  for name in $DEP_NAMES; do  # the configure also made empty build and subbuild trees
    rm -rf "${DEPS_CACHE:?}/$name-build" "${DEPS_CACHE:?}/$name-subbuild"
  done
  pins > "$DEPS_CACHE/.pins"
}
configure_build() {  # configure_build BUILD_DIR LOG CMAKE_ARGUMENT...
  local dir=$1 log=$2 name overrides=()
  shift 2
  for name in $DEP_NAMES; do
    overrides+=("-DFETCHCONTENT_SOURCE_DIR_$(echo "$name" | tr a-z A-Z)=$DEPS_CACHE/$name-src")
  done
  overrides+=("-DFETCHCONTENT_BASE_DIR=$PWD/$dir/_deps")
  cmake -S . -B "$dir" -G Ninja "$@" "${overrides[@]}" > "$log" 2>&1
}

# ---------------------------------------------------------------------------- the jobs
job_build_fuzz() {
  if cmake --build "$BUILD/fuzz" --target rt16_engine_fuzz_test -- -j "$BUILD_JOBS" >> "$OUT/cmake_fuzz.log" 2>&1; then
    pass "step 1 build"
  else
    fail "step 1 build (see $OUT/cmake_fuzz.log)"
  fi
}

job_sanitizer_check() {
  local sanitizer_flags="-O1 -g $COMMON -fsanitize=address,undefined -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS"
  if $CLANGXX $CLANG_GCC $sanitizer_flags $LINK_RPATH bench/rt16_engine_check.cpp -o "$OUT/check_san" 2> "$OUT/build_check_san.log"; then
    pass "step 1 check program build"
  else
    fail "step 1 check program build (see $OUT/build_check_san.log)"
  fi
  if [ -x "$OUT/check_san" ] && "$OUT/check_san" > "$OUT/check_san.txt" 2> "$OUT/check_san.err"; then
    pass "step 1 check program run"
  else
    fail "step 1 check program run (see $OUT/check_san.txt, $OUT/check_san.err)"
  fi
  # The rt32 node-overflow scenarios break the level-total precondition on purpose (two orders of
  # 3,000,000,000 lots in one level), so they run only with contracts off: build the check with
  # -DNDEBUG and the sanitizers, and run just that scenario.
  if $CLANGXX $CLANG_GCC $sanitizer_flags -DNDEBUG $LINK_RPATH bench/rt16_engine_check.cpp -o "$OUT/check_san_ndebug" 2> "$OUT/build_check_san_ndebug.log"; then
    pass "step 1 rt32 overflow check build (sanitizers, NDEBUG)"
  else
    fail "step 1 rt32 overflow check build (see $OUT/build_check_san_ndebug.log)"
  fi
  if [ -x "$OUT/check_san_ndebug" ] && "$OUT/check_san_ndebug" rt32-overflow > "$OUT/check_san_ndebug.txt" 2> "$OUT/check_san_ndebug.err"; then
    pass "step 1 rt32 overflow check run (sanitizers, NDEBUG)"
  else
    fail "step 1 rt32 overflow check run (see $OUT/check_san_ndebug.txt, $OUT/check_san_ndebug.err)"
  fi
  # The classic engine has the same contracts and no other build runs them (the Makefile checks
  # are NDEBUG), so run its check here too, with contracts on.
  if $CLANGXX $CLANG_GCC $sanitizer_flags $LINK_RPATH bench/classic_engine_check.cpp -o "$OUT/classic_san" 2> "$OUT/build_classic_san.log"; then
    pass "step 1 classic check program build"
  else
    fail "step 1 classic check program build (see $OUT/build_classic_san.log)"
  fi
  if [ -x "$OUT/classic_san" ] && "$OUT/classic_san" > "$OUT/classic_san.txt" 2> "$OUT/classic_san.err"; then
    pass "step 1 classic check program run"
  else
    fail "step 1 classic check program run (see $OUT/classic_san.txt, $OUT/classic_san.err)"
  fi
}

job_release() {
  local release_flags="-O2 $COMMON -DNDEBUG -Wl,-rpath,$GCC_LIBDIR"
  if $GXX $release_flags bench/rt16_engine_check.cpp -o "$OUT/check_rel" 2> "$OUT/build_check_rel.log"; then
    pass "step 2 build"
  else
    fail "step 2 build (see $OUT/build_check_rel.log)"
  fi
  printf '#include "lob/rt16/engine.hpp"\n#include "lob/classic/engine.hpp"\n' > "$OUT/header_only.cpp"
  if $GXX $release_flags -Werror -c "$OUT/header_only.cpp" -o "$OUT/header_only.o" 2> "$OUT/build_header_only.log"; then
    pass "step 2 header-only TU -Werror"
  else
    fail "step 2 header-only TU -Werror (see $OUT/build_header_only.log)"
  fi
  if [ -x "$OUT/check_rel" ] && "$OUT/check_rel" > "$OUT/check_rel.txt" 2> "$OUT/check_rel.err"; then
    pass "step 2 check program"
  else
    fail "step 2 check program (see $OUT/check_rel.txt, $OUT/check_rel.err)"
  fi
}

# classic/engine.hpp is not here: the fuzz test does not run the classic engine (bench/classic_engine_check.cpp
# does, in step 1, but without coverage).
COV_HEADERS="rt16/engine rt16/node rt16/stats common/request common/ticket_table common/price_ladder common/contract common/book_contracts"
COV_RECORD=results/header_check/coverage
COV_MODES="normal avx2"

job_cov_build() {  # job_cov_build MODE
  local mode=$1
  if cmake --build "$BUILD/cov_$mode" --target rt16_engine_fuzz_test -- -j "$BUILD_JOBS" >> "$OUT/cov_$mode/cmake.log" 2>&1; then
    pass "step 3 build ($mode)"
  else
    fail "step 3 build ($mode) (see $OUT/cov_$mode/cmake.log)"
  fi
}

job_cov_run() {  # job_cov_run MODE: run the tests and write one llvm-cov report per header
  local mode=$1 mode_out="$OUT/cov_$1" bin="$BUILD/cov_$1/rt16_engine_fuzz_test" header header_flat
  [ -x "$bin" ] || { fail "step 3 run ($mode) (no binary)"; return; }
  # Fuzzing mode, so coverage is measured on a guided run: FuzzTest's short unit-test mode left
  # 95 header lines unexecuted.
  if LLVM_PROFILE_FILE="$mode_out/fuzz.profraw" "$bin" --fuzz_for="${SECONDS_PER_TEST}s" > "$mode_out/fuzz.txt" 2> "$mode_out/fuzz.err"; then
    pass "step 3 run ($mode)"
  else
    fail "step 3 run ($mode) (see $mode_out/fuzz.txt, $mode_out/fuzz.err)"
    return
  fi
  # --fuzz_for skips the plain TESTs (the directed ones): run those too and merge.
  LLVM_PROFILE_FILE="$mode_out/unit.profraw" "$bin" > "$mode_out/unit.txt" 2>&1 || fail "step 3 plain tests ($mode)"
  # A failed merge or report must fail the step: with no data the gate would otherwise see no lines
  # at all (the gate itself also refuses an empty report).
  if ! "$LLVM_PROFDATA" merge -sparse "$mode_out/unit.profraw" "$mode_out/fuzz.profraw" -o "$mode_out/fuzz.profdata" 2> "$mode_out/llvm_profdata.log"; then
    fail "step 3 llvm-profdata merge ($mode) (see $mode_out/llvm_profdata.log)"
    return
  fi
  # llvm-cov's source-based coverage already merges every template instantiation back onto one
  # count per source line, so there is no separate dedupe pass to keep.
  for header in $COV_HEADERS; do
    header_flat=${header//\//_}  # rt16/engine -> rt16_engine, for file names
    if ! "$LLVM_COV" show "$bin" -instr-profile="$mode_out/fuzz.profdata" "include/lob/$header.hpp" \
        > "$mode_out/$header_flat.hpp.cov.txt" 2> "$mode_out/llvm_cov_$header_flat.log"; then
      fail "step 3 llvm-cov show $header ($mode) (see $mode_out/llvm_cov_$header_flat.log)"
    fi
  done
}

# ============================================================================== configure
rm -rf "${OUT:?}"/cov_* "${OUT:?}"/*.profraw "${OUT:?}"/*.profdata "${OUT:?}"/job_*.txt
if ! fetch_sources; then
  fail "fetching the dependency sources (see $OUT/cmake_fetch.log)"
fi
CONFIGURED_FUZZ=0
if [ -z "$ONLY_COVERAGE" ]; then
  rm -rf "${BUILD:?}/fuzz"
  if configure_build "$BUILD/fuzz" "$OUT/cmake_fuzz.log" \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFUZZTEST_FUZZING_MODE=on -DLOB_SANITIZE=on -DCMAKE_CXX_FLAGS="$CLANG_GCC" \
        -DCMAKE_EXE_LINKER_FLAGS="$LINK_RPATH"; then
    CONFIGURED_FUZZ=1
  else
    fail "step 1 configure (see $OUT/cmake_fuzz.log)"
  fi
fi
CONFIGURED_COV=""
for MODE in $COV_MODES; do
  if [ "$MODE" = avx2 ]; then MODE_FLAGS="-DLOB_RT16_FORCE_AVX2"; else MODE_FLAGS=""; fi
  mkdir -p "$OUT/cov_$MODE"
  if configure_build "$BUILD/cov_$MODE" "$OUT/cov_$MODE/cmake.log" -DCMAKE_BUILD_TYPE=Debug \
        -DFUZZTEST_FUZZING_MODE=on \
        -DCMAKE_CXX_FLAGS="$CLANG_GCC $MODE_FLAGS -fprofile-instr-generate -fcoverage-mapping" \
        -DCMAKE_EXE_LINKER_FLAGS="-fprofile-instr-generate $LINK_RPATH"; then
    CONFIGURED_COV="$CONFIGURED_COV $MODE"
  else
    fail "step 3 configure ($MODE) (see $OUT/cov_$MODE/cmake.log)"
  fi
done

# ============================================================== phase 1: everything that builds
# The three CMake builds are single big translation units plus the dependencies, so they leave
# most cores idle; the sanitizer check and the release step fit alongside.
if [ "$CONFIGURED_FUZZ" = 1 ]; then
  start_job fuzz_build job_build_fuzz
fi
if [ -z "$ONLY_COVERAGE" ]; then
  start_job sanitizer_check job_sanitizer_check
  start_job release job_release
fi
for MODE in $CONFIGURED_COV; do
  start_job "cov_build_$MODE" job_cov_build "$MODE"
done
join_jobs

# ====================================== phase 2: the fuzz run, alone, so its seconds are not shared
FUZZ_BIN="$BUILD/fuzz/rt16_engine_fuzz_test"
if [ -z "$ONLY_COVERAGE" ]; then
  if [ -x "$FUZZ_BIN" ]; then
    # --fuzz_for runs only the FUZZ_TESTs, so the directed tests (TEST) would never run under
    # ASan/UBSan: run this binary once without it, which runs all of them.
    if "$FUZZ_BIN" > "$OUT/directed_san.txt" 2> "$OUT/directed_san.err"; then
      pass "step 1 directed tests under ASan/UBSan ($(grep -c '^\[       OK \]' "$OUT/directed_san.txt") passed)"
    else
      fail "step 1 directed tests under ASan/UBSan (see $OUT/directed_san.txt, $OUT/directed_san.err)"
    fi
    NPROC=$(nproc)  # nproc honours the taskset mask: 16 compact CPUs
    # --fuzz_for=Ts runs every FUZZ_TEST in the binary for T seconds each, in
    # fuzzing mode; NPROC parallel copies spread that across cores (no explicit per-process seed
    # flag is documented, so this relies on FuzzTest seeding each process differently by default).
    if seq 1 "$NPROC" | xargs -P "$NPROC" -I{} sh -c \
        "$FUZZ_BIN --fuzz_for=${SECONDS_PER_TEST}s > $OUT/fuzz_{}.txt 2> $OUT/fuzz_{}.err"; then
      pass "step 1 fuzz ($NPROC parallel processes x ${SECONDS_PER_TEST}s per test x the FUZZ_TESTs in the binary)"
    else
      fail "step 1 fuzz (see $OUT/fuzz_*.err)"
    fi
  else
    fail "step 1 fuzz (no binary)"
  fi
fi

# ============================================================== phase 3: coverage, both modes
# The node operations exist in two versions and one binary runs only one: a normal build (AVX-512
# where the CPU build has it) and a build with -DLOB_RT16_FORCE_AVX2. Each gets the same fuzz and
# plain-test run, and one llvm-cov report per header; the two modes run at the same time.
# scripts/coverage_gate.py then merges them (a line is covered if either run executed it), writes
# the record in results/header_check/coverage/ (uncovered_<header>.txt and summary.txt, tracked)
# and fails the step for any never-executed line that is not listed in
# results/header_check/coverage/accepted.md. The two reports are merged by source line, not as one
# llvm-cov profile, because the two binaries have different functions in them.
for MODE in $CONFIGURED_COV; do
  start_job "cov_run_$MODE" job_cov_run "$MODE"
done
join_jobs
COV_MODE_DIRS=""
for MODE in $COV_MODES; do
  COV_MODE_DIRS="$COV_MODE_DIRS $OUT/cov_$MODE"
done
# The gate reads every mode: a mode that did not produce its reports makes it fail (it refuses
# missing input), so it runs whatever happened before.
COV_LIST=$(echo $COV_HEADERS | tr ' ' ',')
if python3 -I scripts/coverage_gate.py "$COV_RECORD" "$COV_RECORD/accepted.md" "$COV_LIST" $COV_MODE_DIRS \
      > "$OUT/coverage_gate.txt" 2>&1; then
  pass "step 3 coverage gate (record in $COV_RECORD, see $COV_RECORD/summary.txt)"
else
  cat "$OUT/coverage_gate.txt"
  fail "step 3 coverage gate: never-executed lines not accepted, or input missing (see above and $COV_RECORD/accepted.md)"
fi
grep NOTE "$OUT/coverage_gate.txt" || true

exit $FAIL
