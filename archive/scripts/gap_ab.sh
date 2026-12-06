#!/usr/bin/env bash
# A/B of rt16hdr+pfc against rt16td+pfc: the header before the client-id
# move (OLD, a git revision), after it, and with each experiment knob.
# Three interleaved passes on one core. Needs AVX-512 and a git checkout.
# STALE: needs hint_cancel() and RT16HDR_PF_DELAY, both removed; the old header
# (OLD) still builds only with the old adapter.
# Usage: scripts/gap_ab.sh [books] [old-rev]
set -euo pipefail
BOOKS=${1:-500}
OLD=${2:-3eaeaed}
CORE=${CORE:-23}  # pinned core; on a hybrid CPU pick a full-size core
CXX="g++ -O2 -march=native -std=c++26 -DNDEBUG -DLOB_WITH_HEADER"
mkdir -p out/ab/old_inc/lob
git show "$OLD:include/lob/rt16_engine.hpp" > out/ab/old_inc/lob/rt16_engine.hpp
$CXX -Iout/ab/old_inc bench/lob_bench.cpp -o out/ab/old &
$CXX -Iinclude bench/lob_bench.cpp -o out/ab/new &
$CXX -Iinclude -DRT16HDR_FLATTEN bench/lob_bench.cpp -o out/ab/flat &
$CXX -Iinclude -DRT16HDR_PF_DELAY=8 bench/lob_bench.cpp -o out/ab/pf8 &
wait
for pass in 1 2 3; do
  for v in old new flat pf8; do
    echo "== pass $pass $v"
    taskset -c "$CORE" out/ab/$v "$BOOKS" only=noop,rt16td+pfc,rt16hdr+pfc |
      grep -E 'rt16|noop|MISMATCH'
  done
done
echo "== call counts in add/cancel/match (objdump)"
for v in new flat; do
  echo "$v: $(objdump -d --no-show-raw-insn out/ab/$v | grep -c 'call.*rt16_engine')"
done
