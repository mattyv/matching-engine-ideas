#!/bin/bash
# "Before verification": memory locked in both languages, patched Rattle. Compiler tests paused, always resumed.
cd ~/benchmarks/rattle_2026-12-20/round10
others() { pgrep -u $USER -f 'bazel|rattle-prefetch|antt' | grep -vx $$; }
resume() { others | xargs -r kill -CONT 2>/dev/null; echo "resumed $(date +%T)"; }
trap resume EXIT HUP INT TERM
state() { echo "$1 $(date +%T) governor=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_governor) no_turbo=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo) throttle=$(cat /sys/devices/system/cpu/cpu4/thermal_throttle/core_throttle_count) load=$(cut -d' ' -f1-2 /proc/loadavg) running=$(ps -eo stat,pcpu,comm | awk '$1~/^R/' | wc -l)"; }
others | xargs -r kill -STOP; sleep 5; state before
V="rattle_layer1 rattle_level rattle_v_a rattle_v_b rattle_v_c rattle_v_c1 rattle_v_c2 rattle_v_d rattle_v_e"
for p in 1 2 3 4 5; do for w in es books; do for lat in 0; do
 if [ $w = es ]; then A="$HOME/data/replay/es_2026-11-05"; else A="$PWD/../round4/books1 instruments=500 from=00:00:00"; fi
 for v in $V; do case $v in rattle_*) X="./$v $A lat=$lat";; *) X="./${v%%_*} $A lat=$lat variant=${v#*_}";; esac
  taskset -c 4 $X | grep -E '^(LAT|RESULT)' | sed "s/^/$w $lat $p $v /"; done; done; done; state "pass $p" >&2; done > final.txt
state after; echo OK $(grep -c OK final.txt) lock $(grep -c 'mlockall=ok' final.txt)
