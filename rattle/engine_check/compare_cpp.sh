#!/bin/bash
# Compares the Rattle engine with the C++ rt16 engine on whole streams: the day hash (every fill and result), and the
# merge counts and nodes used, which engine_check cannot see (an engine that never merges passes its checks).
#
#   rattle/engine_check/compare_cpp.sh
#
# Streams: the two ES days (~/data/replay/es_2026-11-24 and es_2026-11-05) and two stress streams from gen_stress.py
# (seeds 1 and 2). For each, the Rattle replay binary and a C++ twin built WITH counters (-DREPLAY_TWIN_STATS; the timed
# twin that run.sh builds has no counters) must print the same day hash and the same COUNTS line (merges before and
# after the order's own node, nodes taken fresh from the pool, lots resting at the end).
# Known values for the ES days: 24 Nov 8,940 + 17,244 merges, 1,714 nodes; 5 Nov 27,749 + 50,637, 2,562 nodes.
#
# Environment: OUT (scratch directory, default rattle/engine_check/out), GXX (default ~/opt/gcc-16.2/bin/g++-16.2),
# DAYS (default "es_2026-11-24 es_2026-11-05" under ~/data/replay), EXPECT_DAYS=0 to skip the known-value check.
# Builds on the compact cores (4-11,16-23); times nothing.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
OUT=${OUT:-$here/out}
GXX=${GXX:-$HOME/opt/gcc-16.2/bin/g++-16.2}
DAYS=${DAYS:-"es_2026-11-24 es_2026-11-05"}
mkdir -p "$OUT"
spare="taskset -c 4-11,16-23"
$spare "$GXX" -O2 -march=x86-64-v3 -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS -DREPLAY_TWIN_STATS \
  -I"$repo/include" "$repo/rattle/replay/cpp/replay_twin.cpp" -o "$OUT/twin_stats"
(cd "$repo/rattle" && $spare bazel build --jobs=4 //replay:replay >&2)
rattle_bin=$repo/rattle/bazel-bin/replay/replay
streams=()
for day in $DAYS; do streams+=("$HOME/data/replay/$day"); done
for seed in 1 2; do
  [ -f "$OUT/stress$seed.req" ] || python3 "$here/gen_stress.py" "$OUT/stress$seed" "$seed" >/dev/null
  streams+=("$OUT/stress$seed")
done
failed=0
for stream in "${streams[@]}"; do
  rattle_out=$($spare "$rattle_bin" "$stream")
  cpp_out=$($spare "$OUT/twin_stats" "$stream" variant=rt16)
  rattle_counts=$(grep '^COUNTS' <<<"$rattle_out")
  cpp_counts=$(grep '^COUNTS' <<<"$cpp_out")
  rattle_hash=$(grep -o 'day hash [0-9a-f]*' <<<"$rattle_out" | head -1)
  cpp_hash=$(grep -o 'day hash [0-9a-f]*' <<<"$cpp_out" | head -1)
  status=OK
  [ "$rattle_hash" = "$cpp_hash" ] && [ -n "$rattle_hash" ] || status="HASH DIFFERS (rattle: $rattle_hash; c++: $cpp_hash)"
  [ "$rattle_counts" = "$cpp_counts" ] && [ -n "$rattle_counts" ] || status="$status COUNTS DIFFER"
  if grep -q MISMATCH <<<"$rattle_out"; then status="$status RATTLE-TIMED-PASS-MISMATCH"; fi
  echo "$(basename "$stream"): $status; $rattle_hash; $rattle_counts"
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
