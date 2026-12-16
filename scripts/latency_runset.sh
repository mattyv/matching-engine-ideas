#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# The standard latency run set. Usage:
#
#   scripts/latency_runset.sh OUT_DIR                 # all sets, timing runs
#   SETS=A,D scripts/latency_runset.sh OUT_DIR        # only some sets
#   DRY_RUN=1 scripts/latency_runset.sh /tmp/x        # print every command, run nothing
#
# Then: .venv/bin/python scripts/report.py OUT_DIR
#
# Sets (500 books, amend=0.2, both mixes, 5 passes, variant order rotated per pass):
#   A  in-process service time (serialised lfence+rdtsc), seeds 0..4,
#      variants rt16blk, classicblk, noop. Files A_seedS_VARIANT.csv, plus
#      .bins.csv and .hist.csv beside each.
#   B  in-process load sweep, load=1M,2M,5M,10M,15M,20M, burst=1 and 100,
#      variants rt16blk, classicblk, noopblk (the no-book floor with the same
#      block loop as the engines), seed = pass number 1..5.
#      Files B_pP_VARIANT.csv.load.csv (+ .hist.csv).
#   C  Aeron IPC, load=1M,10M, burst=1,100,1000, variants rt16blk, classicblk,
#      noop, seed = pass number 1..5, same placement as results/aeron_local.
#      Files C_pP.csv (+ .hist.csv).
#   D  one UNTIMED run with the rt16 engine's counters on (stats=1), seed 0, on
#      the compact cores. Files D_stats_*; never read as latency.
#
# Isolation: A and B isolate CPUs 2,14 and run on CPU 2; C isolates 1-3,13-15
# (matcher 2, producer 3, media driver on compact CPU 5). Whatever happens, the
# trap gives the CPUs back and restores the power profile.
#
# The binaries must already be built (taskset -c 4-11,16-23 make lob_bench e2e;
# the compilers are named in toolchain.mk). They are copied into OUT_DIR/bin first, so a rebuild during
# the run cannot change what is measured, and their checksums go in run.log.
#
# BENCH_EXTRA="per=200 timed=50000" is appended to every harness command line:
# for a shape check on small data, never for a real run.
set -u

OUT_DIR=${1:?usage: latency_runset.sh OUT_DIR}
SETS=${SETS:-A,B,C,D}
DRY_RUN=${DRY_RUN:-0}
BENCH_EXTRA=${BENCH_EXTRA:-}
REPO=/home/matt/Code/matching-engine-ideas
COMPACT_CORES=4-11,16-23
BOOKS=500
AMEND=0.2
PASSES=5

cd "$REPO" || exit 1
# The compilers (toolchain.mk). E2E_CXX=g++-16 selects the end-to-end build made by that
# compiler; its media driver is in the Aeron build of the same compilers.
. scripts/toolchain.sh || exit 1
. scripts/power_state.sh  # power_state: profile, mains, boost and clock, logged around each timed run
REAL_BIN_LOB=build/lob_bench
REAL_BIN_E2E=$E2E_BIN
REAL_BIN_DRIVER=$AERON_PREFIX/bin/aeronmd

# ------------------------------------------------------------ small helpers
want_set() { [[ ",$SETS," == *",$1,"* ]]; }

# Everything the script runs goes through run_cmd, so DRY_RUN=1 shows it all.
run_cmd() {
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: $*"
  else
    "$@"
  fi
}
# Runs a harness with its output in a file: run_to FILE cmd args...
run_to() {
  local output_file=$1
  shift
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: $* > $output_file 2>&1"
  else
    "$@" > "$output_file" 2>&1
    log_exit_code $? "$output_file"
  fi
}
# Every harness exit code goes in run.log; a non-zero one marks the pass FAILED
# and the file name says which run. A failed pass is kept but must not be trusted.
FAILED_RUNS=0
log_exit_code() {
  local code=$1 name=$2
  # A harness can exit 0 and still have failed every run; its output says MISMATCH.
  if [ "$code" = 0 ] && grep -q "MISMATCH\|driver timeout" "$name" 2> /dev/null; then
    code=99
  fi
  if [ "$code" != 0 ]; then
    FAILED_RUNS=$((FAILED_RUNS + 1))
    echo "FAILED exit $code $name" >> "$OUT_DIR/run.log"
  else
    echo "exit 0 $name" >> "$OUT_DIR/run.log"
  fi
}
log_line() {
  if [ "$DRY_RUN" = 1 ]; then
    echo "LOG: $*"
  else
    echo "$*" >> "$OUT_DIR/run.log"
  fi
}

# The power state around every timed run (scripts/power_state.sh): the line goes in
# run.log, before the run starts and after it ends, never during it. Usage:
# log_power LABEL CPU (the CPU the timed code runs on).
log_power() {
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: power_state $1 $2 >> run.log"
  else
    power_state "$1" "$2" >> "$OUT_DIR/run.log"
  fi
}

# Variant orders, one per pass: each variant leads once or twice, none always
# last, and rt16blk/classicblk swap places between neighbouring passes.
VARIANT_ORDERS=(
  "rt16blk classicblk FLOOR"
  "classicblk FLOOR rt16blk"
  "FLOOR rt16blk classicblk"
  "classicblk rt16blk FLOOR"
  "rt16blk FLOOR classicblk"
)
# FLOOR is the no-book variant of the set: noop for A and C, noopblk for B.
order_for() {  # order_for PASS_INDEX FLOOR_NAME
  echo "${VARIANT_ORDERS[$1]//FLOOR/$2}"
}

# Counts user threads still allowed on the given CPUs after an isolate. A
# handful is fine (threads created after the isolate); a crowd is not. The
# result is logged. About 130 kernel workqueue threads always remain.
check_isolation() {
  local cpu_list=$1
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: isolation check for CPUs $cpu_list"
    return
  fi
  local result
  result=$(python3 -c "
import glob, sys
def parse_cpus(text):
    cpus = set()
    for part in text.split(','):
        first, _, last = part.partition('-')
        cpus.update(range(int(first), int(last or first) + 1))
    return cpus
isolated = parse_cpus(sys.argv[1])
user_threads = kernel_threads = 0
names = set()
for status_path in glob.glob('/proc/[0-9]*/task/[0-9]*/status'):
    try:
        fields = dict(line.split(':', 1) for line in open(status_path) if ':' in line)
        allowed = parse_cpus(fields['Cpus_allowed_list'].strip())
        is_kernel = open('/proc/' + status_path.split('/')[2] + '/cmdline', 'rb').read() == b''
    except Exception:
        continue
    if allowed & isolated and not allowed <= isolated:
        if is_kernel:
            kernel_threads += 1
        else:
            user_threads += 1
            names.add(fields['Name'].strip())
print('isolation check', sys.argv[1], ': user threads still allowed:', user_threads,
      sorted(names)[:8], ' (kernel threads:', kernel_threads, ')')
" "$cpu_list")
  log_line "$result"
}

# ------------------------------------------------------------ preflight
for binary in "$REAL_BIN_LOB" "$REAL_BIN_E2E" "$REAL_BIN_DRIVER"; do
  if [ ! -x "$binary" ]; then
    echo "missing $binary: build first (taskset -c $COMPACT_CORES make lob_bench e2e)" >&2
    exit 1
  fi
done
# Refuse binaries that a different compiler made than the one named now (printing who made them).
require_built_by_gcc "$REAL_BIN_LOB"
require_e2e_built_by_current

BIN_DIR="$OUT_DIR/bin"
LOB="$BIN_DIR/lob_bench"
E2E="$BIN_DIR/aeron_e2e"
# The media driver is NOT copied: it finds its shared libraries relative to its
# own location ($AERON_PREFIX/lib), so a copy cannot start (found 10 Dec: set C of
# the first real run had no driver and every row failed).
DRIVER=$REAL_BIN_DRIVER
if [ "$DRY_RUN" = 1 ]; then
  echo "DRY: mkdir -p $BIN_DIR; copy lob_bench and aeron_e2e into it"
  LOB=$REAL_BIN_LOB
  E2E=$REAL_BIN_E2E
else
  mkdir -p "$BIN_DIR" || exit 1
  cp "$REAL_BIN_LOB" "$LOB" && cp "$REAL_BIN_E2E" "$E2E" || exit 1
fi

# ------------------------------------------------------------ always restore
DRIVER_PID=""
AERON_DIR_NOW=""
POWERSWITCH_TURNED_ON=0
PROFILE_BEFORE=$(cat /sys/firmware/acpi/platform_profile)
restore_machine() {
  # The media driver and its /dev/shm directory first, whatever interrupted us.
  if [ "$DRY_RUN" != 1 ]; then
    if [ -n "$DRIVER_PID" ]; then
      kill "$DRIVER_PID" 2> /dev/null
      wait "$DRIVER_PID" 2> /dev/null
    fi
    if [ -n "$AERON_DIR_NOW" ]; then
      rm -rf "$AERON_DIR_NOW"
    fi
  fi
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: trap: tuna include -c 2,14; tuna include -c 1-3,13-15; powerswitch --performance off --restore-auto"
    return
  fi
  sudo -n /usr/bin/tuna include -c 2,14
  sudo -n /usr/bin/tuna include -c 1-3,13-15
  # Give the profile back only if this script was the one that switched it on.
  if [ "$POWERSWITCH_TURNED_ON" = 1 ]; then
    powerswitch --performance off --restore-auto > /dev/null
    echo "included, profile restored $(date +%T)" >> "$OUT_DIR/run.log"
  else
    echo "included, profile left as found $(date +%T)" >> "$OUT_DIR/run.log"
  fi
}
trap restore_machine EXIT

# ------------------------------------------------------------ run.log header
if [ "$DRY_RUN" != 1 ]; then
  mkdir -p "$OUT_DIR" || exit 1
fi
dirty=clean
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then dirty=dirty; fi
if [ "$PROFILE_BEFORE" != "performance" ] && [ "$DRY_RUN" != 1 ]; then
  POWERSWITCH_TURNED_ON=1
  powerswitch --performance on > /dev/null
else
  run_cmd powerswitch --performance on > /dev/null
  [ "$DRY_RUN" = 1 ] || POWERSWITCH_TURNED_ON=0
fi
if [ "$DRY_RUN" != 1 ]; then
  # A timing run in any other profile, or on battery, is not a timing run.
  profile=$(cat /sys/firmware/acpi/platform_profile)
  ac_online=$(cat /sys/class/power_supply/AC*/online | head -1)
  if [ "$profile" != "performance" ] || [ "$ac_online" != "1" ]; then
    echo "refusing to run: platform_profile=$profile ac=$ac_online (need performance and AC online)" >&2
    echo "refused: platform_profile=$profile ac=$ac_online" >> "$OUT_DIR/run.log"
    exit 1
  fi
fi
log_line "commit $(git rev-parse --short HEAD) $dirty"
log_line "platform_profile $(cat /sys/firmware/acpi/platform_profile)"
log_line "ac $(cat /sys/class/power_supply/AC*/online | head -1)"
log_line "cpu $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
log_line "date $(date '+%Y-%m-%d %H:%M:%S')"
log_line "sets $SETS"
log_line "books $BOOKS amend $AMEND passes $PASSES extra '$BENCH_EXTRA'"
log_line "lob_bench compiler $(cat "$REAL_BIN_LOB.compiler")"
log_line "aeron_e2e compilers $(tr '\n' ' ' < "$REAL_BIN_E2E.compiler")"
for binary in "$LOB" "$E2E" "$DRIVER"; do
  log_line "binary $(sha256sum "$binary" | cut -c1-16) $(basename "$binary")"
done

# ------------------------------------------------------------ A and B: in-process
if want_set A || want_set B; then
  run_cmd sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
  [ "$DRY_RUN" = 1 ] || sleep 3
  check_isolation 2,14

  if want_set A; then
    for pass in 0 1 2 3 4; do
      order=$(order_for "$pass" noop)
      log_line "A seed $pass order $order $(date +%T)"
      for variant in $order; do
        log_power "before A_seed${pass}_${variant}" 2
        run_to "$OUT_DIR/A_seed${pass}_${variant}.txt" \
          taskset -c 2 "$LOB" $BOOKS amend=$AMEND seed=$pass hist=1 only=$variant \
          csv="$OUT_DIR/A_seed${pass}_${variant}.csv" $BENCH_EXTRA
        log_power "after A_seed${pass}_${variant}" 2
      done
    done
    log_line "A done $(date +%T)"
  fi

  if want_set B; then
    for pass in 1 2 3 4 5; do
      order=$(order_for "$((pass - 1))" noopblk)
      log_line "B pass $pass order $order $(date +%T)"
      for variant in $order; do
        log_power "before B_p${pass}_${variant}" 2
        run_to "$OUT_DIR/B_p${pass}_${variant}.txt" \
          taskset -c 2 "$LOB" $BOOKS amend=$AMEND seed=$pass hist=1 only=$variant \
          load=1M,2M,5M,10M,15M,20M burst=1,100 \
          csv="$OUT_DIR/B_p${pass}_${variant}.csv" $BENCH_EXTRA
        log_power "after B_p${pass}_${variant}" 2
      done
    done
    log_line "B done $(date +%T)"
  fi
  run_cmd sudo -n /usr/bin/tuna include -c 2,14
fi

# ------------------------------------------------------------ C: Aeron
if want_set C; then
  run_cmd sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
  [ "$DRY_RUN" = 1 ] || sleep 3
  check_isolation 1,2,3,13,14,15
  for pass in 1 2 3 4 5; do
    order=$(order_for "$((pass - 1))" noop)
    only_list=${order// /,}
    log_line "C pass $pass order $only_list $(date +%T)"
    aeron_dir=/dev/shm/aeron-runset-$pass
    AERON_DIR_NOW=$aeron_dir
    run_cmd rm -rf "$aeron_dir"
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: AERON_DIR=$aeron_dir AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 5 $DRIVER &"
      driver_pid=0
    else
      AERON_DIR=$aeron_dir AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
        AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 \
        taskset -c 5 "$DRIVER" >> "$OUT_DIR/aeronmd.log" 2>&1 &
      driver_pid=$!
      DRIVER_PID=$driver_pid
      sleep 1
      if [ ! -e "$aeron_dir/cnc.dat" ]; then
        log_line "FAILED media driver did not start (no $aeron_dir/cnc.dat); see aeronmd.log"
        FAILED_RUNS=$((FAILED_RUNS + 1))
      fi
    fi
    # The e2e process pins its own threads: matcher 2, producer 3, conductors 6/7, parent 8.
    # The power state is read for the matcher's CPU (2), before the run and after it.
    log_power "before C_p${pass}" 2
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: AERON_DIR=$aeron_dir taskset -c 0-23 $E2E $BOOKS load=1M,10M burst=1,100,1000 amend=$AMEND seed=$pass hist=1 only=$only_list csv=$OUT_DIR/C_p${pass}.csv $BENCH_EXTRA > $OUT_DIR/C_p${pass}.txt 2>&1"
      log_power "after C_p${pass}" 2
    else
      AERON_DIR=$aeron_dir taskset -c 0-23 "$E2E" $BOOKS load=1M,10M burst=1,100,1000 \
        amend=$AMEND seed=$pass hist=1 only=$only_list \
        csv="$OUT_DIR/C_p${pass}.csv" $BENCH_EXTRA > "$OUT_DIR/C_p${pass}.txt" 2>&1
      log_exit_code $? "$OUT_DIR/C_p${pass}.txt"
      log_power "after C_p${pass}" 2
      kill "$driver_pid" 2> /dev/null
      wait "$driver_pid" 2> /dev/null
      rm -rf "$aeron_dir"
      DRIVER_PID=""
      AERON_DIR_NOW=""
    fi
  done
  log_line "C done $(date +%T)"
  run_cmd sudo -n /usr/bin/tuna include -c 1-3,13-15
fi

# ------------------------------------------------------------ D: stats, untimed
if want_set D; then
  log_line "D stats run (untimed, compact cores) $(date +%T)"
  run_to "$OUT_DIR/D_stats_seed0.txt" \
    taskset -c $COMPACT_CORES "$LOB" $BOOKS amend=$AMEND seed=0 stats=1 only=rt16blk \
    csv="$OUT_DIR/D_stats_seed0.csv" $BENCH_EXTRA
  log_line "D done $(date +%T)"
fi

log_line "done $(date +%T) failed runs: $FAILED_RUNS"
[ "$DRY_RUN" = 1 ] || { [ "$FAILED_RUNS" = 0 ] || echo "$FAILED_RUNS run(s) FAILED: see run.log" >&2; }
