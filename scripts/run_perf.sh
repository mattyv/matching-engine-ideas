#!/usr/bin/env bash
# Run each variant under `perf stat` and collect the counters into one CSV.
#
# Usage: scripts/run_perf.sh ./lob_bench 100 500
#        VARIANTS="classic rt16t" scripts/run_perf.sh ./lob_bench 500
#
# NOT YET RUN ON REAL HARDWARE. Event names may need adjusting for the CPU
# (`perf list` shows what is available).
#
# perf counts the whole process: workload generation, the reference pass and warm-up
# are included, and they are the same for every variant. The `noop` row is the
# baseline to subtract.
set -euo pipefail

BIN=${1:?path to lob_bench}; shift
BOOKS=("$@"); [ ${#BOOKS[@]} -gt 0 ] || BOOKS=(100 500)
VARIANTS=${VARIANTS:-"noop classic node32 rt16 rt16t bm256"}
EVENTS=${EVENTS:-"cycles,instructions,L1-dcache-load-misses,LLC-load-misses,dTLB-load-misses,branch-misses"}
CORE=${CORE:-2}
OUT=${OUT:-perf_out}
mkdir -p "$OUT"

echo "books,variant,event,count" > "$OUT/perf.csv"
for b in "${BOOKS[@]}"; do
  for v in $VARIANTS; do
    echo "== books=$b variant=$v" >&2
    taskset -c "$CORE" perf stat -x, -e "$EVENTS" -o "$OUT/perf_${b}_${v}.txt" \
      "$BIN" "$b" "only=$v" "csv=$OUT/bench_${b}_${v}.csv" > "$OUT/bench_${b}_${v}.txt"
    # perf -x, lines: count,unit,event,...
    grep -v '^#' "$OUT/perf_${b}_${v}.txt" | awk -F, -v b="$b" -v v="$v" 'NF>2 {print b","v","$3","$1}' >> "$OUT/perf.csv"
  done
done

{ lscpu; echo; grep -E "MemTotal|Huge" /proc/meminfo; echo; cat /sys/kernel/mm/transparent_hugepage/enabled; } > "$OUT/machine.txt" 2>&1 || true
tar czf "$OUT.tar.gz" "$OUT"
echo "wrote $OUT.tar.gz" >&2
