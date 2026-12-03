#!/usr/bin/env bash
# Builds and runs bench/rt16_book_check.cpp: the header-only rt16 book against the reference model,
# once with assertions on and once with -DNDEBUG. Usage (repo root, on the server): scripts/header_check.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
stamp() { echo "[$(date -u +%H:%M:%S)] $*" | tee -a "$OUT/timeline.log"; }
g++ --version | head -1 > "$OUT/compiler.txt"
for mode in asserts ndebug; do
  FLAGS="-O2 -march=native -std=c++23 -Iinclude -Wall -Wextra"; [ $mode = ndebug ] && FLAGS="$FLAGS -DNDEBUG"
  if ! g++ $FLAGS bench/rt16_book_check.cpp -o rt16_book_check_$mode 2> "$OUT/build_$mode.log"; then stamp "BUILD FAILED ($mode)"; continue; fi
  stamp "$mode: built, $(grep -c 'rt16_book.hpp.*warning' "$OUT/build_$mode.log") warnings from the header"
  taskset -c "$CORE" ./rt16_book_check_$mode > "$OUT/check_$mode.txt" 2> "$OUT/check_$mode.err"; rc=$?
  stamp "$mode: exit $rc, OK $(grep -c ' OK$' "$OUT/check_$mode.txt"), MISMATCH $(grep -c MISMATCH "$OUT/check_$mode.txt"), last line: $(tail -1 "$OUT/check_$mode.txt")"
done
stamp "CHECK DONE"
