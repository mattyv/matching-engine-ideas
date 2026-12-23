#!/bin/bash
# Five engines in one harness, three workloads; run from the tree's root on the perf box.
cd ~/benchmarks/five-final2-20261223 || exit 1
export GXX=/opt/rh/gcc-toolset-16/root/usr/bin/g++ RATTLE_BIN=$PWD/rattle16 RATTLE32_BIN=$PWD/rattle32 CORE=4 PASSES=5 OUT=$PWD/rout
export CLOCK=$1; R=$PWD/results_$1; mkdir -p $R
FIVE="cpp_rt16 cpp_rt32 rattle rattle_rt32 cpp_classic"; BIG="cpp_rt16_wide cpp_rt32 rattle_rt32 cpp_classic"
state() { echo "$1 $(date '+%F %T') $(uname -r) thp $(cat /sys/kernel/mm/transparent_hugepage/enabled) gov $(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle $(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) huge $(awk '/HugePages_(Total|Free)/{printf "%s ",$2}' /proc/meminfo) load $(cut -d' ' -f1-3 /proc/loadavg)"; }
one() { local name=$1; shift; state "before $name"; env "$@" bash rattle/replay/run.sh > $R/$name.txt 2>&1; echo "$name exit $?"; state "after $name"; }
{
echo "latency clock=$CLOCK"
echo "mitigations=$(grep -q mitigations=off /proc/cmdline && echo off || echo on) check_interval=$(cat /sys/devices/system/machinecheck/machinecheck4/check_interval)"
one es VARIANTS="$FIVE" DATA=$HOME/data/replay/es_2026-11-24
one books500 VARIANTS="$FIVE" DATA=$PWD/rout/books1 INSTRUMENTS=500
one big500 VARIANTS="$BIG" DATA=$PWD/rout/books1big INSTRUMENTS=500
one es_lat LAT=1 VARIANTS="$FIVE" DATA=$HOME/data/replay/es_2026-11-24
one books500_lat LAT=1 VARIANTS="$FIVE" DATA=$PWD/rout/books1 INSTRUMENTS=500
one big500_lat LAT=1 VARIANTS="$BIG" DATA=$PWD/rout/books1big INSTRUMENTS=500
echo "queue finished"
} > $R/run.log 2>&1
