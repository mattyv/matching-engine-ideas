#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Source this file; it defines variables and functions and runs nothing.
#
# The timing scripts (latency_runset.sh, replay_runset.sh) run on two machines that
# differ in cores, isolation and power control. Everything that differs lives here,
# so the scripts themselves name no core, no power tool and no path of either machine.
#
#   laptop  ThinkPad P14s Gen 6, Ryzen AI 9 HX PRO 370 (Zen 5, AVX-512). Timing core 2.
#           Isolation with sudo tuna (no password), power with powerswitch, AC checked.
#   box     Dell OptiPlex SFF Plus 7010, Core i7-13700 (AVX2). Timing core 4.
#           No password-free sudo, so nothing is isolated: CPUs 4-6 are tickless
#           (nohz_full=4-6) and the script refuses to run if that has changed. No battery,
#           no platform profile, no powerswitch: the governor and turbo are checked instead.
#           Compilers come from the environment (CXX_BENCH or GXX, CLANGXX, CLANG), for example
#           GXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++ (scripts/toolchain.sh reads them).
#
# The machine is chosen from the model name in /proc/cpuinfo. MACHINE=laptop or
# MACHINE=box overrides it (for example MACHINE=box DRY_RUN=1 on the laptop prints what
# the box would run, and reads no file that only the box has). An unknown CPU stops the
# script with a message instead of guessing.
#
#   . scripts/machine.sh || exit 1
#
# Variables it sets (the same names on both machines):
#   MACHINE               laptop or box
#   MACHINE_NAME          the computer, for the report
#   MACHINE_CPU           the processor, for the report
#   BENCH_CORE            the core the timed code runs on (the matcher, in Aeron runs)
#   AERON_DRIVER_CORE     the core of Aeron's media driver
#   AERON_DIR_ROOT        the folder that holds Aeron's files (its log buffers) during a run
#   AERON_DRIVER_SETTINGS media driver settings (NAME=value words) that this folder needs
#   AERON_CORE_ARGS       words added to the aeron_e2e command line (empty where its defaults fit)
#   AERON_PROCESS_MASK    the CPUs the aeron_e2e process may use; it pins its own threads inside it
#   SPARE_CORES           cores for builds and for untimed runs (set D); never the timing cores
#   SPARE_CORES_NAME      what to call them in run.log (the laptop's are the compact cores)
#
# Functions that need the calling script to define DRY_RUN, OUT_DIR and log_line
# (log_line TEXT adds a line to OUT_DIR/run.log, or prints it under DRY_RUN=1):
#   machine_remember_state    call once, before the trap is set: remembers what to give back
#   machine_prepare           get the machine ready and refuse to go on if it is not fit to time on
#   machine_log_header        the machine, power and CPU lines of run.log
#   machine_isolate SET       SET is inprocess (the timing core) or aeron (all the cores of the Aeron run)
#   machine_release SET       the reverse of machine_isolate
#   machine_log_state LABEL   one state line in run.log; call before and after each timed run, never during
#   machine_restore "SETS" [NOTE]   the last step of the exit trap: release everything this script took
. "$(dirname "${BASH_SOURCE[0]}")/power_state.sh"  # power_state and read_first_word

# What the box must look like. Both are read from /sys; CPUs 4-6 are the tickless ones.
BOX_NOHZ_FULL=4-6

_machine_choose() {
  local requested=${MACHINE:-} model
  model=$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')
  if [ -z "$requested" ]; then
    case $model in
      *"Ryzen AI 9 HX PRO 370"*) requested=laptop ;;
      *"i7-13700"*) requested=box ;;
      *)
        echo "unknown CPU '$model': set MACHINE=laptop or MACHINE=box (scripts/machine.sh)" >&2
        return 1
        ;;
    esac
  fi
  case $requested in
    laptop)
      MACHINE=laptop
      MACHINE_NAME="ThinkPad P14s Gen 6"
      MACHINE_CPU="Ryzen AI 9 HX PRO 370"
      BENCH_CORE=2
      AERON_DRIVER_CORE=5
      AERON_DIR_ROOT=/dev/shm
      AERON_DRIVER_SETTINGS=""
      AERON_CORE_ARGS=""  # aeron_e2e's own defaults: matcher 2, producer 3, client threads 6 and 7
      AERON_PROCESS_MASK=0-23
      SPARE_CORES=4-11,16-23
      SPARE_CORES_NAME="compact cores"
      ;;
    box)
      MACHINE=box
      MACHINE_NAME="Dell OptiPlex SFF Plus 7010"
      MACHINE_CPU="Core i7-13700"
      BENCH_CORE=4
      AERON_DRIVER_CORE=8
      # A hugetlbfs mount of the benchmark login, so the log buffers are on reserved 2 MiB
      # pages. It always reports 0 bytes free, so the driver's own space check must be off.
      AERON_DIR_ROOT=/mnt/bench-hugepages
      AERON_DRIVER_SETTINGS="AERON_FILE_PAGE_SIZE=2097152 AERON_PERFORM_STORAGE_CHECKS=false"
      AERON_CORE_ARGS="mcore=4 pcore=5 ccore=9"  # matcher 4, producer 5, client threads 9 and 10
      AERON_PROCESS_MASK=0-15
      SPARE_CORES=8-15
      SPARE_CORES_NAME="cores 8-15"
      ;;
    *)
      echo "MACHINE=$requested: expected laptop or box" >&2
      return 1
      ;;
  esac
}
_machine_choose || return 1

# The CPUs of an isolation set, as tuna wants them (laptop only). A set is one
# group of cores isolated together: inprocess is the timing core and its SMT
# sibling; aeron is matcher, producer and a reader with their siblings.
_machine_cpus() {  # _machine_cpus SET
  case $1 in
    inprocess) echo 2,14 ;;
    aeron) echo 1-3,13-15 ;;
  esac
}
# The same CPUs written out one by one, for the isolation check.
_machine_cpus_listed() {
  case $1 in
    inprocess) echo 2,14 ;;
    aeron) echo 1,2,3,13,14,15 ;;
  esac
}

# Prints "isolation check CPUS : user threads still allowed: N [names] (kernel threads: M)" in
# run.log. After an isolate a handful of user threads is fine (threads created after the
# isolate step); a crowd is not. About 130 kernel workqueue threads always remain.
_machine_check_isolation() {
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

# What the laptop's profile was when the script started; the script gives it back only
# if it was the one that switched it on.
POWERSWITCH_TURNED_ON=0
PROFILE_BEFORE=
machine_remember_state() {
  if [ "$MACHINE" = laptop ]; then
    PROFILE_BEFORE=$(cat /sys/firmware/acpi/platform_profile)
  fi
}

# Laptop: put the machine on the performance profile (if it was not) and refuse unless it
# is on that profile and on mains. Box: refuse unless CPUs 4-6 are still the tickless ones,
# CPU 4 runs the performance governor and turbo is allowed. A refusal goes to stderr and
# to run.log, and the function returns 1.
machine_prepare() {
  local profile ac_online governor no_turbo nohz_full
  if [ "$MACHINE" = laptop ]; then
    if [ "$DRY_RUN" != 1 ]; then
      # Switch it on only if it was not (and then give it back); a run that finds it on
      # still asks for it once more, which changes nothing.
      [ "$PROFILE_BEFORE" = "performance" ] || POWERSWITCH_TURNED_ON=1
      powerswitch --performance on > /dev/null
      # A timing run in any other profile, or on battery, is not a timing run.
      profile=$(cat /sys/firmware/acpi/platform_profile)
      ac_online=$(cat /sys/class/power_supply/AC*/online | head -1)
      if [ "$profile" != "performance" ] || [ "$ac_online" != "1" ]; then
        echo "refusing to run: platform_profile=$profile ac=$ac_online (need performance and AC online)" >&2
        echo "refused: platform_profile=$profile ac=$ac_online" >> "$OUT_DIR/run.log"
        return 1
      fi
    fi
  else
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: check nohz_full is exactly $BOX_NOHZ_FULL, CPU $BENCH_CORE governor is performance, no_turbo is 0"
      return 0
    fi
    nohz_full=$(read_first_word /sys/devices/system/cpu/nohz_full)
    governor=$(read_first_word /sys/devices/system/cpu/cpu$BENCH_CORE/cpufreq/scaling_governor)
    no_turbo=$(read_first_word /sys/devices/system/cpu/intel_pstate/no_turbo)
    if [ "$nohz_full" != "$BOX_NOHZ_FULL" ] || [ "$governor" != "performance" ] || [ "$no_turbo" != "0" ]; then
      echo "refusing to run: nohz_full=$nohz_full (need $BOX_NOHZ_FULL) governor=$governor (need performance) no_turbo=$no_turbo (need 0)" >&2
      echo "refused: nohz_full=$nohz_full governor=$governor no_turbo=$no_turbo" >> "$OUT_DIR/run.log"
      return 1
    fi
  fi
}

# The lines of run.log that say what the machine is and how it is set: the "machine NAME,
# CPU, core N" line that scripts/report.py reads, then the power or tickless settings, then
# the CPU model as the kernel names it. (The caller writes the commit line before and the
# date after.)
machine_log_header() {
  log_line "machine $MACHINE_NAME, $MACHINE_CPU, core $BENCH_CORE"
  if [ "$MACHINE" = laptop ]; then
    log_line "platform_profile $(cat /sys/firmware/acpi/platform_profile)"
    log_line "ac $(cat /sys/class/power_supply/AC*/online | head -1)"
  elif [ "$DRY_RUN" = 1 ]; then
    log_line "governor, no_turbo, nohz_full: not read in a dry run"
  else
    log_line "governor $(read_first_word /sys/devices/system/cpu/cpu$BENCH_CORE/cpufreq/scaling_governor)"
    log_line "no_turbo $(read_first_word /sys/devices/system/cpu/intel_pstate/no_turbo)"
    log_line "nohz_full $(read_first_word /sys/devices/system/cpu/nohz_full)"
  fi
  log_line "cpu $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
}

# One line saying how the box was set, and a WARNING line if it is not fit to time on.
# Example:
#   14:03:07 state before A_seed0_rt16blk governor=performance epp=performance no_turbo=0 nohz_full=4-6 throttled=0/0 load=0.02 swapfree_kb=8388604
# throttled is CPU 4's thermal-throttle count for the core and then the package: if it grows
# between the "before" and "after" lines of a run, the CPU slowed itself down during it.
box_state() {  # box_state LABEL
  local label=$1 cpu_dir=/sys/devices/system/cpu
  local governor preference no_turbo nohz_full core_throttle package_throttle load swap_free
  governor=$(read_first_word $cpu_dir/cpu$BENCH_CORE/cpufreq/scaling_governor)
  preference=$(read_first_word $cpu_dir/cpu$BENCH_CORE/cpufreq/energy_performance_preference)
  no_turbo=$(read_first_word $cpu_dir/intel_pstate/no_turbo)
  nohz_full=$(read_first_word $cpu_dir/nohz_full)
  core_throttle=$(read_first_word $cpu_dir/cpu$BENCH_CORE/thermal_throttle/core_throttle_count)
  package_throttle=$(read_first_word $cpu_dir/cpu$BENCH_CORE/thermal_throttle/package_throttle_count)
  load=$(read_first_word /proc/loadavg)
  swap_free=$(awk '/^SwapFree:/ {print $2}' /proc/meminfo 2> /dev/null)
  echo "$(date +%T) state $label governor=$governor epp=$preference no_turbo=$no_turbo nohz_full=$nohz_full throttled=$core_throttle/$package_throttle load=$load swapfree_kb=${swap_free:-unknown}"
  if [ "$governor" != "performance" ] || [ "$no_turbo" != "0" ] || [ "$nohz_full" != "$BOX_NOHZ_FULL" ]; then
    echo "WARNING: state $label not on the performance governor with turbo and nohz_full=$BOX_NOHZ_FULL: do not compare these timings with others"
  fi
}

# The state line (laptop: scripts/power_state.sh; box: box_state above) goes in run.log,
# before a run starts and after it ends, never during it.
machine_log_state() {  # machine_log_state LABEL
  if [ "$MACHINE" = laptop ]; then
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: power_state $1 $BENCH_CORE >> run.log"
    else
      power_state "$1" "$BENCH_CORE" >> "$OUT_DIR/run.log"
    fi
  elif [ "$DRY_RUN" = 1 ]; then
    echo "DRY: box_state $1 >> run.log"
  else
    box_state "$1" >> "$OUT_DIR/run.log"
  fi
}

# Laptop: move everything else off the cores of SET, then count what is still allowed there.
# Box: nothing to do (no password-free sudo); the tickless CPUs were checked in machine_prepare.
machine_isolate() {  # machine_isolate SET
  if [ "$MACHINE" = laptop ]; then
    local cpus
    cpus=$(_machine_cpus "$1")
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: sudo -n /usr/bin/tuna isolate -c $cpus"
    else
      sudo -n /usr/bin/tuna isolate -c "$cpus" || return 1
      sleep 3
    fi
    _machine_check_isolation "$(_machine_cpus_listed "$1")"
  else
    log_line "isolation none (box): CPUs $BOX_NOHZ_FULL are tickless, nothing else is moved"
  fi
}

# Laptop: give the cores of SET back to the desktop.
machine_release() {  # machine_release SET
  [ "$MACHINE" = laptop ] || return 0
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY: sudo -n /usr/bin/tuna include -c $(_machine_cpus "$1")"
  else
    sudo -n /usr/bin/tuna include -c "$(_machine_cpus "$1")"
  fi
}

# The end of the exit trap: give back every set this script may have isolated (SETS, for
# example "inprocess aeron") and the power profile if this script switched it. Safe to call
# when nothing was isolated. NOTE only changes the text shown under DRY_RUN=1.
machine_restore() {  # machine_restore "SETS" [NOTE]
  local sets=$1 note=${2:-} set_name text="trap:"
  if [ "$MACHINE" = box ]; then
    if [ "$DRY_RUN" = 1 ]; then
      echo "DRY: trap: nothing to restore (box)"
    else
      echo "nothing to restore (box: no isolation, no profile change) $(date +%T)" >> "$OUT_DIR/run.log"
    fi
    return
  fi
  if [ "$DRY_RUN" = 1 ]; then
    for set_name in $sets; do
      text="$text tuna include -c $(_machine_cpus "$set_name");"
    done
    echo "DRY: $text powerswitch --performance off --restore-auto$note"
    return
  fi
  for set_name in $sets; do
    sudo -n /usr/bin/tuna include -c "$(_machine_cpus "$set_name")"
  done
  # Give the profile back only if this script was the one that switched it on.
  if [ "$POWERSWITCH_TURNED_ON" = 1 ]; then
    powerswitch --performance off --restore-auto > /dev/null
    echo "included, profile restored $(date +%T)" >> "$OUT_DIR/run.log"
  else
    echo "included, profile left as found $(date +%T)" >> "$OUT_DIR/run.log"
  fi
}
