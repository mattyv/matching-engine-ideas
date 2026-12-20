#!/bin/bash
# Runs the ES replay over the Rattle engine and over the C++ engines, the variants interleaved, PASSES times, pinned
# to one core, and prints a table of nanoseconds per message (min, median, max over the passes).
#
#   CORE=4 PASSES=5 rattle/replay/run.sh            # on the perf box, as the timing core
#
# Environment:
#   CORE      the CPU to pin to (required; this script never isolates or sets power: do that first, see CLAUDE.md)
#   PASSES    runs of each variant (default 5); every run is one process: load, untimed pass, warm-up, timed window
#   DATA      the day's prefix, files DATA.req and DATA.meta.json (default ~/data/replay/es_2026-11-24)
#   FROM, TO  the window, HH:MM:SS (default the whole day)
#   BLK       the block size (default 64; at most 500 for the *_blocks_nolook variants)
#   VARIANTS  which to run (default below). Names: cpp_X is the twin built by GCC, clang_X the same built by Clang,
#             where X is one of
#               rt16                   C++ rt_engine in blocks, with its look-ahead
#               rt16_nolook            the same fed blocks of ONE request (the look-ahead never has anything to look at,
#                                      but every request pays process()'s per-call cost)
#               rt16_blocks_nolook     the same in normal blocks, look-ahead distances too long to ever run
#               classic                classic_engine in blocks, with its look-ahead
#               classic_blocks_nolook  the same in normal blocks, no look-ahead
#             and the Rattle ones:
#               rattle                 Rattle engine in blocks (prefetch_line is empty, so LLVM removes the look-ahead)
#               rattle_nolook          the same fed blocks of one request
#   WHICH PAIRS COMPARE: while Rattle has no prefetch, rattle is the partner of cpp_rt16_blocks_nolook (same blocks, no
#   prefetch), and rattle_nolook of cpp_rt16_nolook (blocks of one). cpp_rt16 and cpp_classic include the look-ahead and
#   are the numbers to quote for the C++ engines, not for a Rattle comparison. cpp_classic_blocks_nolook is the matching
#   baseline for classic. Compiler: GCC against LLVM is most of the gap Rattle shows (LLVM compiles the same C++
#   differently), so read rattle against the clang_ rows too.
#   BUILD     1 (default) builds what is missing or stale: the C++ twin(s) and the Rattle binary
#   GXX       the GCC (default ~/opt/gcc-16.2/bin/g++-16.2 if present, else g++)
#   CLANGXX   a Clang (e.g. clang++-22); when set, or when clang++-22 is on PATH and CLANG=1, the clang_ variants are
#             built (Clang with GCC 16.2's libstdc++, as toolchain.mk: --gcc-install-dir, rpath; no LTO as for the repo's Clang builds) and added
#   MARCH     the C++ -march (default x86-64-v3: AVX2 only, so the same binary runs on the perf box; use native to rebuild)
#   RATTLE_BIN  the Rattle replay binary (default: built by bazel in rattle/, target //replay:replay)
#   OUT       where the C++ twins, their stamp files and run logs go (default rattle/replay/out)
#
# A twin is rebuilt when anything under include/lob or the twin source changes, or the compiler (path and version line),
# its flags or MARCH differ: they are recorded in OUT/NAME.stamp as the repo's .compiler files do.
#
# Every run prints a RESULT line with the hash of the window's fills and results. All variants must print the same
# hash (the C++ engines and the Rattle one do the same work); the table says if they do not.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
: "${CORE:?set CORE to the CPU to pin to}"
PASSES=${PASSES:-5}
DATA=${DATA:-$HOME/data/replay/es_2026-11-24}
FROM=${FROM:-00:00:00}
TO=${TO:-24:00:00}
BLK=${BLK:-64}
BUILD=${BUILD:-1}
MARCH=${MARCH:-x86-64-v3}
OUT=${OUT:-$here/out}
if [ -z "${GXX:-}" ]; then
  if [ -x "$HOME/opt/gcc-16.2/bin/g++-16.2" ]; then GXX=$HOME/opt/gcc-16.2/bin/g++-16.2; else GXX=g++; fi
fi
mkdir -p "$OUT"
CLANGXX=${CLANGXX:-}
if [ -z "$CLANGXX" ] && [ "${CLANG:-0}" = 1 ]; then CLANGXX=clang++-22; fi
default_variants="rattle rattle_nolook cpp_rt16 cpp_rt16_nolook cpp_rt16_blocks_nolook cpp_classic cpp_classic_blocks_nolook"
if [ -n "$CLANGXX" ]; then default_variants="$default_variants clang_rt16 clang_classic clang_rt16_blocks_nolook"; fi
VARIANTS=${VARIANTS:-$default_variants}
# Builds one twin if its stamp (compiler, flags, sources) differs from what built it.
build_twin() {  # build_twin NAME COMPILER_COMMAND_WORDS...  (the flags follow in $twin_flags)
  local name=$1; shift
  local binary="$OUT/$name"
  local sources
  sources=$(cat "$here/cpp/replay_twin.cpp" $(find "$repo/include/lob" -type f | sort) | sha1sum | cut -c1-16)
  local identity
  identity="$("$1" --version | head -n 1) @ $(command -v "$1") | $* $twin_flags | sources $sources"
  if [ "$BUILD" = 1 ] && { [ ! -x "$binary" ] || [ "$(cat "$binary.stamp" 2>/dev/null)" != "$identity" ]; }; then
    echo "building $binary: $*  $twin_flags" >&2
    "$@" $twin_flags -I"$repo/include" "$here/cpp/replay_twin.cpp" -o "$binary"
    printf '%s\n' "$identity" > "$binary.stamp"
  fi
}
gcc_twin="$OUT/replay_twin-gcc-$MARCH"
clang_twin="$OUT/replay_twin-clang-$MARCH"
if [[ " $VARIANTS " == *" cpp_"* ]]; then
  twin_flags="-O3 -flto=4 -march=$MARCH -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS"
  build_twin "$(basename "$gcc_twin")" "$GXX"
fi
if [[ " $VARIANTS " == *" clang_"* ]]; then
  [ -n "$CLANGXX" ] || { echo "clang_ variants need CLANGXX=clang++-22 (or CLANG=1)" >&2; exit 2; }
  gcc_dir=$(dirname "$("$GXX" -print-libgcc-file-name)")
  libdir=$(dirname "$(realpath "$("$GXX" -print-file-name=libstdc++.so.6)")")
  twin_flags="-O3 -march=$MARCH -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS --gcc-install-dir=$gcc_dir -Wl,-rpath,$libdir"
  build_twin "$(basename "$clang_twin")" "$CLANGXX"
fi
if [ -z "${RATTLE_BIN:-}" ]; then
  if [ "$BUILD" = 1 ] && [[ " $VARIANTS " == *" rattle"* ]]; then
    (cd "$repo/rattle" && bazel build --jobs=4 //replay:replay >&2)
  fi
  RATTLE_BIN=$repo/rattle/bazel-bin/replay/replay
fi
window="from=$FROM to=$TO blk=$BLK"
log="$OUT/run-$(date +%Y%m%d-%H%M%S).log"
echo "core $CORE, $PASSES passes, data $DATA, window $FROM..$TO, blk $BLK; log $log" >&2
command_of() {
  case "$1" in
    rattle)        echo "$RATTLE_BIN $DATA $window" ;;
    rattle_nolook) echo "$RATTLE_BIN $DATA $window lookahead=0" ;;
    cpp_*)         echo "$gcc_twin $DATA $window variant=${1#cpp_}" ;;
    clang_*)       echo "$clang_twin $DATA $window variant=${1#clang_}" ;;
    *) echo "unknown variant $1" >&2; exit 2 ;;
  esac
}
for pass in $(seq 1 "$PASSES"); do
  for variant in $VARIANTS; do
    # shellcheck disable=SC2046
    line=$(taskset -c "$CORE" $(command_of "$variant") | tee -a "$log" | grep '^RESULT') || { echo "$variant failed" >&2; exit 1; }
    echo "pass $pass $variant: $line" | cut -c1-200 >&2
    echo "$variant $line" >> "$log.results"
  done
done
python3 - "$log.results" $VARIANTS <<'PY'
import re, statistics, sys
path, order = sys.argv[1], sys.argv[2:]
times, hashes, bad = {}, set(), 0
for line in open(path):
    name = line.split()[0]
    fields = dict(re.findall(r'(\w+)=(\S+)', line))
    times.setdefault(name, []).append(float(fields['ns_per_msg']))
    hashes.add(fields['window_hash'])
    bad += line.rstrip().endswith('MISMATCH')
print(f"{'variant':<30}{'passes':>7}{'min':>10}{'median':>10}{'max':>10}   (ns per message)")
for name in order:
    values = sorted(times.get(name, []))
    if values:
        print(f"{name:<30}{len(values):>7}{values[0]:>10.2f}{statistics.median(values):>10.2f}{values[-1]:>10.2f}")
print("comparable pairs: rattle with cpp_rt16_blocks_nolook (blocks, no prefetch); rattle_nolook with cpp_rt16_nolook (blocks of one);")
print("                   cpp_rt16 and cpp_classic keep their look-ahead; cpp_ and clang_ rows differ only in the compiler")
print("hashes: all variants agree" if len(hashes) == 1 and not bad else f"HASHES DIFFER: {sorted(hashes)}, {bad} mismatching runs")
PY
rm -f "$log.results"
