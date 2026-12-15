#!/usr/bin/env bash
# Tests include/lob/rt16/engine.hpp (and the rt16/node.hpp and rt16/stats.hpp it includes):
#   1. FuzzTest fuzzing mode (Clang, ASan+UBSan, asserts on) -- every FUZZ_TEST in
#      tests/rt16_engine_fuzz.cpp, each for $1 seconds, plus bench/rt16_engine_check.cpp under the
#      same sanitizers.
#   2. A release build with asserts off (-DNDEBUG, -Werror) of the header-only TU and the check
#      program -- unchanged from before FuzzTest, still g++-16.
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
# Toolchain: LLVM 19 (matches mull-19 in scripts/mutate_header.sh) and g++-16; override with
# LLVM_VER= / GXX=. Logs: out/test_header/ (cov_normal/, cov_avx2/ for step 3). Exits non-zero if any PASS/FAIL step fails.
set -uo pipefail
cd "$(dirname "$0")/.."
CORES=${CORES:-4-11,16-23}
if [ -z "${LOB_PINNED:-}" ]; then LOB_PINNED=1 exec taskset -c "$CORES" "$0" "$@"; fi
LLVM_VER=${LLVM_VER:-19}
GXX=${GXX:-g++-16}
CLANGXX=clang++-$LLVM_VER
export CC=clang-$LLVM_VER CXX=$CLANGXX
SECONDS_PER_TEST=${1:-5}
OUT=out/test_header
BUILD=build/test_header
mkdir -p "$OUT"
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

# LOB_EXTRA_FLAGS adds compiler flags to every build here, e.g.
# LOB_EXTRA_FLAGS=-DLOB_RT16_FORCE_AVX2 scripts/test_header.sh 5   (tests the AVX2 node operations).
EXTRA_FLAGS=${LOB_EXTRA_FLAGS:-}
COMMON="-march=native -std=c++26 -Iinclude -Wall -Wextra $EXTRA_FLAGS"
# Point Clang at GCC 16's libstdc++ (the system default g++ is older).
CLANG_GCC="--gcc-install-dir=$(dirname "$($GXX -print-libgcc-file-name)") $EXTRA_FLAGS"
DEPS_CACHE="$PWD/$BUILD/_deps"  # shared FetchContent checkout between steps 1 and 3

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
configure_build() {  # configure_build BUILD_DIR LOG CMAKE_ARGUMENT...
  local dir=$1 log=$2 name overrides=() have_sources=1
  shift 2
  for name in $DEP_NAMES; do
    [ -d "$DEPS_CACHE/$name-src" ] || have_sources=0
  done
  if [ "$have_sources" = 1 ]; then
    for name in $DEP_NAMES; do
      overrides+=("-DFETCHCONTENT_SOURCE_DIR_$(echo "$name" | tr a-z A-Z)=$DEPS_CACHE/$name-src")
    done
    overrides+=("-DFETCHCONTENT_BASE_DIR=$PWD/$dir/_deps")
  else
    overrides+=("-DFETCHCONTENT_BASE_DIR=$DEPS_CACHE")  # first run: download the sources
  fi
  cmake -S . -B "$dir" -G Ninja "$@" "${overrides[@]}" > "$log" 2>&1
}

# ---------------------------------------------------------------------------- the jobs
job_build_fuzz() {
  if cmake --build "$BUILD/fuzz" --target rt16_engine_fuzz_test >> "$OUT/cmake_fuzz.log" 2>&1; then
    pass "step 1 build"
  else
    fail "step 1 build (see $OUT/cmake_fuzz.log)"
  fi
}

job_sanitizer_check() {
  local sanitizer_flags="-O1 -g $COMMON -fsanitize=address,undefined -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS"
  if $CLANGXX $CLANG_GCC $sanitizer_flags bench/rt16_engine_check.cpp -o "$OUT/check_san" 2> "$OUT/build_check_san.log"; then
    pass "step 1 check program build"
  else
    fail "step 1 check program build (see $OUT/build_check_san.log)"
  fi
  if [ -x "$OUT/check_san" ] && "$OUT/check_san" > "$OUT/check_san.txt" 2> "$OUT/check_san.err"; then
    pass "step 1 check program run"
  else
    fail "step 1 check program run (see $OUT/check_san.txt, $OUT/check_san.err)"
  fi
  # The classic engine has the same contracts and no other build runs them (the Makefile checks
  # are NDEBUG), so run its check here too, with contracts on.
  if $CLANGXX $CLANG_GCC $sanitizer_flags bench/classic_engine_check.cpp -o "$OUT/classic_san" 2> "$OUT/build_classic_san.log"; then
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
  local release_flags="-O2 $COMMON -DNDEBUG"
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
  if cmake --build "$BUILD/cov_$mode" --target rt16_engine_fuzz_test >> "$OUT/cov_$mode/cmake.log" 2>&1; then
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
  if ! llvm-profdata-$LLVM_VER merge -sparse "$mode_out/unit.profraw" "$mode_out/fuzz.profraw" -o "$mode_out/fuzz.profdata" 2> "$mode_out/llvm_profdata.log"; then
    fail "step 3 llvm-profdata merge ($mode) (see $mode_out/llvm_profdata.log)"
    return
  fi
  # llvm-cov's source-based coverage already merges every template instantiation back onto one
  # count per source line, so there is no separate dedupe pass to keep.
  for header in $COV_HEADERS; do
    header_flat=${header//\//_}  # rt16/engine -> rt16_engine, for file names
    if ! llvm-cov-$LLVM_VER show "$bin" -instr-profile="$mode_out/fuzz.profdata" "include/lob/$header.hpp" \
        > "$mode_out/$header_flat.hpp.cov.txt" 2> "$mode_out/llvm_cov_$header_flat.log"; then
      fail "step 3 llvm-cov show $header ($mode) (see $mode_out/llvm_cov_$header_flat.log)"
    fi
  done
}

# ============================================================================== configure
rm -rf "${OUT:?}"/cov_* "${OUT:?}"/*.profraw "${OUT:?}"/*.profdata "${OUT:?}"/job_*.txt
CONFIGURED_FUZZ=0
if [ -z "$ONLY_COVERAGE" ]; then
  rm -rf "${BUILD:?}/fuzz"
  if configure_build "$BUILD/fuzz" "$OUT/cmake_fuzz.log" \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFUZZTEST_FUZZING_MODE=on -DLOB_SANITIZE=on -DCMAKE_CXX_FLAGS="$CLANG_GCC"; then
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
        -DCMAKE_EXE_LINKER_FLAGS="-fprofile-instr-generate"; then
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
