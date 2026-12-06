#!/usr/bin/env bash
# Run each variant under `perf stat` and collect the counters into one CSV.
#
# Usage: scripts/run_perf.sh ./lob_bench 100 500
#        VARIANTS="classic rt16t" scripts/run_perf.sh ./lob_bench 500
#
# First run on real hardware: 1 Dec 2026, AMD Threadripper PRO 7965WX (Zen 4), run 6.
# Event names are per vendor (`perf list` shows what is available):
#   Intel: LLC-load-misses is the "read went to memory" count.
#   AMD:   LLC-load-misses is not supported. The equivalent is
#          ls_dmnd_fills_from_sys.dram_io_near (demand data-cache fills that came from DRAM);
#          .local_ccx is fills served by the core group's L3, and
#          ls_l1_d_tlb_miss.all_l2_miss is data TLB misses that needed a page walk.
# Six events at most: Zen 4 has six counters per core, so nothing is multiplexed
# (the pct_running column in the CSV should read 100).
#
# perf counts the whole process: workload generation, the reference pass and warm-up
# are included, and they are the same for every variant. The `noop` row is the
# baseline to subtract.
set -euo pipefail

BIN=${1:?path to lob_bench}; shift
BOOKS=("$@"); [ ${#BOOKS[@]} -gt 0 ] || BOOKS=(100 500)
VARIANTS=${VARIANTS:-"noop classic node32 rt16 rt16t bm256"}
if grep -q AuthenticAMD /proc/cpuinfo; then
  DEF_EVENTS="cycles,instructions,L1-dcache-load-misses,ls_dmnd_fills_from_sys.local_ccx,ls_dmnd_fills_from_sys.dram_io_near,ls_l1_d_tlb_miss.all_l2_miss"
else
  DEF_EVENTS="cycles,instructions,L1-dcache-load-misses,LLC-load-misses,dTLB-load-misses,branch-misses"
fi
EVENTS=${EVENTS:-$DEF_EVENTS}
CORE=${CORE:-2}
OUT=${OUT:-perf_out}
mkdir -p "$OUT"

echo "books,variant,event,count,pct_running" > "$OUT/perf.csv"
for b in "${BOOKS[@]}"; do
  for v in $VARIANTS; do
    echo "== books=$b variant=$v" >&2
    taskset -c "$CORE" perf stat -x, -e "$EVENTS" -o "$OUT/perf_${b}_${v}.txt" \
      "$BIN" "$b" "only=$v" "csv=$OUT/bench_${b}_${v}.csv" > "$OUT/bench_${b}_${v}.txt"
    # perf -x, lines: count,unit,event,time_running,pct_running,...
    grep -v '^#' "$OUT/perf_${b}_${v}.txt" | awk -F, -v b="$b" -v v="$v" 'NF>2 {print b","v","$3","$1","$5}' >> "$OUT/perf.csv"
  done
done

{ lscpu; echo; grep -E "MemTotal|Huge" /proc/meminfo; echo; cat /sys/kernel/mm/transparent_hugepage/enabled; } > "$OUT/machine.txt" 2>&1 || true
echo "wrote $OUT/perf.csv" >&2
