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
#      the spare cores (the compact cores on the laptop). Files D_stats_*; never read as latency.
#
# Machine: scripts/machine.sh picks the laptop or the performance box (MACHINE=laptop
# or MACHINE=box overrides) and holds every core number and power or isolation step.
# On the laptop A and B isolate CPUs 2,14 and run on CPU 2; C isolates 1-3,13-15
# (matcher 2, producer 3, media driver on compact CPU 5). Whatever happens, the
# trap gives the CPUs back and restores the power profile. On the box nothing is
# isolated (no password-free sudo): the matcher runs on CPU 4, and the script
# refuses to run unless CPUs 4-6 are still the tickless ones.
#
# The binaries must already be built (taskset -c SPARE_CORES make lob_bench e2e,
# the spare cores of machine.sh; the compilers are named in toolchain.mk). They are copied into OUT_DIR/bin first, so a rebuild during
# the run cannot change what is measured, and their checksums go in run.log.
#
# BENCH_EXTRA="per=200 timed=50000" is appended to every harness command line:
# for a shape check on small data, never for a real run.
set -u

OUT_DIR=${1:?usage: latency_runset.sh OUT_DIR}
SETS=${SETS:-A,B,C,D}
DRY_RUN=${DRY_RUN:-0}
BENCH_EXTRA=${BENCH_EXTRA:-}
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BOOKS=500
AMEND=0.2
PASSES=5

cd "$REPO" || exit 1
. scripts/machine.sh || exit 1  # the cores, isolation and power steps of this machine
# The compilers (toolchain.mk). E2E_CXX=g++-16 selects the end-to-end build made by that
# compiler; its media driver is in the Aeron build of the same compilers.
. scripts/toolchain.sh || exit 1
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
  # The harness warns when an engine or an input array missed the huge pages.
  if grep -q "^ *WARNING: " "$name" 2> /dev/null; then
    echo "SMALL PAGES in $name: see its WARNING lines" >> "$OUT_DIR/run.log"
  fi
}
log_line() {
  if [ "$DRY_RUN" = 1 ]; then
    echo "LOG: $*"
  else
    echo "$*" >> "$OUT_DIR/run.log"
  fi
}

# The machine's state around every timed run (machine_log_state in scripts/machine.sh): the
# line goes in run.log, before the run starts and after it ends, never during it.
# Usage: log_power LABEL (the timed code runs on the machine's timing core).
log_power() {
  machine_log_state "$1"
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

# ------------------------------------------------------------ preflight
for binary in "$REAL_BIN_LOB" "$REAL_BIN_E2E" "$REAL_BIN_DRIVER"; do
  if [ ! -x "$binary" ]; then
    echo "missing $binary: build first (taskset -c $SPARE_CORES make lob_bench e2e)" >&2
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
machine_remember_state
restore_machine() {
  # The media driver and its directory first, whatever interrupted us.
  if [ "$DRY_RUN" != 1 ]; then
    if [ -n "$DRIVER_PID" ]; then
      kill "$DRIVER_PID" 2> /dev/null
      wait "$DRIVER_PID" 2> /dev/null
    fi
    if [ -n "$AERON_DIR_NOW" ]; then
      rm -rf "$AERON_DIR_NOW"
    fi
  fi
  machine_restore "inprocess aeron"
}
trap restore_machine EXIT

# ------------------------------------------------------------ run.log header
if [ "$DRY_RUN" != 1 ]; then
  mkdir -p "$OUT_DIR" || exit 1
fi
dirty=clean
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then dirty=dirty; fi
machine_prepare || exit 1
log_line "commit $(git rev-parse --short HEAD) $dirty"
machine_log_header
log_line "date $(date '+%Y-%m-%d %H:%M:%S')"
log_line "sets $SETS"
log_line "books $BOOKS amend $AMEND passes $PASSES extra '$BENCH_EXTRA'"
log_line "lob_bench compiler $(tr '\n' ' ' < "$REAL_BIN_LOB.compiler")"
log_line "aeron_e2e compilers $(tr '\n' ' ' < "$REAL_BIN_E2E.compiler")"
for binary in "$LOB" "$E2E" "$DRIVER"; do
  log_line "binary $(sha256sum "$binary" | cut -c1-16) $(basename "$binary")"
done

# ------------------------------------------------------------ A and B: in-process
if want_set A || want_set B; then
  machine_isolate inprocess || exit 1

  if want_set A; then
    for pass in 0 1 2 3 4; do
      order=$(order_for "$pass" noop)
      log_line "A seed $pass order $order $(date +%T)"
      for variant in $order; do
        log_power "before A_seed${pass}_${variant}"
        run_to "$OUT_DIR/A_seed${pass}_${variant}.txt" \
          taskset -c $BENCH_CORE "$LOB" $BOOKS amend=$AMEND seed=$pass hist=1 only=$variant \
          csv="$OUT_DIR/A_seed${pass}_${variant}.csv" $BENCH_EXTRA
        log_power "after A_seed${pass}_${variant}"
      done
    done
    log_line "A done $(date +%T)"
  fi

  if want_set B; then
    for pass in 1 2 3 4 5; do
      order=$(order_for "$((pass - 1))" noopblk)
      log_line "B pass $pass order $order $(date +%T)"
      for variant in $order; do
        log_power "before B_p${pass}_${variant}"
        run_to "$OUT_DIR/B_p${pass}_${variant}.txt" \
          taskset -c $BENCH_CORE "$LOB" $BOOKS amend=$AMEND seed=$pass hist=1 only=$variant \
          load=1M,2M,5M,10M,15M,20M burst=1,100 \
          csv="$OUT_DIR/B_p${pass}_${variant}.csv" $BENCH_EXTRA
        log_power "after B_p${pass}_${variant}"
      done
    done
    log_line "B done $(date +%T)"
  fi
  machine_release inprocess
fi

# ------------------------------------------------------------ C: Aeron
if want_set C; then
  machine_isolate aeron || exit 1
  for pass in 1 2 3 4 5; do
    order=$(order_for "$((pass - 1))" noop)
    only_list=${order// /,}
    log_line "C pass $pass order $only_list $(date +%T)"
    aeron_dir=$AERON_DIR_ROOT/aeron-runset-$pass
    AERON_DIR_NOW=$aeron_dir
    run_cmd rm -rf "$aeron_dir"
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: AERON_DIR=$aeron_dir AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 ${AERON_DRIVER_SETTINGS:+$AERON_DRIVER_SETTINGS }taskset -c $AERON_DRIVER_CORE $DRIVER &"
      driver_pid=0
    else
      env AERON_DIR=$aeron_dir AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true \
        AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 $AERON_DRIVER_SETTINGS \
        taskset -c $AERON_DRIVER_CORE "$DRIVER" >> "$OUT_DIR/aeronmd.log" 2>&1 &
      driver_pid=$!
      DRIVER_PID=$driver_pid
      sleep 1
      if [ ! -e "$aeron_dir/cnc.dat" ]; then
        log_line "FAILED media driver did not start (no $aeron_dir/cnc.dat); see aeronmd.log"
        FAILED_RUNS=$((FAILED_RUNS + 1))
      fi
    fi
    # The e2e process pins its own threads inside its mask (the cores come from machine.sh:
    # on the laptop its defaults, on the box mcore, pcore and ccore). The state is read for
    # the timing core, which is the matcher's, before the run and after it.
    log_power "before C_p${pass}"
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: AERON_DIR=$aeron_dir taskset -c $AERON_PROCESS_MASK $E2E $BOOKS ${AERON_CORE_ARGS:+$AERON_CORE_ARGS }load=1M,10M burst=1,100,1000 amend=$AMEND seed=$pass hist=1 only=$only_list csv=$OUT_DIR/C_p${pass}.csv $BENCH_EXTRA > $OUT_DIR/C_p${pass}.txt 2>&1"
      log_power "after C_p${pass}"
    else
      AERON_DIR=$aeron_dir taskset -c $AERON_PROCESS_MASK "$E2E" $BOOKS $AERON_CORE_ARGS load=1M,10M burst=1,100,1000 \
        amend=$AMEND seed=$pass hist=1 only=$only_list \
        csv="$OUT_DIR/C_p${pass}.csv" $BENCH_EXTRA > "$OUT_DIR/C_p${pass}.txt" 2>&1
      log_exit_code $? "$OUT_DIR/C_p${pass}.txt"
      log_power "after C_p${pass}"
      kill "$driver_pid" 2> /dev/null
      wait "$driver_pid" 2> /dev/null
      rm -rf "$aeron_dir"
      DRIVER_PID=""
      AERON_DIR_NOW=""
    fi
  done
  log_line "C done $(date +%T)"
  machine_release aeron
fi

# ------------------------------------------------------------ D: stats, untimed
if want_set D; then
  log_line "D stats run (untimed, $SPARE_CORES_NAME) $(date +%T)"
  run_to "$OUT_DIR/D_stats_seed0.txt" \
    taskset -c $SPARE_CORES "$LOB" $BOOKS amend=$AMEND seed=0 stats=1 only=rt16blk \
    csv="$OUT_DIR/D_stats_seed0.csv" $BENCH_EXTRA
  log_line "D done $(date +%T)"
fi

log_line "done $(date +%T) failed runs: $FAILED_RUNS"
[ "$DRY_RUN" = 1 ] || { [ "$FAILED_RUNS" = 0 ] || echo "$FAILED_RUNS run(s) FAILED: see run.log" >&2; }
