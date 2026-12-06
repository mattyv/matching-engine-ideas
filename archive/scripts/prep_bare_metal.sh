#!/usr/bin/env bash
# Prepare a rented bare-metal Ubuntu box for a fair benchmark run and record what was done.
# Run as root on the server. Usage: scripts/prep_bare_metal.sh [OUT_DIR]   (default: machine)
# Prints the chosen core on the last line as CORE=N and writes it to OUT_DIR/core.
set -uo pipefail
OUT=${1:-machine}; mkdir -p "$OUT"
LOG="$OUT/prep.log"; : > "$LOG"
say() { echo "$*" | tee -a "$LOG"; }

say "== packages"
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq >>"$LOG" 2>&1
apt-get install -y -qq g++ linux-tools-common linux-tools-generic "linux-tools-$(uname -r)" numactl >>"$LOG" 2>&1 \
  || say "WARN: apt install reported an error (see log)"
say "g++: $(g++ --version | head -1)"
say "perf: $(perf --version 2>&1)"

say "== governor -> performance"
for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance > "$f" 2>/dev/null; done
say "driver: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_driver 2>/dev/null || echo none)"
say "governors now: $(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c | tr '\n' ' ')"

say "== transparent huge pages -> always"
echo always > /sys/kernel/mm/transparent_hugepage/enabled
echo always > /sys/kernel/mm/transparent_hugepage/defrag
say "enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled)"
say "defrag:  $(cat /sys/kernel/mm/transparent_hugepage/defrag)"

say "== perf access"
echo -1 > /proc/sys/kernel/perf_event_paranoid
echo 0 > /proc/sys/kernel/nmi_watchdog 2>/dev/null   # frees a hardware counter
say "perf_event_paranoid=$(cat /proc/sys/kernel/perf_event_paranoid) nmi_watchdog=$(cat /proc/sys/kernel/nmi_watchdog)"

say "== pick a core"
# Last physical core: far from CPU 0, where most interrupts and housekeeping land.
# Its SMT sibling is taken offline so nothing shares the core's L1/L2.
# ponytail: no isolcpus/nohz_full (needs a reboot); add if run-to-run spread turns out to be poor.
CORE=$(lscpu -p=CPU,CORE | grep -v '^#' | awk -F, '{c[$2]=c[$2]?c[$2]:$1} END{m=-1; for(k in c) if(k+0>m) m=k+0; print c[m]}')
SIBS=$(cat /sys/devices/system/cpu/cpu"$CORE"/topology/thread_siblings_list)
for s in $(echo "$SIBS" | tr ',-' '  '); do
  [ "$s" != "$CORE" ] && echo 0 > /sys/devices/system/cpu/cpu"$s"/online && say "took SMT sibling cpu$s offline"
done
systemctl stop irqbalance 2>/dev/null && say "stopped irqbalance"
say "core $CORE (siblings were: $SIBS), L3 shared with cpus: $(cat /sys/devices/system/cpu/cpu"$CORE"/cache/index3/shared_cpu_list)"
echo "$CORE" > "$OUT/core"

say "== machine details"
lscpu > "$OUT/lscpu.txt"
lscpu -C > "$OUT/caches.txt" 2>&1
for i in /sys/devices/system/cpu/cpu"$CORE"/cache/index*; do
  echo "$(cat "$i"/level) $(cat "$i"/type) size=$(cat "$i"/size) line=$(cat "$i"/coherency_line_size) ways=$(cat "$i"/ways_of_associativity) shared_with=$(cat "$i"/shared_cpu_list)"
done > "$OUT/caches_core$CORE.txt"
uname -a > "$OUT/kernel.txt"; cat /proc/cmdline >> "$OUT/kernel.txt"; cat /etc/os-release >> "$OUT/kernel.txt"
{ grep -E "MemTotal|MemFree|Huge" /proc/meminfo; for f in enabled defrag; do echo "thp/$f: $(cat /sys/kernel/mm/transparent_hugepage/$f)"; done; } > "$OUT/hugepages.txt"
grep -o -w -E "avx512[a-z0-9_]*|bmi2" /proc/cpuinfo | sort -u | tr '\n' ' ' > "$OUT/cpu_flags.txt"
perf list > "$OUT/perf_list.txt" 2>&1
uptime > "$OUT/load.txt"; ps -eo pcpu,comm --sort=-pcpu | head -8 >> "$OUT/load.txt"
numactl -H > "$OUT/numa.txt" 2>&1
echo "CORE=$CORE"
