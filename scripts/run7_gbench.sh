#!/usr/bin/env bash
# Build Google Benchmark with perf-counter support, then run the front end with AMD Zen 4 counters.
# Usage (repo root, on the server): scripts/run7_gbench.sh OUT_DIR CORE
set -uo pipefail
OUT=${1:?out dir}; CORE=${2:?core}; mkdir -p "$OUT"
if [ ! -f /opt/gb/lib/libbenchmark.a ]; then
  apt-get install -y -qq libpfm4-dev cmake git >/dev/null 2>&1
  git clone -q --depth 1 --branch v1.9.1 https://github.com/google/benchmark /root/gb
  cmake -S /root/gb -B /root/gb/build -DBENCHMARK_ENABLE_LIBPFM=ON -DBENCHMARK_ENABLE_TESTING=OFF \
    -DBENCHMARK_ENABLE_GTEST_TESTS=OFF -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/gb >/dev/null
  cmake --build /root/gb/build -j12 --target install >/dev/null
fi
g++ -O2 -march=native -std=c++20 -I/opt/gb/include bench/lob_gbench.cpp -o lob_gbench -L/opt/gb/lib -lbenchmark -lpthread -lpfm || exit 1
# Six events, the number of counters a Zen 4 core has. libpfm names, not perf's.
EV=CYCLES,INSTRUCTIONS,BRANCH-MISSES,DEMAND_DATA_CACHE_FILLS_FROM_SYSTEM:DRAM_IO_NEAR,DEMAND_DATA_CACHE_FILLS_FROM_SYSTEM:LOCAL_CCX,SOFTWARE_PREFETCH_DATA_CACHE_FILLS:DRAM_IO_NEAR
for b in 1 500; do
  echo "[$(date -u +%H:%M:%S)] gbench $b books" | tee -a "$OUT/timeline.log"
  taskset -c "$CORE" ./lob_gbench --benchmark_filter="/$b/[0-3]\$" --benchmark_min_time=0.1s --benchmark_min_warmup_time=0.5 \
    --benchmark_repetitions=5 --benchmark_enable_random_interleaving=true --benchmark_report_aggregates_only=true \
    --benchmark_perf_counters="$EV" --benchmark_out="$OUT/gbench_$b.json" --benchmark_out_format=json > "$OUT/gbench_$b.txt" 2>&1
done
echo "[$(date -u +%H:%M:%S)] GBENCH DONE" | tee -a "$OUT/timeline.log"
