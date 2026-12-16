#!/bin/bash
# Logs the power state every 10 s until run.sh (its process id is $1) ends. Started by hand part way
# through the first run, at pass 3; runs on a compact core.
while kill -0 "$1" 2> /dev/null; do
  echo "$(date +%T) profile=$(cat /sys/firmware/acpi/platform_profile) ac=$(cat /sys/class/power_supply/AC*/online | head -1) cpu2_governor=$(cat /sys/devices/system/cpu/cpu2/cpufreq/scaling_governor) cpu2_preference=$(cat /sys/devices/system/cpu/cpu2/cpufreq/energy_performance_preference) cpu2_max_khz=$(cat /sys/devices/system/cpu/cpu2/cpufreq/scaling_max_freq) boost=$(cat /sys/devices/system/cpu/cpufreq/boost 2> /dev/null || echo unknown)"
  sleep 10
done
