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
#               rt16_wide              C++ rt16 with wide orders, otherwise the same: for files with orders above 65,535 lots
#                                      (not in the default set)
#               rt32                   C++ rt32: rt16's caps and settings with 32-bit running totals (8 orders to a node),
#                                      in blocks, with its look-ahead
#               rt32_blocks_nolook     the same in normal blocks, no look-ahead (not in the default set)
#               classic                classic_engine in blocks, with its look-ahead
#               classic_blocks_nolook  the same in normal blocks, no look-ahead
#             and the Rattle ones:
#               rattle                 Rattle engine in blocks, with its look-ahead (real prefetches, the patched Rattle);
#                                      PAIRS WITH cpp_rt16 / clang_rt16 (the same look-ahead targets)
#               rattle_nolook          the same in normal blocks with look-ahead distances too long to ever run (`lookahead=0`);
#                                      PAIRS WITH cpp_rt16_blocks_nolook / clang_rt16_blocks_nolook
#               rattle_rt32            the Rattle rt32 engine (UNPROVED, rt32/engine) in blocks, with its look-ahead;
#                                      PAIRS WITH cpp_rt32 / clang_rt32. (`rattle` is the rt16 one, as older results have it.)
#   LARGE ORDERS  The script reads the file: if an order that may rest (an add that rests, or an amend) is above 4,095 lots it
#             refuses `rattle` and `rattle_nolook` (the Rattle rt16 engine's limit), and above 65,535 lots it refuses the C++
#             rt16 variants built without wide orders (all but rt16_wide). The "big sizes" workload (gen_books size_factor=70000:
#             every order above 65,535 lots) runs with
#               VARIANTS="rattle_rt32 cpp_rt16_wide cpp_rt32 cpp_classic" INSTRUMENTS=500
#             (add clang_rt16_wide clang_rt32 clang_classic with CLANG=1). rt16_wide gives each such order a node of its own.
#   INSTRUMENTS  the number of instruments in the file (default 1; the twins and Rattle check it against the file), e.g.
#             DATA=rattle/engine_check/out/books1 INSTRUMENTS=500 for the 500-instrument workload that does not fit in a
#             cache (made by cpp/gen_books.cpp; compare_cpp.sh builds it, or build and run gen_books yourself).
#   LAT=1     latency mode instead of throughput: each request of the window timed alone (process() on one-request blocks,
#             the clock read before and after), reported per type and per orders swept: count, mean, p50, p99, p99.9, max
#             in ns, plus the cost of an empty clock pair (not subtracted). Prints the LAT lines of every variant, no table.
#             The clock is clock_ticks() of clock/clock_ticks.c (lfence; rdtsc), called out of line, in both languages: the
#             twins link its object, Rattle links it through cc_deps. Ticks become ns after each request, outside the timed region.
#   CLOCK     lfence (default) or mfence, with LAT=1: mfence does mfence; lfence; rdtsc at both reads, so every engine is charged
#             until its stores have committed, whatever the compiler inlined. The empty_pair line names the clock.
#   SLOW=NS   with LAT=1, C++ twins only: after the window, one line per request that took longer than NS, at most 200:
#             SLOW variant= index= (position in the file) type= swept= ns= since_start_us=
#   Both languages lock their memory (mlockall(MCL_CURRENT | MCL_FUTURE), in the same C object,
#   once the first timed pass's engine is built, so its pools keep their huge pages (mlock=2: before the file is loaded, which
#   leaves the pools on small pages); a failure stops the run, `mlock=0` turns it off). RESULT lines end with
#   mlockall=ok|off minflt= majflt= (page faults inside the timed window) hugetlb_kb= (the process's memory on reserved
#   huge pages) small_kb= (used memory the move left on small pages: that in 2 MiB blocks shared with something else and in
#   runs it could not move; off with HUGE=0, unknown if the move failed before counting).
#   HUGE=0|1|2  passed to both programs as hugepages= (default here: 2; theirs: 1). 1 and 2: once each timed pass's engine
#             is built, before the lock and warm-up, they move their memory onto reserved 2 MiB pages (vm.nr_hugepages).
#             If that fails (the pool runs out), 2 stops the run, 1 carries on with a note. 0: do not move. Never moved, so
#             on small pages whatever small_kb says: code, the stack, .data, libraries' data, and what was untouched at the
#             move. A variant with a run whose small_kb is above 1024 or whose hugetlb_kb is 0 is marked in the table.
#   WHICH PAIRS COMPARE: rattle with cpp_rt16 and clang_rt16 (look-ahead); rattle_rt32 with cpp_rt32 and clang_rt32
#   (look-ahead); rattle_nolook with cpp_rt16_blocks_nolook and
#   clang_rt16_blocks_nolook (same blocks, no look-ahead). cpp_rt16_nolook feeds blocks of one and has no Rattle partner.
#   cpp_classic_blocks_nolook is the matching baseline for classic. Compiler: GCC against LLVM is a large part of any gap
#   (LLVM compiles the same C++ differently), so read rattle against the clang_ rows too.
#   BUILD     1 (default) builds what is missing or stale: the C++ twin(s) and the Rattle binary
#   GXX       the GCC (default ~/opt/gcc-16.2/bin/g++-16.2 if present, else g++)
#   CLANGXX   a Clang (e.g. clang++-22); when set, or when clang++-22 is on PATH and CLANG=1, the clang_ variants are
#             built (Clang with GCC 16.2's libstdc++, as toolchain.mk: --gcc-install-dir, rpath; no LTO as for the repo's Clang builds) and added
#   MARCH     the C++ -march (default x86-64-v3: AVX2 only, so the same binary runs on the perf box; use native to rebuild)
#   RATTLE_BIN  the Rattle replay binary (default: built by bazel in rattle/, target //replay:replay)
#   RATTLE32_BIN  the Rattle rt32 replay binary (default: built by bazel in rattle/, target //replay:replay32)
#   OUT       where the C++ twins, their stamp files and run logs go (default rattle/replay/out)
#
# Each C++ variant is its own program, OUT/replay_twin-COMPILER-MARCH-VARIANT, holding that one engine (-DTWIN_VARIANT);
# the ones asked for are built in parallel, 4 compiles at most. A twin is rebuilt when anything under include/lob or the twin source changes, or the compiler (path and version line),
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
  sources=$(cat "$here/cpp/replay_twin.cpp" "$here"/clock/clock_ticks.c "$here"/clock/huge_pages.[ch] $(find "$repo/include/lob" -type f | sort) | sha1sum | cut -c1-16)
  local identity
  identity="$("$1" --version | head -n 1) @ $(command -v "$1") | $* $twin_flags | sources $sources"
  if [ "$BUILD" = 1 ] && { [ ! -x "$binary" ] || [ "$(cat "$binary.stamp" 2>/dev/null)" != "$identity" ]; }; then
    echo "building $binary: $*  $twin_flags" >&2
    rm -f "$binary" "$binary.stamp"
    # The clock and the huge page mover are separate C objects, built by the C compiler that goes with the C++ one (gcc-16.2 with g++-16.2, clang-22 with clang++-22).
    local c_compiler=${1/clang++/clang}; c_compiler=${c_compiler/g++/gcc}
    "$c_compiler" -O2 -march="$MARCH" -c "$here/clock/clock_ticks.c" -o "$binary.clock.o"
    "$c_compiler" -O2 -march="$MARCH" -c "$here/clock/huge_pages.c" -o "$binary.huge_pages.o"
    "$@" $twin_flags -I"$repo/include" "$here/cpp/replay_twin.cpp" "$binary.clock.o" "$binary.huge_pages.o" -o "$binary"
    printf '%s\n' "$identity" > "$binary.stamp"
  fi
}
gcc_twin="$OUT/replay_twin-gcc-$MARCH"      # the variant's name follows: $gcc_twin-rt16
clang_twin="$OUT/replay_twin-clang-$MARCH"
build_jobs=4
build_pids=()
# Builds, in the background, the twin of every requested variant with the given prefix.
build_twins() {  # build_twins cpp_|clang_ BINARY_PREFIX COMPILER_COMMAND_WORDS...  (the flags follow in $common_flags)
  local prefix=$1 binary_prefix=$2 variant; shift 2
  for variant in $VARIANTS; do
    [[ "$variant" == "$prefix"* ]] || continue
    while [ "$(jobs -rp | wc -l)" -ge "$build_jobs" ]; do wait -n || true; done
    twin_flags="$common_flags -DTWIN_VARIANT=${variant#"$prefix"}"
    build_twin "$(basename "$binary_prefix")-${variant#"$prefix"}" "$@" &
    build_pids+=("$!")
  done
}
if [[ " $VARIANTS " == *" cpp_"* ]]; then
  common_flags="-O3 -flto=4 -march=$MARCH -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS"
  build_twins cpp_ "$gcc_twin" "$GXX"
fi
if [[ " $VARIANTS " == *" clang_"* ]]; then
  [ -n "$CLANGXX" ] || { echo "clang_ variants need CLANGXX=clang++-22 (or CLANG=1)" >&2; exit 2; }
  gcc_dir=$(dirname "$("$GXX" -print-libgcc-file-name)")
  libdir=$(dirname "$(realpath "$("$GXX" -print-file-name=libstdc++.so.6)")")
  common_flags="-O3 -march=$MARCH -std=c++26 -DNDEBUG -DLOB_RT16_NO_WIDE_ORDERS --gcc-install-dir=$gcc_dir -Wl,-rpath,$libdir"
  build_twins clang_ "$clang_twin" "$CLANGXX"
fi
build_failed=0
for pid in ${build_pids[@]+"${build_pids[@]}"}; do wait "$pid" || build_failed=1; done
[ "$build_failed" = 0 ] || { echo "a C++ twin did not build" >&2; exit 1; }
if [ -z "${RATTLE_BIN:-}" ]; then
  if [ "$BUILD" = 1 ] && { [[ " $VARIANTS " == *" rattle "* ]] || [[ " $VARIANTS " == *" rattle_nolook "* ]]; }; then
    (cd "$repo/rattle" && bazel build --jobs=4 //replay:replay >&2)
  fi
  RATTLE_BIN=$repo/rattle/bazel-bin/replay/replay
fi
if [ -z "${RATTLE32_BIN:-}" ]; then
  if [ "$BUILD" = 1 ] && [[ " $VARIANTS " == *" rattle_rt32 "* ]]; then
    (cd "$repo/rattle" && bazel build --jobs=4 //replay:replay32 >&2)
  fi
  RATTLE32_BIN=$repo/rattle/bazel-bin/replay/replay32
fi
INSTRUMENTS=${INSTRUMENTS:-1}
LAT=${LAT:-0}
CLOCK=${CLOCK:-lfence}
case "$CLOCK" in lfence|mfence) ;; *) echo "CLOCK must be lfence or mfence" >&2; exit 2 ;; esac
SLOW=${SLOW:-0}
HUGE=${HUGE:-2}
window="from=$FROM to=$TO blk=$BLK instruments=$INSTRUMENTS"
[ "$LAT" = 0 ] || window="$window lat=$LAT"
[ "$CLOCK" = lfence ] || window="$window clock=$CLOCK"
twin_only=
[ "$SLOW" = 0 ] || twin_only="slow=$SLOW"
window="$window hugepages=$HUGE"
log="$OUT/run-$(date +%Y%m%d-%H%M%S).log"
echo "core $CORE, $PASSES passes, data $DATA, window $FROM..$TO, blk $BLK; log $log" >&2
# The largest quantity of a request that may rest (an add that rests, or an amend), read from the file itself: 40-byte
# records after a 32-byte header, whose 32-bit word 6 is the quantity and word 7 the type, side and tif bytes.
largest_resting_qty() {
  python3 - "$DATA.req" <<'PY'
import mmap, sys
with open(sys.argv[1], 'rb') as file:
    words = memoryview(mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)).cast('I')
add, amend, rest = 0, 2, 0
largest = 0
for qty, word in zip(words[8 + 6::10], words[8 + 7::10]):
    if qty > largest:
        kind, tif = word & 0xFF, (word >> 16) & 0xFF
        if kind == amend or (kind == add and tif == rest):
            largest = qty
print(largest)
PY
}
# Stops before anything runs if a variant cannot hold the file's orders.
refuse_oversize_pairings() {
  local narrow="" variant
  for variant in $VARIANTS; do
    case "$variant" in
      rattle|rattle_nolook|cpp_rt16|cpp_rt16_*nolook|clang_rt16|clang_rt16_*nolook) narrow="$narrow $variant" ;;
    esac
  done
  [ -n "$narrow" ] || return 0
  local largest
  largest=$(largest_resting_qty)
  local refused=""
  for variant in $narrow; do
    case "$variant" in
      rattle|rattle_nolook) [ "$largest" -le 4095 ] || refused="$refused $variant" ;;
      *) [ "$largest" -le 65535 ] || refused="$refused $variant" ;;
    esac
  done
  [ -z "$refused" ] || {
    echo "$DATA.req rests orders of up to $largest lots, which these variants cannot hold:$refused" >&2
    echo "  (Rattle rt16: at most 4,095 lots; C++ rt16 without wide orders: at most 65,535). For large orders use" >&2
    echo "  VARIANTS=\"rattle_rt32 cpp_rt16_wide cpp_rt32 cpp_classic\" (and the clang_ ones)." >&2
    exit 2
  }
}
command_of() {
  case "$1" in
    rattle)        echo "$RATTLE_BIN $DATA $window" ;;
    rattle_nolook) echo "$RATTLE_BIN $DATA $window lookahead=0" ;;
    rattle_rt32)   echo "$RATTLE32_BIN $DATA $window" ;;
    cpp_*)         echo "$gcc_twin-${1#cpp_} $DATA $window $twin_only variant=${1#cpp_}" ;;
    clang_*)       echo "$clang_twin-${1#clang_} $DATA $window $twin_only variant=${1#clang_}" ;;
    *) echo "unknown variant $1" >&2; exit 2 ;;
  esac
}
# Stops before the first pass if any requested variant has no program to run.
require_binaries() {
  local variant words
  for variant in $VARIANTS; do
    words=$(command_of "$variant") || exit 2
    [ -x "${words%% *}" ] || { echo "$variant: no program at ${words%% *} (BUILD=$BUILD)" >&2; exit 2; }
  done
}
require_binaries
refuse_oversize_pairings
# Runs one variant; its stdout is returned, its stderr (notes and errors) goes to the screen and the log.
run_variant() {
  local errors status=0
  errors=$(mktemp)
  # shellcheck disable=SC2046
  taskset -c "$CORE" $(command_of "$1") 2>"$errors" || status=$?
  tee -a "$log" <"$errors" >&2
  rm -f "$errors"
  return "$status"
}
small_kb_limit=1024
# Whether a RESULT line shows memory on small pages that was to be on huge ones.
partly_on_small_pages() {
  [ "$HUGE" != 0 ] || return 1
  local huge small
  huge=$(grep -o 'hugetlb_kb=[0-9]*' <<<"$1" | cut -d= -f2)
  small=$(grep -o 'small_kb=[0-9]*' <<<"$1" | cut -d= -f2)
  [ "${huge:-0}" -eq 0 ] || [ -z "$small" ] || [ "$small" -gt "$small_kb_limit" ]
}
if [ "$LAT" != 0 ]; then
  echo "NOTE: lat=1 runs every request alone (a block of one), so no variant has look-ahead; the *_nolook variants would be the" >&2
  echo "      same run and are skipped. Rattle's clock is called through a foreign-call adapter (about 17 instructions a call), so" >&2
  echo "      its samples and its empty pair include that; the C++ call is direct." >&2
  hash_list=$(mktemp)
  for pass in $(seq 1 "$PASSES"); do
    for variant in $VARIANTS; do
      case "$variant" in *nolook*) continue ;; esac
      echo "=== pass $pass $variant" | tee -a "$log"
      output=$(run_variant "$variant") || { echo "$variant failed (pass $pass)" >&2; echo "$output" >&2; exit 1; }
      printf '%s\n' "$output" | tee -a "$log" | grep -E '^(LAT|SLOW|RESULT)'
      result=$(grep '^RESULT' <<<"$output") || { echo "$variant printed no RESULT line (pass $pass)" >&2; exit 1; }
      [[ "$result" != *" MISMATCH "* ]] || { echo "$variant: its timed pass did not reproduce the untimed hashes (pass $pass)" >&2; exit 1; }
      grep -o 'window_hash=[0-9a-f]*' <<<"$result" >> "$hash_list"
      if partly_on_small_pages "$result"; then echo "WARNING: $variant (pass $pass) NOT ALL ON HUGE PAGES" | tee -a "$log"; fi
    done
  done
  if [ "$(sort -u "$hash_list" | wc -l)" != 1 ]; then echo "HASHES DIFFER between variants or passes: $(sort -u "$hash_list" | tr '\n' ' ')" >&2; rm -f "$hash_list"; exit 1; fi
  echo "hashes: all variants and passes agree ($(sort -u "$hash_list"))"
  rm -f "$hash_list"
  exit 0
fi
marked=
for pass in $(seq 1 "$PASSES"); do
  for variant in $VARIANTS; do
    line=$(run_variant "$variant" | tee -a "$log" | grep '^RESULT') || { echo "$variant failed" >&2; exit 1; }
    echo "$(cut -c1-200 <<<"pass $pass $variant: $line") ... $(grep -o 'hugetlb_kb=[^ ]* small_kb=[^ ]*' <<<"$line")" >&2
    if partly_on_small_pages "$line"; then marked="$marked $variant"; fi
    echo "$variant $line" >> "$log.results"
  done
done
python3 - "$log.results" "$marked" $VARIANTS <<'PY'
import re, statistics, sys
path, marked, order = sys.argv[1], set(sys.argv[2].split()), sys.argv[3:]
times, hashes, bad = {}, set(), 0
for line in open(path):
    name = line.split()[0]
    fields = dict(re.findall(r'(\w+)=(\S+)', line))
    times.setdefault(name, []).append(float(fields['ns_per_msg']))
    hashes.add(fields['window_hash'])
    bad += ' MISMATCH ' in line
print(f"{'variant':<30}{'passes':>7}{'min':>10}{'median':>10}{'max':>10}   (ns per message)")
for name in order:
    values = sorted(times.get(name, []))
    if values:
        print(f"{name:<30}{len(values):>7}{values[0]:>10.2f}{statistics.median(values):>10.2f}{values[-1]:>10.2f}" + ("  ** NOT ALL ON HUGE PAGES" if name in marked else ""))
print("comparable pairs: rattle with cpp_rt16 and clang_rt16, rattle_rt32 with cpp_rt32 and clang_rt32 (look-ahead); rattle_nolook with cpp_rt16_blocks_nolook and clang_rt16_blocks_nolook (blocks, no look-ahead);")
print("                   cpp_rt16 and cpp_classic keep their look-ahead; cpp_ and clang_ rows differ only in the compiler")
print("hashes: all variants agree" if len(hashes) == 1 and not bad else f"HASHES DIFFER: {sorted(hashes)}, {bad} mismatching runs")
PY
rm -f "$log.results"
