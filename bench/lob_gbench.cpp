// lob_gbench.cpp - Google Benchmark front end for the same books and workload
// as lob_bench.cpp. It times the back-to-back replay only. Per-message latency,
// the latency bins and the default CSV stay in lob_bench.cpp. Correctness is
// still checked: a variant that does not match the reference model is reported
// as an error instead of being timed.
//
// Build: g++ -O2 -march=native -std=c++20 -I/opt/gb/include
// bench/lob_gbench.cpp -o lob_gbench \
//          -L/opt/gb/lib -lbenchmark -lpthread -lpfm
//        Ubuntu's libbenchmark-dev has no perf-counter support; build Google
//        Benchmark from source with -DBENCHMARK_ENABLE_LIBPFM=ON (needs
//        libpfm4-dev). See scripts/run7_gbench.sh.
// Run:   taskset -c N ./lob_gbench --benchmark_filter='/500/3$'
// --benchmark_min_time=0.1s \
//          --benchmark_min_warmup_time=0.5 --benchmark_repetitions=5 \
//          --benchmark_enable_random_interleaving=true
//          --benchmark_perf_counters=CYCLES,INSTRUCTIONS
//        Counters are per iteration, and one iteration is 2,000,000 timed
//        messages. ns_per_msg is printed with an "s" suffix by the library; the
//        number is nanoseconds.
// Args are books/mix, mix being 0 1-lots, 1 small, 2 large, 3 mixed.
#define LOB_NO_MAIN
#include <benchmark/benchmark.h>

#include <map>
#include <memory>

#include "lob_bench.cpp"

static const Workload& workload(u32 nb, int mix) {
  static std::map<std::pair<u32, int>, std::unique_ptr<Workload>> cache;
  auto& w = cache[{nb, mix}];
  if (!w)
    w = std::make_unique<Workload>(generate(
        Cfg{nb, 10000, mix, 0.5, 2000000, 2.0, 99 + nb * 7 + (u64)mix}));
  return *w;
}

template <class B>
static void BM_replay(benchmark::State& st) {
  u32 nb = (u32)st.range(0);
  int mix = (int)st.range(1);
  const Workload& w = workload(nb, mix);
  static std::map<std::pair<u32, int>, std::unique_ptr<Variant>>
      recs;  // one per B: handles and pool size
  auto& v = recs[{nb, mix}];
  if (!v) {
    v = std::make_unique<Variant>();
    bind<B>(*v);
    v->rec(w);
  }
  if (!v->ok) {
    st.SkipWithError("MISMATCH against the reference model");
    return;
  }
  const Msg* m = w.msgs.data();
  const u64* h = v->hnd.data();
  size_t n = w.msgs.size();
  for (auto _ : st) {
    st.PauseTiming();  // build the book and churn it; none of this is timed or
                       // counted
    auto b = std::make_unique<B>(w.nBooks, v->hw + 1, true);
    for (size_t i = 0; i < w.timedFrom; ++i) apply(*b, m[i], h[i]);
    st.ResumeTiming();
    for (size_t i = w.timedFrom; i < n; ++i) {
      pf_hook(*b, m, h, i, n);
      apply(*b, m[i], h[i]);
    }
    keep(b->cks);
    st.PauseTiming();
    b.reset();
    st.ResumeTiming();
  }
  st.SetItemsProcessed((int64_t)st.iterations() * (int64_t)(n - w.timedFrom));
  st.counters["ns_per_msg"] =
      benchmark::Counter((double)(n - w.timedFrom) * 1e-9,
                         benchmark::Counter::kIsIterationInvariantRate |
                             benchmark::Counter::kInvert);
  st.counters["MB"] = v->mb;
}

using Classic = ClassicBook;
using Classic16 = ClassicT<true>;
using Node32 = Node32T<false>;
using Bm256 = BmT<8, false>;
using Rt16 = RT16T<false, false>;
using Rt16t = RT16T<false, true>;
using Rt8t = RT8T<true>;
using ClassicPfc = PFC<Classic>;
using Classic16Pfc = PFC<Classic16>;
using Node32Pfc = PFC<Node32>;
using Bm256Pfc = PFC<Bm256>;
using Rt16Pfc = PFC<Rt16>;
using Rt8tPfc = PFC<Rt8t>;

#define LOB_BM(T)                                  \
  BENCHMARK_TEMPLATE(BM_replay, T)                 \
      ->ArgsProduct({{1, 100, 500}, {0, 1, 2, 3}}) \
      ->Unit(benchmark::kMillisecond)
LOB_BM(NoopBook);
LOB_BM(Classic);
LOB_BM(Classic16);
LOB_BM(Node32);
LOB_BM(Bm256);
LOB_BM(Rt16);
LOB_BM(Rt16t);
LOB_BM(Rt8t);
LOB_BM(ClassicPfc);
LOB_BM(Classic16Pfc);
LOB_BM(Node32Pfc);
LOB_BM(Bm256Pfc);
LOB_BM(Rt16Pfc);
LOB_BM(Rt8tPfc);
BENCHMARK_MAIN();
