#!/usr/bin/env bash
# Tests include/lob/rt16/engine.hpp (and the rt16/node.hpp and rt16/stats.hpp it includes):
#   1. FuzzTest fuzzing mode (Clang, ASan+UBSan, asserts on) -- all 9 FUZZ_TESTs in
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
if [ "${LOB_ONLY_COVERAGE:-}" != 1 ]; then
# --------------------------------------------- step 1: FuzzTest, Clang, ASan+UBSan, asserts on
rm -rf "$BUILD/fuzz"
if cmake -S . -B "$BUILD/fuzz" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFUZZTEST_FUZZING_MODE=on -DLOB_SANITIZE=on -DCMAKE_CXX_FLAGS="$CLANG_GCC" \
      -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" > "$OUT/cmake_fuzz.log" 2>&1 &&
   cmake --build "$BUILD/fuzz" --target rt16_engine_fuzz_test >> "$OUT/cmake_fuzz.log" 2>&1; then
  pass "step 1 build"
else
  fail "step 1 build (see $OUT/cmake_fuzz.log)"
fi

SAN="-O1 -g $COMMON -fsanitize=address,undefined -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS"
if $CLANGXX $CLANG_GCC $SAN bench/rt16_engine_check.cpp -o "$OUT/check_san" 2> "$OUT/build_check_san.log"; then
  pass "step 1 check program build"
else
  fail "step 1 check program build (see $OUT/build_check_san.log)"
fi
if [ -x "$OUT/check_san" ] && "$OUT/check_san" > "$OUT/check_san.txt" 2> "$OUT/check_san.err"; then
  pass "step 1 check program run"
else
  fail "step 1 check program run (see $OUT/check_san.txt, $OUT/check_san.err)"
fi

FUZZ_BIN="$BUILD/fuzz/rt16_engine_fuzz_test"
if [ -x "$FUZZ_BIN" ]; then
  NPROC=$(nproc)  # nproc honours the taskset mask: 16 compact CPUs
  # --fuzz_for=Ts runs every FUZZ_TEST in the binary (all 9 configs) for T seconds each, in
  # fuzzing mode; NPROC parallel copies spread that across cores (no explicit per-process seed
  # flag is documented, so this relies on FuzzTest seeding each process differently by default).
  if seq 1 "$NPROC" | xargs -P "$NPROC" -I{} sh -c \
      "$FUZZ_BIN --fuzz_for=${SECONDS_PER_TEST}s > $OUT/fuzz_{}.txt 2> $OUT/fuzz_{}.err"; then
    pass "step 1 fuzz ($NPROC parallel processes x ${SECONDS_PER_TEST}s per test x 9 configs)"
  else
    fail "step 1 fuzz (see $OUT/fuzz_*.err)"
  fi
else
  fail "step 1 fuzz (no binary)"
fi

# -------------------------------------------------------------- step 2: release, asserts off
REL="-O2 $COMMON -DNDEBUG"
if $GXX $REL bench/rt16_engine_check.cpp -o "$OUT/check_rel" 2> "$OUT/build_check_rel.log"; then
  pass "step 2 build"
else
  fail "step 2 build (see $OUT/build_check_rel.log)"
fi
echo '#include "lob/rt16/engine.hpp"' > "$OUT/header_only.cpp"
if $GXX $REL -Werror -c "$OUT/header_only.cpp" -o "$OUT/header_only.o" 2> "$OUT/build_header_only.log"; then
  pass "step 2 header-only TU -Werror"
else
  fail "step 2 header-only TU -Werror (see $OUT/build_header_only.log)"
fi
if [ -x "$OUT/check_rel" ] && "$OUT/check_rel" > "$OUT/check_rel.txt" 2> "$OUT/check_rel.err"; then
  pass "step 2 check program"
else
  fail "step 2 check program (see $OUT/check_rel.txt, $OUT/check_rel.err)"
fi

fi

# ----------------------------------------------------------------------------- step 3: coverage
# Run twice, because the node operations exist in two versions and one binary runs only one: a
# normal build (AVX-512 where the CPU build has it) and a build with -DLOB_RT16_FORCE_AVX2. Each
# gets the same fuzz and plain-test run, and one llvm-cov report per header. scripts/coverage_gate.py
# then merges them (a line is covered if either run executed it), writes the record in
# results/header_check/coverage/ (uncovered_<header>.txt and summary.txt, tracked) and fails the
# step for any never-executed line that is not listed in results/header_check/coverage/accepted.md.
# The two reports are merged by source line, not as one llvm-cov profile, because the two binaries
# have different functions in them.
COV_HEADERS="rt16/engine rt16/node rt16/stats common/request common/ticket_table common/price_ladder"
COV_RECORD=results/header_check/coverage
rm -rf "$OUT"/cov_* "$OUT"/*.profraw "$OUT"/*.profdata
COV_MODE_DIRS=""
COV_OK=1
for MODE in normal avx2; do
  if [ "$MODE" = avx2 ]; then MODE_FLAGS="-DLOB_RT16_FORCE_AVX2"; else MODE_FLAGS=""; fi
  MODE_OUT="$OUT/cov_$MODE"
  mkdir -p "$MODE_OUT"
  if cmake -S . -B "$BUILD/cov_$MODE" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DFUZZTEST_FUZZING_MODE=on \
        -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" \
        -DCMAKE_CXX_FLAGS="$CLANG_GCC $MODE_FLAGS -fprofile-instr-generate -fcoverage-mapping" \
        -DCMAKE_EXE_LINKER_FLAGS="-fprofile-instr-generate" \
        > "$MODE_OUT/cmake.log" 2>&1 &&
     cmake --build "$BUILD/cov_$MODE" --target rt16_engine_fuzz_test >> "$MODE_OUT/cmake.log" 2>&1; then
    pass "step 3 build ($MODE)"
    COV_BIN="$BUILD/cov_$MODE/rt16_engine_fuzz_test"
    # Fuzzing mode, so coverage is measured on a guided run: FuzzTest's short unit-test mode left
    # 95 header lines unexecuted.
    if LLVM_PROFILE_FILE="$MODE_OUT/fuzz.profraw" "$COV_BIN" --fuzz_for="${SECONDS_PER_TEST}s" > "$MODE_OUT/fuzz.txt" 2> "$MODE_OUT/fuzz.err"; then
      pass "step 3 run ($MODE)"
      # --fuzz_for skips the plain TESTs (the directed ones): run those too and merge.
      LLVM_PROFILE_FILE="$MODE_OUT/unit.profraw" "$COV_BIN" > "$MODE_OUT/unit.txt" 2>&1 || fail "step 3 plain tests ($MODE)"
      llvm-profdata-$LLVM_VER merge -sparse "$MODE_OUT/unit.profraw" "$MODE_OUT/fuzz.profraw" -o "$MODE_OUT/fuzz.profdata" 2> "$MODE_OUT/llvm_profdata.log"
      # llvm-cov's source-based coverage already merges every template instantiation back onto one
      # count per source line, so there is no separate dedupe pass to keep.
      for HDR in $COV_HEADERS; do
        HDR_FLAT=${HDR//\//_}  # rt16/engine -> rt16_engine, for file names
        llvm-cov-$LLVM_VER show "$COV_BIN" -instr-profile="$MODE_OUT/fuzz.profdata" "include/lob/$HDR.hpp" \
            > "$MODE_OUT/$HDR_FLAT.hpp.cov.txt" 2> "$MODE_OUT/llvm_cov_$HDR_FLAT.log"
      done
      COV_MODE_DIRS="$COV_MODE_DIRS $MODE_OUT"
    else
      fail "step 3 run ($MODE) (see $MODE_OUT/fuzz.txt, $MODE_OUT/fuzz.err)"
      COV_OK=0
    fi
  else
    fail "step 3 build ($MODE) (see $MODE_OUT/cmake.log)"
    COV_OK=0
  fi
done
if [ "$COV_OK" = 1 ]; then
  COV_LIST=$(echo $COV_HEADERS | tr ' ' ',')
  if python3 -I scripts/coverage_gate.py "$COV_RECORD" "$COV_RECORD/accepted.md" "$COV_LIST" $COV_MODE_DIRS \
        > "$OUT/coverage_gate.txt" 2>&1; then
    pass "step 3 coverage gate (record in $COV_RECORD, see $COV_RECORD/summary.txt)"
  else
    cat "$OUT/coverage_gate.txt"
    fail "step 3 coverage gate: never-executed lines not accepted (see above and $COV_RECORD/accepted.md)"
  fi
  grep NOTE "$OUT/coverage_gate.txt" || true
fi

exit $FAIL
