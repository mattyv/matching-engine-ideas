#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# The market-data replay run set: real ES order flow through rt16blk, classicblk
# and the no-book floor, at several speeds, in three parts of the day. Usage:
#
#   scripts/replay_runset.sh OUT_DIR                 # timing runs (about 3 hours)
#   DRY_RUN=1 scripts/replay_runset.sh /tmp/x        # print every command, run nothing
#
# Data: the converter's output for two days (scripts/es_to_requests.py):
#   /home/matt/data/replay/es_2026-11-05.*   the busy day
#   /home/matt/data/replay/es_2026-11-24.*   a typical day
#
# Windows (UTC), chosen from the message counts per hour:
#   busy15  5 Nov 15:50:00-16:05:00   the busiest 15 minutes (1.83M requests)
#   busy1h  24 Nov 14:30:00-15:30:00  the busiest hour of the typical day (5.11M)
#   quiet1h 24 Nov 04:00:00-05:00:00  a quiet overnight hour
#                                     (197k; 22:00-23:00 is the daily halt, 1.8k)
# Speeds, and the gap cap that keeps the wall time sane (a gap between venue
# timestamps longer than the cap is cut to it before the speed divisor):
#   speed 1    max_gap=100us   real time, quiet stretches cut: 98 s, 299 s, 15 s
#   speed 10   max_gap=1ms     ten times faster: 35 s, 113 s, 77 s
#   speed max  no cap          back to back (throughput and service time)
# 1 ms at speed 1 would give 345 s and 1127 s for the two busy windows, past the
# 5 minute limit, so speed 1 uses 100 us; speed 10 can afford 1 ms.
#
# Each (window, speed) cell runs the three variants as separate processes, order
# rotated across the 5 passes, so no variant always runs first or last. Each run
# writes OUT_DIR/P<pass>_<window>_<speed>_<variant>.{txt,csv} plus .csv.hist.csv
# and .csv.bins.csv beside it.
#
# Estimated wall time (from untimed runs): per pass the timed windows add up to
# 3 variants x (224 s at speed 10 + 412 s at speed 1) = 1908 s, plus about 8 s
# of setup per run (calibration, the untimed whole-day pass, warm-up) x 27 runs =
# 216 s: about 35 minutes a pass, about 3 hours for 5 passes.
#
# Isolation: CPUs 2,14 are isolated and the harness runs on CPU 2. Whatever
# happens, the trap gives the CPUs back and restores the power profile (only if
# this script switched it on). The binary is copied into OUT_DIR/bin first.
# REPLAY_EXTRA is appended to every command line (for shape checks only).
set -u

OUT_DIR=${1:?usage: replay_runset.sh OUT_DIR}
DRY_RUN=${DRY_RUN:-0}
REPLAY_EXTRA=${REPLAY_EXTRA:-}
REPO=/home/matt/Code/matching-engine-ideas
DATA_DIR=/home/matt/data/replay
COMPACT_CORES=4-11,16-23
# PASSES=3 TRIM=1 is the short set (about 80 minutes): 3 passes and the busiest
# 15 minutes of 24 Nov instead of its busiest hour.
PASSES=${PASSES:-5}
TRIM=${TRIM:-0}

cd "$REPO" || exit 1
. scripts/toolchain.sh || exit 1  # the compilers (toolchain.mk)
. scripts/power_state.sh  # power_state: profile, mains, boost and clock, logged around each timed run
REAL_BIN=build/replay_bench

# name day from to
WINDOWS=(
  "busy15 2026-11-05 15:50:00 16:05:00"
  "busy1h 2026-11-24 14:30:00 15:30:00"
  "quiet1h 2026-11-24 04:00:00 05:00:00"
)
if [ "$TRIM" = 1 ]; then
  WINDOWS=(
    "busy15 2026-11-05 15:50:00 16:05:00"
    "busy15b 2026-11-24 14:30:00 14:45:00"
    "quiet1h 2026-11-24 04:00:00 05:00:00"
  )
fi
# name speed max_gap ("-" = none)
SPEEDS=(
  "s1 1 100us"
  "s10 10 1ms"
  "smax max -"
)
VARIANT_ORDERS=(
  "rt16blk classicblk noopblk"
  "classicblk noopblk rt16blk"
  "noopblk rt16blk classicblk"
  "classicblk rt16blk noopblk"
  "rt16blk noopblk classicblk"
)

run_cmd() {
  if [ "$DRY_RUN" = 1 ]; then echo "DRY: $*"; else "$@"; fi
}
FAILED_RUNS=0
log_line() {
  if [ "$DRY_RUN" = 1 ]; then echo "LOG: $*"; else echo "$*" >> "$OUT_DIR/run.log"; fi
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

# Every harness exit code goes in run.log; a non-zero one marks the run FAILED.
log_exit_code() {
  local code=$1 name=$2
  if [ "$code" = 0 ] && grep -q "MISMATCH" "$name" 2> /dev/null; then code=99; fi
  if [ "$code" != 0 ]; then
    FAILED_RUNS=$((FAILED_RUNS + 1))
    echo "FAILED exit $code $name" >> "$OUT_DIR/run.log"
  else
    echo "exit 0 $name" >> "$OUT_DIR/run.log"
  fi
}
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

# Counts user threads still allowed on the isolated CPUs (a handful is fine).
check_isolation() {
  local cpu_list=$1
  if [ "$DRY_RUN" = 1 ]; then echo "DRY: isolation check for CPUs $cpu_list"; return; fi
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
if [ ! -x "$REAL_BIN" ]; then
  echo "missing $REAL_BIN: build first (taskset -c $COMPACT_CORES make replay_bench)" >&2
  exit 1
fi
require_built_by_gcc "$REAL_BIN"  # refuses a binary a different compiler made
for entry in "${WINDOWS[@]}"; do
  read -r window_name day _ _ <<< "$entry"
  for suffix in req fills meta.json; do
    if [ ! -e "$DATA_DIR/es_$day.$suffix" ]; then
      echo "missing $DATA_DIR/es_$day.$suffix: convert the day first (scripts/es_to_requests.py)" >&2
      exit 1
    fi
  done
done

BIN_DIR="$OUT_DIR/bin"
BIN="$BIN_DIR/replay_bench"
if [ "$DRY_RUN" = 1 ]; then
  echo "DRY: mkdir -p $BIN_DIR; copy replay_bench into it"
  BIN=$REAL_BIN
else
  mkdir -p "$BIN_DIR" || exit 1
  cp "$REAL_BIN" "$BIN" || exit 1
fi

# ------------------------------------------------------------ always restore
POWERSWITCH_TURNED_ON=0
PROFILE_BEFORE=$(cat /sys/firmware/acpi/platform_profile)
restore_machine() {
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: trap: tuna include -c 2,14; powerswitch --performance off --restore-auto (only if this script turned it on)"
    return
  fi
  sudo -n /usr/bin/tuna include -c 2,14
  if [ "$POWERSWITCH_TURNED_ON" = 1 ]; then
    powerswitch --performance off --restore-auto > /dev/null
    echo "included, profile restored $(date +%T)" >> "$OUT_DIR/run.log"
  else
    echo "included, profile left as found $(date +%T)" >> "$OUT_DIR/run.log"
  fi
}
trap restore_machine EXIT

# ------------------------------------------------------------ run.log header
if [ "$DRY_RUN" != 1 ]; then mkdir -p "$OUT_DIR" || exit 1; fi
dirty=clean
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then dirty=dirty; fi
if [ "$PROFILE_BEFORE" != "performance" ] && [ "$DRY_RUN" != 1 ]; then
  POWERSWITCH_TURNED_ON=1
  powerswitch --performance on > /dev/null
else
  run_cmd powerswitch --performance on > /dev/null
fi
if [ "$DRY_RUN" != 1 ]; then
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
log_line "passes $PASSES extra '$REPLAY_EXTRA'"
log_line "binary $(sha256sum "$BIN" | cut -c1-16) replay_bench"
for entry in "${WINDOWS[@]}"; do
  read -r window_name day _ _ <<< "$entry"
  for suffix in req fills meta.json; do
    log_line "data $(sha256sum "$DATA_DIR/es_$day.$suffix" 2> /dev/null | cut -c1-16) es_$day.$suffix"
  done
done

# ------------------------------------------------------------ the runs
run_cmd sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
[ "$DRY_RUN" = 1 ] || sleep 3
check_isolation 2,14

for pass in $(seq 1 $PASSES); do
  order=${VARIANT_ORDERS[$((pass - 1))]}
  log_line "pass $pass order $order $(date +%T)"
  for window_entry in "${WINDOWS[@]}"; do
    read -r window_name day from_time to_time <<< "$window_entry"
    for speed_entry in "${SPEEDS[@]}"; do
      read -r speed_name speed gap <<< "$speed_entry"
      gap_arg=()
      [ "$gap" = "-" ] || gap_arg=(max_gap=$gap)
      for variant in $order; do
        stem="$OUT_DIR/P${pass}_${window_name}_${speed_name}_${variant}"
        log_power "before $(basename "$stem")" 2
        run_to "$stem.txt" \
          taskset -c 2 "$BIN" "$DATA_DIR/es_$day" variants=$variant from=$from_time to=$to_time \
          speed=$speed "${gap_arg[@]}" hist=1 csv="$stem.csv" $REPLAY_EXTRA
        log_power "after $(basename "$stem")" 2
      done
    done
  done
done
log_line "runs done $(date +%T)"
run_cmd sudo -n /usr/bin/tuna include -c 2,14
log_line "done $(date +%T) failed runs: $FAILED_RUNS"
[ "$DRY_RUN" = 1 ] || { [ "$FAILED_RUNS" = 0 ] || echo "$FAILED_RUNS run(s) FAILED: see run.log" >&2; }
