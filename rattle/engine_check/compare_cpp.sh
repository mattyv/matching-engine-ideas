#!/bin/bash
# Compares the Rattle engine with the C++ rt16 engine on whole streams: the day hash (every fill and result), and the
# merge counts and nodes used, which engine_check cannot see (an engine that never merges passes its checks).
#
#   rattle/engine_check/compare_cpp.sh
#
# Streams: the two ES days (~/data/replay/es_2026-11-24 and es_2026-11-05), two stress streams from gen_stress.py
# (seeds 1 and 2), and the 500-instrument workload from replay/cpp/gen_books.cpp (15M requests, seed 1; skip it with
# BOOKS=0). For each, the Rattle replay binary (and the same with `lookahead=0`) and a
# C++ twin built WITH counters (-DREPLAY_TWIN_STATS; the timed twin that run.sh builds has no counters) must print the
# same day hash and window hash and the same COUNTS line (merges before and after the order's own node, nodes taken fresh
# from the pool, lots resting at the end). The classic engine must give the same hashes (it has no merge counts).
# Known values for the ES days: 24 Nov 8,940 + 17,244 merges, 1,714 nodes; 5 Nov 27,749 + 50,637, 2,562 nodes.
#
# Environment: OUT (scratch directory, default rattle/engine_check/out), GXX (default ~/opt/gcc-16.2/bin/g++-16.2),
# DAYS (default "es_2026-11-24 es_2026-11-05" under ~/data/replay), EXPECT_DAYS=0 to skip the known-value check.
# Builds on CORES (default 4-11,16-23). PREBUILT=1 uses the existing Rattle replay.
# WIDTH=32 compares the rt32 engine (//replay:replay32) with C++ rt32 on the same streams and on two more with sizes above
# 65,535 lots and level totals near 2^32 (rt32/engine_check/gen_wide.py), and (unless BOOKS=0) on the "big sizes"
# workload, gen_books size_factor=70000, where scaled_check first shows that its results and fills are the unscaled
# stream's times 70,000, and C++ rt16 with wide orders must give the same hashes too. The known ES values are rt16's, so
# they are not expected there.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
OUT=${OUT:-$here/out}
GXX=${GXX:-$HOME/opt/gcc-16.2/bin/g++-16.2}
DAYS=${DAYS:-"es_2026-11-24 es_2026-11-05"}
mkdir -p "$OUT"
WIDTH=${WIDTH:-16}
case "$WIDTH" in
  16) replay_target=replay ;;
  32) replay_target=replay32; EXPECT_DAYS=0 ;;
  *) echo "WIDTH must be 16 or 32" >&2; exit 2 ;;
esac
spare="taskset -c ${CORES:-4-11,16-23}"
$spare "${GXX/g++/gcc}" -O2 -march=x86-64-v3 -c "$repo/rattle/replay/clock/clock_ticks.c" -o "$OUT/clock_ticks.o"
$spare "${GXX/g++/gcc}" -O2 -march=x86-64-v3 -c "$repo/rattle/replay/clock/huge_pages.c" -o "$OUT/huge_pages.o"
$spare "$GXX" -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS -DREPLAY_TWIN_STATS \
  -I"$repo/include" "$repo/rattle/replay/cpp/replay_twin.cpp" "$OUT/clock_ticks.o" "$OUT/huge_pages.o" -o "$OUT/twin_stats"
if [ "${PREBUILT:-0}" != 1 ]; then
  (cd "$repo/rattle" && $spare bazel build --jobs=4 "//replay:$replay_target" >&2)
fi
rattle_bin=$repo/rattle/bazel-bin/replay/$replay_target
streams=()
for day in $DAYS; do streams+=("$HOME/data/replay/$day"); done
for seed in 1 2; do
  [ "$OUT/stress$seed.req" -nt "$here/gen_stress.py" ] || python3 "$here/gen_stress.py" "$OUT/stress$seed" "$seed" >/dev/null
  streams+=("$OUT/stress$seed")
done
if [ "$WIDTH" = 32 ]; then
  wide=$repo/rattle/rt32/engine_check/gen_wide.py
  for seed in 1 2; do
    [ "$OUT/wide$seed.req" -nt "$wide" ] || python3 "$wide" "$OUT/wide$seed" "$seed" >/dev/null
    streams+=("$OUT/wide$seed")
  done
fi
if [ "${BOOKS:-1}" = 1 ]; then
  # gen_books writes both files under temporary names and renames the .meta.json last, so that file means a whole workload.
  if [ ! -f "$OUT/books1.meta.json" ]; then
    rm -f "$OUT/books1.req" "$OUT/books1.req.tmp" "$OUT/books1.meta.json.tmp"
    $spare "$GXX" -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS -I"$repo/include" \
      "$repo/rattle/replay/cpp/gen_books.cpp" -o "$OUT/gen_books"
    $spare "$OUT/gen_books" "$OUT/books1" seed=1
  fi
  streams+=("$OUT/books1")
  if [ "$WIDTH" = 32 ]; then
    if [ ! -f "$OUT/books1big.meta.json" ]; then
      rm -f "$OUT/books1big.req" "$OUT/books1big.req.tmp" "$OUT/books1big.meta.json.tmp"
      $spare "$GXX" -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS -I"$repo/include" \
        "$repo/rattle/replay/cpp/gen_books.cpp" -o "$OUT/gen_books"
      $spare "$OUT/gen_books" "$OUT/books1big" seed=1 size_factor=70000
    fi
    $spare "$GXX" -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -I"$repo/include" "$repo/rattle/replay/cpp/scaled_check.cpp" -o "$OUT/scaled_check"
    $spare "$OUT/scaled_check" "$OUT/books1" "$OUT/books1big" 70000 500
    streams+=("$OUT/books1big")
  fi
fi
failed=0
for stream in "${streams[@]}"; do
  instruments_arg=
  [[ "$(basename "$stream")" != books1* ]] || instruments_arg=instruments=500
  rattle_out=$($spare "$rattle_bin" "$stream" $instruments_arg)
  cpp_out=$($spare "$OUT/twin_stats" "$stream" variant=rt$WIDTH $instruments_arg)
  classic_hash=$($spare "$OUT/twin_stats" "$stream" variant=classic $instruments_arg | grep -o 'day hash [0-9a-f]*, window hash [0-9a-f]*' | head -1)
  rattle_both=$(grep -o 'day hash [0-9a-f]*, window hash [0-9a-f]*' <<<"$rattle_out" | head -1)
  nolook_out=$($spare "$rattle_bin" "$stream" $instruments_arg lookahead=0)
  [ "$(grep -o 'day hash [0-9a-f]*, window hash [0-9a-f]*' <<<"$nolook_out" | head -1)" = "$rattle_both" ] && [ "$(grep '^COUNTS' <<<"$nolook_out")" = "$(grep '^COUNTS' <<<"$rattle_out")" ] \
    && nolook_note="; lookahead=0 the same" || nolook_note="; LOOKAHEAD=0 DIFFERS"
  rattle_counts=$(grep '^COUNTS' <<<"$rattle_out")
  cpp_counts=$(grep '^COUNTS' <<<"$cpp_out")
  rattle_hash=$(grep -o 'day hash [0-9a-f]*' <<<"$rattle_out" | head -1)
  cpp_hash=$(grep -o 'day hash [0-9a-f]*' <<<"$cpp_out" | head -1)
  status=OK
  [ "$rattle_hash" = "$cpp_hash" ] && [ -n "$rattle_hash" ] || status="HASH DIFFERS (rattle: $rattle_hash; c++: $cpp_hash)"
  [ "$rattle_counts" = "$cpp_counts" ] && [ -n "$rattle_counts" ] || status="$status COUNTS DIFFER"
  if grep -q MISMATCH <<<"$rattle_out"; then status="$status RATTLE-TIMED-PASS-MISMATCH"; fi
  [ "$classic_hash" = "$rattle_both" ] || status="$status CLASSIC-HASH-DIFFERS"
  if [ "$(basename "$stream")" = books1big ]; then
    wide_out=$($spare "$OUT/twin_stats" "$stream" variant=rt16_wide $instruments_arg)
    [ "$(grep -o 'day hash [0-9a-f]*, window hash [0-9a-f]*' <<<"$wide_out" | head -1)" = "$rattle_both" ] || status="$status RT16-WIDE-HASH-DIFFERS"
    echo "  rt16_wide: $(grep '^COUNTS' <<<"$wide_out")"
  fi
  [[ "$nolook_note" != *DIFFERS* ]] || status="$status NOLOOK-DIFFERS"
  echo "$(basename "$stream"): $status; $rattle_hash; $rattle_counts$nolook_note"
  [ "$status" = OK ] || { echo "  c++:    $cpp_counts"; failed=1; }
  case "$(basename "$stream")" in
    es_2026-11-24) want="merged_before=8940 merged_after=17244 nodes_fresh=1714" ;;
    es_2026-11-05) want="merged_before=27749 merged_after=50637 nodes_fresh=2562" ;;
    *) want="" ;;
  esac
  if [ -n "$want" ] && [ "${EXPECT_DAYS:-1}" = 1 ] && [[ "$rattle_counts" != *"$want"* ]]; then
    echo "  expected $want"; failed=1
  fi
done
[ $failed = 0 ] && echo "compare_cpp: ALL OK" || { echo "compare_cpp: FAILED"; exit 1; }
