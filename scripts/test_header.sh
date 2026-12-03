#!/usr/bin/env bash
# Tests include/lob/rt16_engine.hpp: sanitizer build with contracts enforced, release build with
# contracts ignored (-Werror), and a coverage run (evidence, not a gate). Run inside the GCC 16
# container on the box: scripts/x86.sh 'scripts/test_header.sh [inputs_per_process]'
# Logs: out/test_header/. Exits non-zero if any PASS/FAIL step fails.
set -uo pipefail
INPUTS=${1:-20000}
OUT=out/test_header
mkdir -p "$OUT"
FAIL=0
pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; FAIL=1; }

COMMON="-march=native -std=c++26 -fcontracts -Iinclude -Wall -Wextra"

# ---------------------------------------------------------- step 1: sanitizers, contracts enforced
SAN="-O1 -g $COMMON -fsanitize=address,undefined -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS"
if g++ $SAN bench/rt16_engine_check.cpp -o "$OUT/check_san" 2> "$OUT/build_check_san.log" &&
   g++ $SAN tests/rt16_engine_fuzz.cpp -o "$OUT/fuzz_san" 2> "$OUT/build_fuzz_san.log"; then
  pass "step 1 build"
else
  fail "step 1 build (see $OUT/build_check_san.log, $OUT/build_fuzz_san.log)"
fi
if [ -x "$OUT/check_san" ] && "$OUT/check_san" > "$OUT/check_san.txt" 2> "$OUT/check_san.err"; then
  pass "step 1 check program"
else
  fail "step 1 check program (see $OUT/check_san.txt, $OUT/check_san.err)"
fi
if [ -x "$OUT/fuzz_san" ]; then
  NPROC=$(nproc)
  if seq 1 "$NPROC" | xargs -P "$NPROC" -I{} sh -c "$OUT/fuzz_san $INPUTS {} > $OUT/fuzz_san_{}.txt 2> $OUT/fuzz_san_{}.err"; then
    pass "step 1 fuzz ($NPROC processes x $INPUTS inputs)"
  else
    fail "step 1 fuzz (see $OUT/fuzz_san_*.err)"
  fi
else
  fail "step 1 fuzz (no binary)"
fi

# --------------------------------------------------------------- step 2: release, contracts ignored
REL="-O2 $COMMON -fcontract-evaluation-semantic=ignore"
if g++ $REL bench/rt16_engine_check.cpp -o "$OUT/check_rel" 2> "$OUT/build_check_rel.log" &&
   g++ $REL -Werror tests/rt16_engine_fuzz.cpp -o "$OUT/fuzz_rel" 2> "$OUT/build_fuzz_rel.log"; then
  pass "step 2 build"
else
  fail "step 2 build (see $OUT/build_check_rel.log, $OUT/build_fuzz_rel.log)"
fi
echo '#include "lob/rt16_engine.hpp"' > "$OUT/header_only.cpp"
if g++ $REL -Werror -c "$OUT/header_only.cpp" -o "$OUT/header_only.o" 2> "$OUT/build_header_only.log"; then
  pass "step 2 header-only TU -Werror"
else
  fail "step 2 header-only TU -Werror (see $OUT/build_header_only.log)"
fi
if [ -x "$OUT/check_rel" ] && "$OUT/check_rel" > "$OUT/check_rel.txt" 2> "$OUT/check_rel.err"; then
  pass "step 2 check program"
else
  fail "step 2 check program (see $OUT/check_rel.txt, $OUT/check_rel.err)"
fi
if [ -x "$OUT/fuzz_rel" ] && "$OUT/fuzz_rel" 2000 1 > "$OUT/fuzz_rel.txt" 2> "$OUT/fuzz_rel.err"; then
  pass "step 2 fuzz (short run)"
else
  fail "step 2 fuzz (see $OUT/fuzz_rel.txt, $OUT/fuzz_rel.err)"
fi

# ----------------------------------------------------------------------------- step 3: coverage
rm -f "$OUT"/*.gcda "$OUT"/*.gcno "$OUT"/*.gcov
if g++ -O0 -g --coverage $COMMON tests/rt16_engine_fuzz.cpp -o "$OUT/fuzz_cov" 2> "$OUT/build_fuzz_cov.log"; then
  pass "step 3 build"
  if (cd "$OUT" && ./fuzz_cov 5000 1 > fuzz_cov.txt 2> fuzz_cov.err); then
    pass "step 3 run"
    # Run from the repo root (not $OUT) so gcov can resolve the "include/..." source paths it
    # recorded at compile time; -o points it at the .gcno/.gcda. Its *.gcov output always lands in
    # the current directory, so move it into $OUT right after (never leave it in the source tree).
    gcov -o "$OUT" "$OUT"/fuzz_cov-rt16_engine_fuzz.gcda > "$OUT/gcov.log" 2>&1
    find . -maxdepth 1 -name '*.gcov' -exec mv {} "$OUT"/ \;
    GCOV_FILE="$OUT/rt16_engine.hpp.gcov"
    if [ -s "$GCOV_FILE" ] && grep -q ':Source:' "$GCOV_FILE"; then
      # GCC's gcov prints one full annotated listing per template instantiation (e.g. 14 for
      # match(), one per config x per call-site lambda), so a line is genuinely never-executed
      # only if EVERY instantiation that contains it shows zero -- a line covered in one
      # instantiation but legitimately never reached in another (e.g. the drain-phase "nothing
      # left to match" lambda) must not be reported as uncovered. Dedupe by line number.
      awk -F: '{
        c = $1; l = $2; gsub(/^[ \t]+/, "", c); gsub(/^[ \t]+/, "", l);
        if (l !~ /^[0-9]+$/ || l == "0" || c == "-") next;
        if (c == "#####") { if (!(l in nonzero)) zero[l] = $0 } else { nonzero[l] = 1; delete zero[l] }
      } END { for (l in zero) print zero[l] }' "$GCOV_FILE" | sort -t: -k2 -n > "$OUT/uncovered.txt"
      COUNT=$(wc -l < "$OUT/uncovered.txt" | tr -d ' ')
      pass "step 3 coverage (evidence only): $COUNT never-executed line(s) in rt16_engine.hpp, see $OUT/uncovered.txt"
    else
      echo "NOTE: step 3 coverage: no usable rt16_engine.hpp.gcov produced (see $OUT/gcov.log)"
    fi
  else
    fail "step 3 run (see $OUT/fuzz_cov.txt, $OUT/fuzz_cov.err)"
  fi
else
  fail "step 3 build (see $OUT/build_fuzz_cov.log)"
fi

exit $FAIL
