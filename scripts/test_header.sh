#!/usr/bin/env bash
# Tests include/lob/rt16_engine.hpp:
#   1. FuzzTest fuzzing mode (Clang, ASan+UBSan, asserts on) -- all 9 FUZZ_TESTs in
#      tests/rt16_engine_fuzz.cpp, each for $1 seconds, plus bench/rt16_engine_check.cpp under the
#      same sanitizers.
#   2. A release build with asserts off (-DNDEBUG, -Werror) of the header-only TU and the check
#      program -- unchanged from before FuzzTest, still g++-16.
#   3. Coverage of the header as evidence, not a gate: the same fuzz tests in fuzzing mode under
#      Clang source-based coverage (llvm-cov).
# Runs natively on this machine, on the compact cores only (CPUs 4-11,16-23) so it never disturbs
# timing on the Zen 5 cores:  scripts/test_header.sh [seconds_per_test]
# Toolchain: LLVM 19 (matches mull-19 in scripts/mutate_header.sh) and g++-16; override with
# LLVM_VER= / GXX=. Logs: out/test_header/. Exits non-zero if any PASS/FAIL step fails.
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

COMMON="-march=native -std=c++26 -Iinclude -Wall -Wextra"
# Point Clang at GCC 16's libstdc++ (the system default g++ is older).
CLANG_GCC="--gcc-install-dir=$(dirname "$($GXX -print-libgcc-file-name)")"
DEPS_CACHE="$PWD/$BUILD/_deps"  # shared FetchContent checkout between steps 1 and 3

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
echo '#include "lob/rt16_engine.hpp"' > "$OUT/header_only.cpp"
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

# ----------------------------------------------------------------------------- step 3: coverage
rm -rf "$BUILD/cov" "$OUT"/*.profraw "$OUT"/*.profdata
if cmake -S . -B "$BUILD/cov" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DFUZZTEST_FUZZING_MODE=on \
      -DFETCHCONTENT_BASE_DIR="$DEPS_CACHE" \
      -DCMAKE_CXX_FLAGS="$CLANG_GCC -fprofile-instr-generate -fcoverage-mapping" \
      -DCMAKE_EXE_LINKER_FLAGS="-fprofile-instr-generate" \
      > "$OUT/cmake_cov.log" 2>&1 &&
   cmake --build "$BUILD/cov" --target rt16_engine_fuzz_test >> "$OUT/cmake_cov.log" 2>&1; then
  pass "step 3 build"
  COV_BIN="$BUILD/cov/rt16_engine_fuzz_test"
  # Fuzzing mode again, so coverage is measured on a guided run: FuzzTest's short unit-test mode
  # left 95 header lines unexecuted.
  if LLVM_PROFILE_FILE="$OUT/fuzz.profraw" "$COV_BIN" --fuzz_for="${SECONDS_PER_TEST}s" > "$OUT/fuzz_cov.txt" 2> "$OUT/fuzz_cov.err"; then
    pass "step 3 run"
    # --fuzz_for skips the plain TESTs (the forced-merge one among them): run those too and merge.
    LLVM_PROFILE_FILE="$OUT/unit.profraw" "$COV_BIN" > "$OUT/unit_cov.txt" 2>&1 || fail "step 3 plain tests"
    llvm-profdata-$LLVM_VER merge -sparse "$OUT/unit.profraw" "$OUT/fuzz.profraw" -o "$OUT/fuzz.profdata" 2> "$OUT/llvm_profdata.log"
    # llvm-cov's source-based coverage already merges every template instantiation back onto one
    # count per source line (the problem gcov's per-instantiation listings used to cause here), so
    # there is no separate dedupe pass to keep.
    # One report per header: rt16_engine.hpp keeps the original file names; the headers it
    # includes (ticket table, occupancy bitmap) get <name>.cov.txt and uncovered_<name>.txt.
    for HDR in rt16_engine ticket_table book_layout; do
      llvm-cov-$LLVM_VER show "$COV_BIN" -instr-profile="$OUT/fuzz.profdata" "include/lob/$HDR.hpp" \
          > "$OUT/$HDR.hpp.cov.txt" 2> "$OUT/llvm_cov_$HDR.log"
      if [ "$HDR" = rt16_engine ]; then UNC="$OUT/uncovered.txt"; else UNC="$OUT/uncovered_$HDR.txt"; fi
      if [ -s "$OUT/$HDR.hpp.cov.txt" ]; then
        awk -F'|' '{ gsub(/^[ \t]+|[ \t]+$/, "", $2); if ($2 == "0") print }' \
            "$OUT/$HDR.hpp.cov.txt" > "$UNC"
        COUNT=$(wc -l < "$UNC" | tr -d ' ')
        pass "step 3 coverage (evidence only): $COUNT never-executed line(s) in $HDR.hpp, see $UNC"
      else
        echo "NOTE: step 3 coverage: no usable $HDR.hpp.cov.txt produced (see $OUT/llvm_cov_$HDR.log)"
      fi
    done
  else
    fail "step 3 run (see $OUT/fuzz_cov.txt, $OUT/fuzz_cov.err)"
  fi
else
  fail "step 3 build (see $OUT/cmake_cov.log)"
fi

exit $FAIL
