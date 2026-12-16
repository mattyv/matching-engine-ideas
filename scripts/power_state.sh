#!/bin/bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Source this file; it defines one function and runs nothing.
#
#   power_state LABEL [CPU]
#
# Prints one line saying what the machine was set to: the time, the label, the
# platform profile, mains power, boost, and the governor, energy preference and
# maximum clock of CPU (2 by default, the benchmark core). Example:
#
#   14:03:07 power before A_seed0_rt16blk profile=performance ac=1 boost=1 cpu2 governor=performance epp=performance max_khz=5157895
#
# If the profile is not "performance" or mains is not 1, a second line follows:
#
#   WARNING: power before A_seed0_rt16blk not on the performance profile and mains: do not compare these timings with others
#
# Every timing script calls it immediately before and after each timed run (never
# during one: it only reads a few files under /sys, but a reading must not
# overlap the timing). A run on the balanced profile or on battery looks like any
# other until you compare it, and then the gap gets blamed on the code. It
# reads and prints; it changes nothing. A file that cannot be read shows as
# "unknown". It lives in the scripts, not in the benchmarks, so the timed code
# is untouched.
#
# The line starts with the time, so nothing that parses the "commit", "ac",
# "platform_profile" or other keyed lines of a run.log will take it for one.
power_state() {
  local label=${1:-} cpu=${2:-2}
  local cpu_dir=/sys/devices/system/cpu/cpu$cpu/cpufreq
  local profile mains boost governor preference max_khz adapter
  profile=$(read_first_word /sys/firmware/acpi/platform_profile)
  mains=unknown
  for adapter in /sys/class/power_supply/AC*/online; do
    [ -r "$adapter" ] || continue
    mains=$(read_first_word "$adapter")
    break
  done
  boost=$(read_first_word /sys/devices/system/cpu/cpufreq/boost)
  governor=$(read_first_word "$cpu_dir/scaling_governor")
  preference=$(read_first_word "$cpu_dir/energy_performance_preference")
  max_khz=$(read_first_word "$cpu_dir/scaling_max_freq")
  echo "$(date +%T) power $label profile=$profile ac=$mains boost=$boost cpu$cpu governor=$governor epp=$preference max_khz=$max_khz"
  if [ "$profile" != "performance" ] || [ "$mains" != "1" ]; then
    echo "WARNING: power $label not on the performance profile and mains: do not compare these timings with others"
  fi
}

# The first word of a file, or "unknown" if it cannot be read.
read_first_word() {
  local word
  if [ -r "$1" ] && read -r word < "$1" 2> /dev/null && [ -n "$word" ]; then
    echo "${word%% *}"
  else
    echo unknown
  fi
}
