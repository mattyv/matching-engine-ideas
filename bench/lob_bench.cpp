// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob_bench.cpp - harness for the header engines (include/lob/*.hpp).
// Generates a seeded workload over many books, checks every variant's fills and
// resting lots against a reference model (OK / MISMATCH), then measures
// back-to-back throughput, serialised (lfence+rdtsc) per-message latency, and
// optionally an open-loop load test.
//
// Build: make lob_bench (GCC 16.2, named in toolchain.mk; build/lob_bench.compiler records it).
// Any other C++26 compiler also builds it with -O3 -march=native -std=c++26 -DNDEBUG -Iinclude.
// Run:   ./lob_bench 50 500 csv=out.csv        (book counts; default 1 and 10)
//        ./lob_bench 50 only=rt16blk,noop      (chosen variants)
//
// Variants:
//   rt16blk     lob::rt_engine, driven through process() in blocks (default)
//   classicblk  lob::classic_engine, driven the same way          (default)
//   rt16hdr     lob::rt_engine, one add/cancel/amend call per message
//   rt32blk     lob::rt32_engine (32-bit running totals, 8 orders to a node, no wide
//               nodes), driven like rt16blk. An experiment, not in the default list:
//               only=rt32blk or only=rt16blk,rt32blk,classicblk
//   noop        the harness floor: no book at all (default under load=)
//   noopblk     the same floor for the block variants: the block loop, no book
//
// Options: per=N orders per book (10000), timed=N timed messages (2000000),
//   csv=FILE, only=LIST|all, seed=N (another workload draw; 0 is the original),
//   churn=X warm-up churn as a multiple of the default (2.0; raise it to age
//   every book), amend=F fraction of steps that amend an order (0),
//   wide=F fraction of adds and of match sizes drawn from 65536-262143 lots
//   widerest=0 with wide=F: only the match sizes (IOC) are drawn that big, never
//         a resting add (the default under -DLOB_RT16_NO_WIDE_ORDERS)
//   instead of the size mix (0): orders too big for 16-bit running totals,
//   which rt16 holds in a node of their own (rt32 shares nodes). wide=0 draws
//   nothing extra.
//   blk=N cap on a process() block (64),
//   stats=1 turns on the rt16 engine's counters (Policy::collect_stats) and
//   prints them with a census of the books after each workload's header line,
//   plus FILE.stats.csv (books,mix,variant,key,value). Other variants print
//   "stats: not supported for <variant>". stats=0 (default) is the plain policy.
//   Where the counters come from: rt16hdr, from the correctness pass (the whole
//   workload, message by message); rt16blk, from a second pass that applies the
//   warm-up message by message and the timed part through process() in blocks,
//   as the timed passes do (the line under the header says which). That pass is
//   checked against the reference like the first; a difference prints MISMATCH.
//   A stats=1 run is never a timing: every csv row carries stats=1 in its last
//   column, and each printed result line is marked "[stats on: not a clean
//   timing]".
//   hist=1 also writes FILE.hist.csv: the whole latency histogram of each run
//   (books,mix,variant,rate,burst,type,bucket_low_ns,bucket_high_ns,count),
//   per type (add, cancel, match, amend, all). Buckets: 1 ns wide below 100 ns,
//   then 1% wide, the same edges in every run, so seeds merge by adding counts.
//   Built after the timed part from the samples already kept; hist=0 (default)
//   writes nothing and changes nothing.
//   load=LIST  comma-separated arrival rates in messages/sec (K/M suffixes ok,
//              e.g. 1M,5M,10M,20M). Presence switches into load-test mode.
//   burst=LIST comma-separated burst sizes (default 1; burst N means N messages
//              arrive together, groups spaced N/rate apart, so the average rate
//              is unchanged).
// Also writes FILE.bins.csv: latency by message type, order size, book depth and
// queue position.
//
// Load-test mode (load=): single thread, open loop, no coordinated omission.
// Each timed message gets a fixed arrival tick from its (rate, burst) and the
// report is completion tick minus arrival tick, so queueing behind a slow
// message (e.g. a match sweeping many orders) is counted. The harness spins
// (TSC + _mm_pause) until a message's arrival tick, or runs it at once if
// already behind (a backlog). A block variant takes every message that has
// arrived, up to blk=N, per process() call. The throughput and serialised
// latency passes run only when load= is absent; the correctness check always
// runs. Writes FILE.load.csv: one row per (books, mix, variant, rate, burst)
// with overall and per-type percentiles, the late-start fraction and the
// largest backlog.
//
// Needs AVX-512 and BMI2 (the engines use them). Research-phase layouts:
// archive/docs/design.md.

#include <immintrin.h>
#include <sys/mman.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "lob/classic/engine.hpp"
#include "lob/rt/engine.hpp"

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu;
static const u32 P = 128;  // price levels per book

static inline u64 mix(u64 x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}
static inline void keep(u64 v) { asm volatile("" : : "r"(v) : "memory"); }
struct Rng {
  u64 s;
  explicit Rng(u64 seed) : s(seed * 0x9E3779B97F4A7C15ULL + 1) {}
  u64 next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
  u32 below(u32 n) { return (u32)((next() >> 32) * (u64)n >> 32); }
};

struct Arena {
  void* p = nullptr;
  size_t sz = 0;
  void init(size_t bytes, bool touch) {
    sz = (bytes + (1u << 21) - 1) & ~(size_t)((1u << 21) - 1);
    if (!sz) sz = 1u << 21;
    p = mmap(nullptr, sz, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
      perror("mmap");
      exit(1);
    }
    madvise(p, sz, MADV_HUGEPAGE);
    if (touch) memset(p, 0, sz);
  }
  ~Arena() {
    if (p) munmap(p, sz);
  }
};


static u32 g_blk = 64;  // blk=N: cap on a process() block
[[maybe_unused]] static bool g_stats = false;  // stats=1: rt16 variants count and report (see main)

// AMEND (amend=F): ext names the live order; book, price and qty are its new
// price and size. Same price and a lower size reduces in place (keeps queue
// priority); anything else is cancel + re-add at the back, as
// lob::rt_engine::amend() does. Adds are all sells, so a re-add never trades.
enum : u32 { ADD = 0, CANCEL = 1, MATCH = 2, AMEND = 3 };
struct Msg {
  u32 type, book, price, qty, ext;
};

// ---------------------------------------------------------------- noop
struct NoopBook {
  static const char* name() { return "noop"; }
  u64 cks = 0;
  NoopBook(u32, u32, bool) {}
  u64 add(u32 g, u32 q, u32 e) {
    keep(g + q + e);
    return 0;
  }
  void cancel(u64 h) { keep(h); }
  u64 amend(u64 h, u32 g, u32 q) {
    keep(h + g + q);
    return h;
  }
  void match(u32 b, u32 q) { keep(b + q); }
  u64 lots() const { return 0; }
  u32 high_water() const { return 0; }
  double mb() const { return 0; }
};

// ------------------------------------------------------------- classic
// C16 (run 6): the same list with a 16-byte order. The identity moves to its
// own array, as the node designs already do, and the padding goes. Four orders

// ------------------------------------------------------ workload + reference
// Latency bins (run 7): every message is labelled when it is generated, so
// latency can be reported by order size and by where the order sits in the
// book.
//   size  : lots in the add, in the cancelled order, or in the match
//   depth : price level counted from the top of the book (matches always start
//   at the top) queue : add    = orders already resting at that level
//           cancel = where the order sits in its level's queue
//           match  = resting orders the match touched
static const char* const kSizeBin[5] = {"1", "2-4", "5-19", "20-99", "100+"};
static const char* const kDepthBin[4] = {"top", "1-7", "8-31", "32+"};
static const char* const kQueueBin[4][4] = {
    {"empty", "1-15", "16-63", "64+"},
    {"oldest", "front half", "back half", "newest"},
    {"1", "2-3", "4-7", "8+"},
    {"size down", "price move", "-", "-"}};  // amend: its kind
static inline u8 size_bin(u32 q) {
  return q <= 1 ? 0 : q <= 4 ? 1 : q <= 19 ? 2 : q <= 99 ? 3 : 4;
}
static inline u8 depth_bin(u32 p) {
  return p == 0 ? 0 : p <= 7 ? 1 : p <= 31 ? 2 : 3;
}
static inline u8 make_bin(u8 sz, u8 dp, u8 qu) {
  return (u8)(sz | (dp << 3) | (qu << 5));
}
struct Workload {
  std::vector<u8> bin;  // one label per message, parallel to msgs
  std::vector<Msg> msgs;
  size_t timedFrom = 0;
  u32 nAdds = 0, nBooks = 0, liveTarget = 0;
  u64 refCks = 0, refLots = 0;
  u64 refOrders = 0;   // orders resting at the end of the workload
  std::vector<u32> refBookOrders;  // the same, for each benchmark book
  u64 refTraded = 0;   // resting orders traded (whole or in part), all matches
  size_t nAdd = 0, nCancel = 0, nMatch = 0, nAmend = 0;
  size_t nAmendAll = 0;  // amends anywhere, warm-up included
};
struct Cfg {
  u32 nBooks, perBook;
  int mix;
  double loc;
  size_t timed;
  double churn;
  u64 seed;
  double amend = 0;  // amend=F: fraction of warm-up and timed steps that amend
  double wide = 0;   // wide=F: fraction of adds and matches sized 65536-262143
  // Whether wide= also applies to resting adds. False: only matches (immediate-or-
  // cancel) are drawn that big, which an engine that takes no wide resting orders
  // (policy allow_wide_orders = false) accepts. widerest=0 on the command line, and
  // the default when built with -DLOB_RT16_NO_WIDE_ORDERS.
  bool wideRest =
#ifdef LOB_RT16_NO_WIDE_ORDERS
      false;
#else
      true;
#endif
};

static u32 draw_qty(Rng& r, int mix) {
  if (mix == 0) return 1;
  if (mix == 1) {
    u32 q = 1;
    while (q < 20 && r.uni() < 0.7) ++q;
    return q;
  }
  if (mix == 2) return 40 + r.below(361);
  // mix 3, "mixed": an assumed exchange-like spread, not fitted to any data.
  // Half the orders are one lot, sizes cluster on round numbers, and a 2% tail
  // of 200 to 1000 lots carries about 60% of the volume. Median 1 lot, mean
  // about 20, 98% of orders under 256 lots.
  double u = r.uni();
  if (u < 0.50) return 1;
  if (u < 0.75) return 2 + r.below(4);  // 2-5
  if (u < 0.90) {
    u32 k = r.below(5);
    return k < 2 ? 10 : k == 2 ? 20 : 6 + r.below(15);
  }  // 6-20
  if (u < 0.98) {
    u32 k = r.below(5);
    return k == 0 ? 25 : k == 1 ? 50 : k == 2 ? 100 : 21 + r.below(80);
  }                               // 21-100
  return 100 * (2 + r.below(9));  // 200-1000
}
static u32 draw_match(Rng& r, int mix) {
  if (mix == 0) return 1 + r.below(5);
  if (mix == 1) return 1 + r.below(10);
  if (mix == 2) return 40 + r.below(361);
  return draw_qty(r, 3) +
         draw_qty(r, 3);  // aggressors run a little larger than resting orders
}

// wide=F: a size from 65536 to 262143 lots. size_bin() puts these in its top
// bin (100+). Keep F small: engine level totals are u32, so a level must stay
// under 4 billion lots (per=10000, F<=0.05 is far below that).
static u32 draw_wide(Rng& r) { return 65536 + r.below(262144 - 65536); }

static Workload generate(const Cfg& c) {
  // seq: arrival order at the order's current level. Equal to its index
  // unless an amend re-added it, so amend=0 workloads are unchanged.
  struct RO {
    u32 g, qty;
    bool alive;
    u32 seq;
  };
  // A queue entry is stale once its order is dead or re-added elsewhere.
  struct QE {
    u32 e, seq;
  };
  Workload w;
  w.nBooks = c.nBooks;
  Rng r(c.seed);
  u32 target = c.nBooks * c.perBook;
  w.liveTarget = target;
  size_t G = (size_t)c.nBooks * P;
  std::vector<RO> o;
  std::vector<std::deque<QE>> q(G);
  u32 nextSeq = 0;
  std::vector<u64> tot(G, 0);
  std::vector<u32> cnt(G, 0);
  std::vector<u32> live, pos;
  std::vector<u32> recent(4096, NIL);
  u32 rc = 0;
  auto pick_book = [&]() {
    double u = r.uni();
    u32 b = (u32)(c.nBooks * u * u);
    return b >= c.nBooks ? c.nBooks - 1 : b;
  };
  auto kill = [&](u32 e) {
    u32 p = pos[e], last = live.back();
    live[p] = last;
    pos[last] = p;
    live.pop_back();
    pos[e] = NIL;
    o[e].alive = false;
    --cnt[o[e].g];
  };
  auto do_add = [&]() {
    u32 book = pick_book();
    double u = r.uni();
    u32 price = (u32)(P * u * u);
    if (price >= P) price = P - 1;
    u32 g = book * P + price, qty = draw_qty(r, c.mix), e = (u32)o.size();
    if (c.wide > 0 && c.wideRest && r.uni() < c.wide) qty = draw_wide(r);
    o.push_back({g, qty, true, nextSeq});
    q[g].push_back({e, nextSeq++});
    tot[g] += qty;
    pos.push_back((u32)live.size());
    live.push_back(e);
    recent[rc++ & 4095] = e;
    u32 n = cnt[g]++;
    w.bin.push_back(make_bin(size_bin(qty), depth_bin(price),
                             n == 0    ? 0
                             : n <= 15 ? 1
                             : n <= 63 ? 2
                                       : 3));
    w.msgs.push_back({ADD, book, price, qty, e});
    w.refLots += qty;
  };
  auto valid = [&](const QE& x) {
    return o[x.e].alive && o[x.e].seq == x.seq;
  };
  auto pick_live = [&]() {  // cancel's and amend's target
    u32 e = NIL;
    if (c.loc > 0 && r.uni() < c.loc)
      for (int k = 0; k < 4 && e == NIL; ++k) {
        u32 cand = recent[r.below(4096)];
        if (cand != NIL && o[cand].alive) e = cand;
      }
    if (e == NIL) e = live[r.below((u32)live.size())];
    return e;
  };
  auto do_cancel = [&]() {
    u32 e = pick_live();
    {  // seq rises with arrival, so within a level it gives the queue order
      auto& dq = q[o[e].g];
      while (!valid(dq.front())) dq.pop_front();
      while (!valid(dq.back())) dq.pop_back();
      u32 s = o[e].seq, f = dq.front().seq, b = dq.back().seq;
      u8 where = s == f                            ? 0
                 : s == b                          ? 3
                 : (u64)(s - f) * 2 < (u64)(b - f) ? 1
                                                   : 2;
      w.bin.push_back(
          make_bin(size_bin(o[e].qty), depth_bin(o[e].g % P), where));
    }
    tot[o[e].g] -= o[e].qty;
    w.refLots -= o[e].qty;
    kill(e);
    w.msgs.push_back({CANCEL, 0, 0, 0, e});
  };
  // 70% size down in place (new size uniform in [1, old-1]); 30%, or any
  // 1-lot, a price move of 1-3 ticks either way at the same size (re-added at
  // the back). All resting orders are sells and matches are IOC, so nothing
  // ever crosses. The live count does not change.
  auto do_amend = [&]() {
    u32 e = pick_live();
    RO& x = o[e];
    const u32 book = x.g / P, price = x.g % P, old = x.qty;
    const bool move = old == 1 || r.uni() >= 0.7;
    w.bin.push_back(make_bin(size_bin(old), depth_bin(price), move ? 1 : 0));
    if (!move) {
      const u32 nq = 1 + r.below(old - 1);
      x.qty = nq;
      tot[x.g] -= old - nq;
      w.refLots -= old - nq;
      w.msgs.push_back({AMEND, book, price, nq, e});
      return;
    }
    const u32 d = 1 + r.below(3);
    const bool up = r.below(2) != 0;
    u32 np = up ? price + d : price - d;  // wraps past 0: caught below
    if (np >= P) np = up ? price - d : price + d;
    tot[x.g] -= old;
    --cnt[x.g];
    x.g = book * P + np;
    tot[x.g] += old;
    ++cnt[x.g];
    x.seq = nextSeq++;
    q[x.g].push_back({e, x.seq});
    w.msgs.push_back({AMEND, book, np, old, e});
  };
  auto do_match = [&]() {
    u32 book = pick_book(), Q = draw_match(r, c.mix);
    if (c.wide > 0 && r.uni() < c.wide) Q = draw_wide(r);
    w.msgs.push_back({MATCH, book, 0, Q, 0});
    u32 touched = 0;
    u8 szb = size_bin(Q);
    size_t at = w.bin.size();
    w.bin.push_back(0);
    for (u32 p = 0; p < P && Q; ++p) {
      size_t g = (size_t)book * P + p;
      while (tot[g] && Q) {
        if (!valid(q[g].front())) {
          q[g].pop_front();
          continue;
        }
        u32 e = q[g].front().e;
        u32 t = Q < o[e].qty ? Q : o[e].qty;
        w.refCks += mix(e) * t;
        o[e].qty -= t;
        tot[g] -= t;
        w.refLots -= t;
        Q -= t;
        ++touched;
        ++w.refTraded;
        if (o[e].qty == 0) {
          kill(e);
          q[g].pop_front();
        }
      }
    }
    w.bin[at] = make_bin(szb, 0,
                         touched <= 1   ? 0
                         : touched <= 3 ? 1
                         : touched <= 7 ? 2
                                        : 3);
  };
  auto step = [&](bool count) {
    // amend=0 draws nothing extra, so existing workloads are unchanged.
    if (c.amend > 0 && !live.empty() && r.uni() < c.amend) {
      do_amend();
      ++w.nAmendAll;
      if (count) ++w.nAmend;
      return;
    }
    double u = r.uni();
    if (u < 0.05) {
      do_match();
      if (count) ++w.nMatch;
      return;
    }
    double pAdd = live.size() < target ? 0.6 : 0.4;
    if (live.empty() || r.uni() < pAdd) {
      do_add();
      if (count) ++w.nAdd;
    } else {
      do_cancel();
      if (count) ++w.nCancel;
    }
  };
  while (live.size() < target) do_add();
  size_t churnMsgs = (size_t)(c.churn * 2.1 * target);
  for (size_t i = 0; i < churnMsgs; ++i) step(false);
  w.timedFrom = w.msgs.size();
  for (size_t i = 0; i < c.timed; ++i) step(true);
  w.nAdds = (u32)o.size();
  w.refOrders = live.size();
  w.refBookOrders.assign(c.nBooks, 0);
  for (u32 resting : live) ++w.refBookOrders[o[resting].g / P];
  return w;
}

// -------------------------------------------------------------- harness
// A variant with BLOCK is driven through prepare() and run(), not apply();
// the others (noop, rt16hdr) take one call per message through apply().
template <class B>
inline constexpr bool IsBlk = requires { B::BLOCK; };
template <class B>
static inline void apply(B& b, const Msg& m, u64 h) {
  switch (m.type) {
    case ADD:
      b.add(m.book * P + m.price, m.qty, m.ext);
      break;
    case CANCEL:
      b.cancel(h);
      break;
    case AMEND:
      b.amend(h, m.book * P + m.price, m.qty);
      break;
    default:
      b.match(m.book, m.qty);
  }
}
static double now_ns() {
  return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
// hist=1: a latency histogram with fixed bucket edges. Buckets 0..99 are 1 ns
// wide ([0,1), [1,2), ... [99,100)); from 100 ns up each bucket is 1% wider than
// the one before (bucket 100 is [100, 101), bucket 101 is [101, 102.01), ...).
// A sample of 153.4 ns lands in the bucket whose edges bracket it. The edges
// depend on nothing but the bucket number, so histograms from different seeds
// or runs always line up and merge by adding counts. The samples are the
// RDTSC tick counts already kept for the percentiles, converted to ns: the
// histogram keeps what the clock saw (ticks are about 10 ns apart on this CPU)
// and invents no finer resolution.
static bool g_hist = false;
struct LatHist {
  static constexpr size_t kLinearBuckets = 100;
  static constexpr double kGrowth = 1.01;
  std::vector<u64> counts;
  static double edge(size_t bucket) {
    if (bucket <= kLinearBuckets) return (double)bucket;
    return (double)kLinearBuckets *
           std::pow(kGrowth, (double)(bucket - kLinearBuckets));
  }
  static size_t bucket_of(double ns) {
    if (!(ns > 0)) return 0;
    if (ns < (double)kLinearBuckets) return (size_t)ns;
    size_t bucket = kLinearBuckets + (size_t)(std::log(ns / (double)kLinearBuckets) /
                                              std::log(kGrowth));
    // The log can be off by one right at an edge: settle it against edge().
    while (edge(bucket + 1) <= ns) ++bucket;
    while (bucket > 0 && edge(bucket) > ns) --bucket;
    return bucket;
  }
  void add(double ns) {
    const size_t bucket = bucket_of(ns);
    if (bucket >= counts.size()) counts.resize(bucket + 1, 0);
    ++counts[bucket];
  }
  size_t total() const {
    size_t sum = 0;
    for (u64 count : counts) sum += count;
    return sum;
  }
  template <class Ticks>
  void add_ticks(const Ticks& ticks, double nsPerTick) {
    for (auto tick : ticks) add((double)tick * nsPerTick);
  }
};
// The five histograms of one run: every message, then each type.
static constexpr const char* kHistTypeNames[5] = {"all", "add", "cancel",
                                                   "match", "amend"};
struct RunHist {
  LatHist type[5];
};
// Appends one run's non-empty buckets. rate and burst are empty for a run that
// has neither (the serialised latency pass).
[[maybe_unused]] static void write_hist_rows(FILE* out, u32 books, const char* mix,
                                             const char* variant, const char* rate,
                                             const char* burst, const RunHist& hist) {
  for (int kind = 0; kind < 5; ++kind) {
    const LatHist& one = hist.type[kind];
    for (size_t bucket = 0; bucket < one.counts.size(); ++bucket) {
      if (!one.counts[bucket]) continue;
      fprintf(out, "%u,%s,%s,%s,%s,%s,%.4f,%.4f,%llu\n", books, mix, variant, rate,
              burst, kHistTypeNames[kind], LatHist::edge(bucket),
              LatHist::edge(bucket + 1), (unsigned long long)one.counts[bucket]);
    }
  }
  fflush(out);
}
static constexpr const char* kHistHeader =
    "books,mix,variant,rate,burst,type,bucket_low_ns,bucket_high_ns,count\n";

// mu = mean per message type. On AMD Zen, RDTSC ticks in ~10 ns steps, so
// p50/p99 are coarse there; use mu.
struct BinStat {
  u8 type, bin;
  u32 n;
  double mean, p50, p99;
};
struct OpLat {
  double p50[4] = {}, p99[4] = {}, mu[4] = {}, mean = 0;
  std::vector<BinStat> bins;
  RunHist hist;  // filled only under hist=1
};
// Load-test mode (load=): mean/p50/p90/p99/p99.9/p99.99/max in ns, computed by
// repeated nth_element (each call is a correct order statistic over the whole
// range regardless of prior partitioning).
struct PctFull {
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, mx = 0;
};
static PctFull pct_full(std::vector<u64>& x, double nsPerTick) {
  PctFull r;
  if (x.empty()) return r;
  double sum = 0;
  for (u64 t : x) sum += (double)t;
  size_t n = x.size();
  r.mean = sum / (double)n * nsPerTick;
  auto nth = [&](double frac) {
    size_t idx = (size_t)(frac * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    std::nth_element(x.begin(), x.begin() + idx, x.end());
    return (double)x[idx] * nsPerTick;
  };
  r.p50 = nth(0.50);
  r.p90 = nth(0.90);
  r.p99 = nth(0.99);
  r.p999 = nth(0.999);
  r.p9999 = nth(0.9999);
  std::nth_element(x.begin(), x.end() - 1, x.end());
  r.mx = (double)x[n - 1] * nsPerTick;
  return r;
}
// Overall and per-type (add/cancel/match) percentiles for one (variant, rate,
// burst) load run, plus the fraction of messages that started late (arrived
// before being picked up -- see the load loop) and the largest backlog
// observed, in messages.
struct LoadStat {
  bool ok = false;
  size_t n = 0;
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, mx = 0;
  double addP50 = 0, addP99 = 0, addP999 = 0, addMax = 0;
  double cxlP50 = 0, cxlP99 = 0, cxlP999 = 0, cxlMax = 0;
  double matchP50 = 0, matchP99 = 0, matchP999 = 0, matchMax = 0;
  double amdP50 = 0, amdP99 = 0, amdP999 = 0, amdMax = 0;
  double lateFrac = 0;
  u64 maxBacklog = 0;
  RunHist hist;  // filled only under hist=1
};
struct Variant {
  const char* name;
  std::vector<u64> hnd;    // message i's handle value (generation << 32 | ticket)
  std::vector<u32> hbook;  // message i's book: the look-ahead hint for cancel/amend
  u32 hw = 0;
  bool ok = false;
  double mb = 0;
  // stats=1, rt16 variants only: the engine's counters and census at the end
  // of a pass over the whole workload on a fresh engine. rt16hdr: the
  // correctness pass, message by message. rt16blk: a second pass, warm-up
  // message by message and the timed part through process() (statsNote says
  // which).
  bool hasStats = false;
  const char* statsNote = "per-message pass";
  lob::rt_stats stats;
  lob::rt_census census;
  std::function<void(const Workload&)> rec;
  std::function<double(const Workload&)> thr;
  std::function<OpLat(const Workload&, double)> lat;
  std::function<LoadStat(const Workload&, double, double, u32)>
      load;  // nsPerTick, rate (msg/s), burst
};
template <class B>
concept CountsStats = requires { requires B::COUNTS_STATS; };
template <class B>
static void bind(Variant& v) {
  v.name = B::name();
  v.rec = [&v](const Workload& w) {
    {
    B b(w.nBooks, 2 * w.liveTarget + 65536, false);
    std::vector<u64> h(w.nAdds);
    std::vector<u32> hb(w.nAdds);  // each order's book, kept beside its handle
    v.hnd.assign(w.msgs.size(), 0);
    v.hbook.assign(w.msgs.size(), 0);
    for (size_t i = 0; i < w.msgs.size(); ++i) {
      const Msg& m = w.msgs[i];
      if (m.type == ADD) {
        h[m.ext] = b.add(m.book * P + m.price, m.qty, m.ext);
        hb[m.ext] = m.book;
      } else if (m.type == CANCEL) {
        v.hnd[i] = h[m.ext];
        v.hbook[i] = hb[m.ext];
        b.cancel(v.hnd[i]);
      } else if (m.type == AMEND) {
        v.hnd[i] = h[m.ext];  // a re-add may hand back a new handle
        v.hbook[i] = hb[m.ext];
        h[m.ext] = b.amend(v.hnd[i], m.book * P + m.price, m.qty);
      } else
        b.match(m.book, m.qty);
    }
    v.hw = b.high_water();
    v.mb = b.mb();
    v.ok = std::string(B::name()).starts_with("noop") ||
           (b.cks == w.refCks && b.lots() == w.refLots);
    if constexpr (CountsStats<B> && !IsBlk<B>) {
      v.hasStats = true;
      v.stats = b.b.stats();
      v.census = b.b.census();
    }
    }  // the first engine is gone before the stats pass below makes another
    // A block variant's counters come from a second pass that drives the
    // timed part through process() in blocks, as the timed pass does, so the
    // block-size counters mean something. Warm-up goes message by message.
    if constexpr (CountsStats<B> && IsBlk<B>) {
      B counted_book(w.nBooks, v.hw + 1, true);
      const Msg* messages = w.msgs.data();
      const u64* handles = v.hnd.data();
      for (size_t index = 0; index < w.timedFrom; ++index)
        apply(counted_book, messages[index], handles[index]);
      counted_book.prepare(w, handles, v.hbook.data());
      const size_t timed_count = w.msgs.size() - w.timedFrom;
      for (size_t first = 0; first < timed_count;) {
        const size_t count = std::min<size_t>(g_blk, timed_count - first);
        counted_book.run(first, count, [](size_t, const auto&) {});
        first += count;
      }
      // The counters are only worth reading if this pass did what the
      // reference did: the same fills (checksum) and the same lots resting.
      if (counted_book.cks != w.refCks || counted_book.lots() != w.refLots) {
        v.ok = false;
        fprintf(stderr,
                "MISMATCH: %s stats pass through process() differs from the "
                "reference (cks %llu vs %llu, lots %llu vs %llu)\n",
                B::name(), (unsigned long long)counted_book.cks,
                (unsigned long long)w.refCks,
                (unsigned long long)counted_book.lots(),
                (unsigned long long)w.refLots);
      }
      v.hasStats = true;
      v.statsNote = "warm-up message by message, timed part through process()";
      v.stats = counted_book.b.stats();
      v.census = counted_book.b.census();
    }
  };
  v.thr = [&v](const Workload& w) {
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    double t0, t1;
    if constexpr (IsBlk<B>) {
      b.prepare(w, h, v.hbook.data());
      const size_t nt = n - w.timedFrom;
      t0 = now_ns();
      for (size_t k = 0; k < nt;) {
        const size_t cnt = std::min<size_t>(g_blk, nt - k);
        b.run(k, cnt, [](size_t, const auto&) {});
        k += cnt;
      }
      t1 = now_ns();
    } else {
      t0 = now_ns();
      for (size_t i = w.timedFrom; i < n; ++i) apply(b, m[i], h[i]);
      t1 = now_ns();
    }
    keep(b.cks);
    return (t1 - t0) / (double)(n - w.timedFrom);
  };
  v.lat = [&v](const Workload& w, double nsPerTick) {
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    std::vector<u32> lat[4];
    for (auto& x : lat) x.reserve(n - w.timedFrom);
    double sum = 0, sumk[4] = {0, 0, 0, 0};
    std::vector<std::vector<u32>> binned[4];
    for (auto& x : binned) x.resize(128);
    for (size_t i = w.timedFrom; i < n; ++i) {
      _mm_lfence();
      u64 t0 = __rdtsc();
      _mm_lfence();
      apply(b, m[i], h[i]);
      _mm_lfence();
      u64 t1 = __rdtsc();
      _mm_lfence();
      lat[m[i].type].push_back((u32)(t1 - t0));
      sum += (double)(t1 - t0);
      sumk[m[i].type] += (double)(t1 - t0);
      binned[m[i].type][w.bin[i] & 127].push_back((u32)(t1 - t0));
    }
    OpLat r;
    if (g_hist) {  // before the percentiles below reorder the samples
      for (int type = 0; type < 4; ++type) {
        r.hist.type[1 + type].add_ticks(lat[type], nsPerTick);
        r.hist.type[0].add_ticks(lat[type], nsPerTick);
      }
    }
    r.mean = sum / (double)(n - w.timedFrom) * nsPerTick;
    for (int k = 0; k < 4; ++k) {
      auto& x = lat[k];
      if (x.empty()) continue;
      r.mu[k] = sumk[k] / (double)x.size() * nsPerTick;
      size_t a = x.size() / 2, z = (size_t)(x.size() * 0.99);
      std::nth_element(x.begin(), x.begin() + a, x.end());
      r.p50[k] = x[a] * nsPerTick;
      std::nth_element(x.begin(), x.begin() + z, x.end());
      r.p99[k] = x[z] * nsPerTick;
    }
    for (int k = 0; k < 4; ++k)
      for (int bi = 0; bi < 128; ++bi) {
        auto& x = binned[k][bi];
        if (x.size() < 50) continue;  // too few to mean anything
        double sm = 0;
        for (u32 t : x) sm += t;
        size_t a = x.size() / 2, z = (size_t)(x.size() * 0.99);
        std::nth_element(x.begin(), x.begin() + a, x.end());
        double p50 = x[a] * nsPerTick;
        std::nth_element(x.begin(), x.begin() + z, x.end());
        r.bins.push_back({(u8)k, (u8)bi, (u32)x.size(),
                          sm / (double)x.size() * nsPerTick, p50,
                          x[z] * nsPerTick});
      }
    return r;
  };
  v.load = [&v](const Workload& w, double nsPerTick, double rateHz,
                u32 burstN) {
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    size_t nTimed = n - w.timedFrom;
    LoadStat ls;
    if (nTimed == 0) {
      ls.ok = std::string(B::name()).starts_with("noop") ||
              (b.cks == w.refCks && b.lots() == w.refLots);
      return ls;
    }
    u32 N = burstN < 1 ? 1 : burstN;
    // Ticks per message at rateHz, rounded to the nearest tick and floored at 1
    // -- on a coarse- ticking TSC (the AMD box ticks in ~10 ns steps) a very
    // high rate could otherwise round to 0.
    u64 period = (u64)(1e9 / (nsPerTick * rateHz) + 0.5);
    if (period < 1) period = 1;
    struct Rec {
      u64 ticks;
      u8 type;
    };
    std::vector<Rec> recs(nTimed);  // value-initialised: zeroed, so touched,
                                    // before the timed loop
    u64 maxBacklog = 0, prevArr = 0;
    size_t lateCount = 0;
    if constexpr (IsBlk<B>) b.prepare(w, h, v.hbook.data());  // before the clock starts
    _mm_lfence();
    u64 t0 = __rdtsc();
    _mm_lfence();
    if constexpr (IsBlk<B>) {
      // Block mode: each step takes every message that has arrived and is not
      // yet applied (at least the one it waited for), up to g_blk, and gives
      // each its own plain rdtsc as it completes.
      for (size_t k = 0; k < nTimed;) {
        u64 arr = t0 + (k / N) * (u64)N * period;
        u64 now = __rdtsc();
        bool late = now >= arr;
        if (!late) {
          do {
            now = __rdtsc();
          } while (now < arr);
        }
        u64 gmax = (now - t0) / ((u64)N * period);
        size_t lastArrived =
            (size_t)std::min<u64>((u64)nTimed - 1, (gmax + 1) * (u64)N - 1);
        u64 backlog = (u64)(lastArrived - k + 1);
        if (backlog > maxBacklog) maxBacklog = backlog;
        size_t cnt = (size_t)std::min<u64>(backlog, g_blk);
        lateCount += late ? cnt : cnt - 1;
        b.run(k, cnt, [&](size_t j, const auto&) {
          size_t kk = k + j;
          recs[kk].ticks = __rdtsc() - (t0 + (kk / N) * (u64)N * period);
          recs[kk].type = (u8)m[w.timedFrom + kk].type;
        });
        k += cnt;
      }
    } else
    for (size_t k = 0; k < nTimed; ++k) {
      size_t i = w.timedFrom + k;
      u64 arr = t0 + (k / N) * (u64)N * period;
      // One plain rdtsc per message: this read is also the previous message's
      // completion time. A serialised read after every message (lfence) cost
      // about 30 ns and stopped work on one message overlapping the next, which
      // swamped the 10 to 20 ns being measured (run 13, first try).
      u64 now = __rdtsc();
      if (k) recs[k - 1].ticks = now - prevArr;
      prevArr = arr;
      bool late = now >= arr;
      if (!late) {
        do {
          now = __rdtsc();
        } while (now < arr);
      } else
        ++lateCount;  // no pause: it would overshoot the arrival by tens of ns
      // Backlog: every timed message (this one included) whose arrival tick is
      // <= now and that has not been applied yet. Arrival only ever increases
      // with k, so that is a contiguous run ending at the last message whose
      // group has fully arrived by now.
      u64 gmax = (now - t0) / ((u64)N * period);
      size_t lastArrived =
          (size_t)std::min<u64>((u64)nTimed - 1, (gmax + 1) * (u64)N - 1);
      u64 backlog = (u64)(lastArrived - k + 1);
      if (backlog > maxBacklog) maxBacklog = backlog;
      apply(b, m[i], h[i]);
      recs[k].type = (u8)m[i].type;
    }
    if constexpr (!IsBlk<B>) recs[nTimed - 1].ticks = __rdtsc() - prevArr;
    keep(b.cks);
    ls.ok = std::string(B::name()).starts_with("noop") ||
            (b.cks == w.refCks && b.lots() == w.refLots);
    ls.n = nTimed;
    ls.lateFrac = (double)lateCount / (double)nTimed;
    ls.maxBacklog = maxBacklog;
    std::vector<u64> all, addL, cxlL, matL, amdL;
    all.reserve(nTimed);
    for (const Rec& rr : recs) {
      all.push_back(rr.ticks);
      if (rr.type == ADD)
        addL.push_back(rr.ticks);
      else if (rr.type == CANCEL)
        cxlL.push_back(rr.ticks);
      else if (rr.type == AMEND)
        amdL.push_back(rr.ticks);
      else
        matL.push_back(rr.ticks);
    }
    if (g_hist) {
      ls.hist.type[0].add_ticks(all, nsPerTick);
      ls.hist.type[1].add_ticks(addL, nsPerTick);
      ls.hist.type[2].add_ticks(cxlL, nsPerTick);
      ls.hist.type[3].add_ticks(matL, nsPerTick);
      ls.hist.type[4].add_ticks(amdL, nsPerTick);
    }
    PctFull af = pct_full(all, nsPerTick);
    ls.mean = af.mean;
    ls.p50 = af.p50;
    ls.p90 = af.p90;
    ls.p99 = af.p99;
    ls.p999 = af.p999;
    ls.p9999 = af.p9999;
    ls.mx = af.mx;
    PctFull pa = pct_full(addL, nsPerTick);
    ls.addP50 = pa.p50;
    ls.addP99 = pa.p99;
    ls.addP999 = pa.p999;
    ls.addMax = pa.mx;
    PctFull pc = pct_full(cxlL, nsPerTick);
    ls.cxlP50 = pc.p50;
    ls.cxlP99 = pc.p99;
    ls.cxlP999 = pc.p999;
    ls.cxlMax = pc.mx;
    PctFull pm = pct_full(matL, nsPerTick);
    ls.matchP50 = pm.p50;
    ls.matchP99 = pm.p99;
    ls.matchP999 = pm.p999;
    ls.matchMax = pm.mx;
    PctFull pd = pct_full(amdL, nsPerTick);
    ls.amdP50 = pd.p50;
    ls.amdP99 = pd.p99;
    ls.amdP999 = pd.p999;
    ls.amdMax = pd.mx;
    return ls;
  };
}

// ------------------------------------------------- VM noise calibration
[[maybe_unused]] static double cal_cpu() {
  u64 x = 88172645463325252ULL;
  double t0 = now_ns();
  for (int i = 0; i < 40000000; ++i) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  double t1 = now_ns();
  keep(x);
  return (t1 - t0) / 40e6;
}
static Arena g_chaseA;
static u32* g_chase = nullptr;
static const u32 CHASE_N = 1u << 23;
[[maybe_unused]] static double cal_mem() {
  if (!g_chase) {
    g_chaseA.init((size_t)CHASE_N * 4, true);
    g_chase = (u32*)g_chaseA.p;
    std::vector<u32> perm(CHASE_N);
    for (u32 i = 0; i < CHASE_N; ++i) perm[i] = i;
    Rng r(7);
    for (u32 i = CHASE_N - 1; i > 0; --i)
      std::swap(perm[i], perm[r.below(i + 1)]);
    for (u32 i = 0; i < CHASE_N; ++i)
      g_chase[perm[i]] = perm[(i + 1) % CHASE_N];
  }
  u32 p = 0;
  double t0 = now_ns();
  for (int i = 0; i < 3000000; ++i) p = g_chase[p];
  double t1 = now_ns();
  keep(p);
  return (t1 - t0) / 3e6;
}
[[maybe_unused]] static u64 steal_ticks() {
  std::ifstream f("/proc/stat");
  std::string cpu;
  u64 v[8] = {0};
  f >> cpu;
  for (int i = 0; i < 8; ++i) f >> v[i];
  return v[7];
}

// ------------------------------------------------- header engine adapters
// Benchmark book b is instrument b: an ADD rests on the SELL side at the given
// price; a MATCH is an immediate_or_cancel BUY at the most aggressive price,
// which can only trade against those resting sells. The u64 these variants
// pass around is the engine's handle (generation << 32 | ticket) whole; a
// cancel or amend needs no instrument, and the book travels in a parallel array
// (Variant::hbook) only as process()'s look-ahead hint. The owner of each add is
// the workload's per-order id (Msg::ext), which fills report and the checksum
// mixes, as before tickets carried a separate owner.
// Sized for the documented maximum run (up to 500 books, 10,000 resting orders
// per book -- liveTarget 5,000,000), with the same 2x + slack margin the
// harness's node-capacity hint uses. The constructors check the node pool and
// exit loudly rather than run out silently; raise the constants if a run ever
// needs more.
struct RT16HdrPolicy : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 10'100'000;
  static constexpr std::size_t max_live_orders = 5'100'000;
#ifdef LOB_RT16_NO_WIDE_ORDERS
  // Build with -DLOB_RT16_NO_WIDE_ORDERS to time rt16 with wide nodes compiled out.
  // Orders that rest must then be at most 65,535 lots (the generator keeps to it).
  static constexpr bool allow_wide_orders = false;
#endif
};
// The same, with the engine's counters on (stats=1).
struct RT16HdrStatsPolicy : RT16HdrPolicy {
  static constexpr bool collect_stats = true;
};
// The same pools with 32-bit running totals (rt32blk). A node holds 8 orders, so
// the same node_capacity serves the same live orders (every node holds at least
// one).
struct RT32HdrPolicy : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = RT16HdrPolicy::node_capacity;
  static constexpr std::size_t max_live_orders = RT16HdrPolicy::max_live_orders;
};
struct RT32HdrStatsPolicy : RT32HdrPolicy {
  static constexpr bool collect_stats = true;
};
// classic_engine's node_capacity counts 32-byte orders.
struct ClassicHdrPolicy : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 5'100'000;
  static constexpr std::size_t max_live_orders = 5'100'000;
};

// The request the block variants feed to process() for timed message i;
// h is the handle recorded for it (generation << 32 | ticket) and book the
// order's book, which cancel and amend carry as a look-ahead hint only.
template <class Book>
static lob::request to_request(const Msg& m, u64 h, u32 book) {
  static_assert(Book::levels_per_book == P);
  lob::request q{};
  if (m.type == ADD) {
    q.type = (u8)lob::request_type::add;
    q.instrument = m.book;
    q.price = m.price;
    q.qty = m.qty;
    q.owner = m.ext;
    q.side = (u8)Book::side::sell;
  } else if (m.type == CANCEL) {
    q.type = (u8)lob::request_type::cancel;
    q.instrument = book;
    q.handle = h;
  } else if (m.type == AMEND) {
    q.type = (u8)lob::request_type::amend;
    q.side = (u8)Book::side::sell;  // every resting order in the workload
    q.instrument = book;
    q.handle = h;
    q.price = m.price;
    q.qty = m.qty;
  } else {
    q.type = (u8)lob::request_type::add;
    q.instrument = m.book;
    q.price = Book::levels_per_book - 1;
    q.qty = m.qty;
    q.side = (u8)Book::side::buy;
    q.tif = (u8)Book::time_in_force::immediate_or_cancel;
  }
  return q;
}

// rt16hdr: lob::rt_engine<>, one call per message.
template <class Policy>
struct RT16HdrBase {
  using Book = lob::rt_engine<Policy>;
  using Handle = typename Book::handle;
  static constexpr bool COUNTS_STATS = Policy::collect_stats;
  static const char* name() {
    return Policy::total_bits == 32 ? "rt32hdr" : "rt16hdr";
  }
  Book b;
  u64 cks = 0;
  // capacity is the harness's generic per-phase sizing hint (2 * liveTarget
  // + 65536 while recording, node_high_water() + 1 while timing). The pools
  // are fixed on RT16HdrPolicy, so it only feeds the check below.
  RT16HdrBase(u32 nBooks, u32 capacity, bool) : b(nBooks) {
    // Only the node pool is checked here. Tickets bound live orders; a run that
    // outgrows max_live_orders gets rejects, which the reference check reports
    // as MISMATCH.
    if ((size_t)capacity > Book::node_capacity) {
      fprintf(stderr,
              "rt16hdr: this run needs more capacity than RT16HdrPolicy "
              "provides (capacity=%u, node_capacity=%zu, max_live_orders=%zu) "
              "-- raise RT16HdrPolicy's constants\n",
              capacity, Book::node_capacity, Book::max_live_orders);
      exit(1);
    }
  }
  static Handle unpack(u64 h) { return Handle(h); }
  u64 add(u32 g, u32 qty, u32 ext) {
    u32 book = g / Book::levels_per_book, price = g % Book::levels_per_book;
    auto res = b.add(book, Book::side::sell, price, qty, ext,
                     [](u32, u32, u32, u32, u32) {});
    return res.resting.value();
  }
  void cancel(u64 h) { b.cancel(unpack(h)); }
  u64 amend(u64 h, u32 g, u32 qty) {
    auto res = b.amend(unpack(h), g % Book::levels_per_book, qty,
                       [&](u32, u32 owner, u32 q, u32, u32) {
                         cks += mix(owner) * (u64)q;
                       });
    return res.resting.value();
  }
  void match(u32 book, u32 Qty) {
    b.add(
        book, Book::side::buy, Book::levels_per_book - 1, Qty, 0,
        [&](u32, u32 owner, u32 qty, u32, u32) {
          cks += mix(owner) * (u64)qty;
        },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return b.resting_lots(); }
  u32 high_water() const { return (u32)b.node_high_water(); }
  // high_water_bytes() counts the whole ID table (sized to max_live_orders, not to
  // this run), so subtract that fixed size to keep the column comparable.
  double mb() const {
    return (double)(b.high_water_bytes() - Book::max_live_orders * 8) / 1e6;
  }
};

// rt16blk: the same engine and policy, driven through process(). The harness
// builds the request array for the timed messages before the clock starts
// (that is the input side's work, not the matcher's) and hands process()
// blocks of at most g_blk requests. Warm-up still goes through add/cancel.
template <class Policy>
struct RT16BlkBase : RT16HdrBase<Policy> {
  using Base = RT16HdrBase<Policy>;
  using Base::Base;
  using Book = typename Base::Book;
  using Base::b;
  using Base::cks;
  static const char* name() {
    return Policy::total_bits == 32 ? "rt32blk" : "rt16blk";
  }
  static constexpr bool BLOCK = true;
  std::vector<lob::request> reqs;  // reqs[k] is timed message timedFrom + k
  // h[i] is message i's recorded handle, hb[i] its book (the look-ahead hint).
  void prepare(const Workload& w, const u64* h, const u32* hb) {
    reqs.resize(w.msgs.size() - w.timedFrom);
    for (size_t k = 0; k < reqs.size(); ++k)
      reqs[k] = to_request<Book>(w.msgs[w.timedFrom + k], h[w.timedFrom + k],
                                 hb[w.timedFrom + k]);
  }
  // Applies timed messages k .. k+cnt-1; done(j, result) gets j relative to k.
  template <class Done>
  void run(size_t k, size_t cnt, Done&& done) {
    b.process(
        std::span<const lob::request>(reqs.data() + k, cnt),
        [&](u32, u32 owner, u32 qty, u32, u32) {
          cks += mix(owner) * (u64)qty;
        },
        done);
  }
};

using RT16HdrT = RT16HdrBase<RT16HdrPolicy>;
using RT16BlkT = RT16BlkBase<RT16HdrPolicy>;
// stats=1 swaps these in for the two above.
using RT16HdrStatsT = RT16HdrBase<RT16HdrStatsPolicy>;
using RT16BlkStatsT = RT16BlkBase<RT16HdrStatsPolicy>;
// rt32blk, and with the counters on.
using RT32BlkT = RT16BlkBase<RT32HdrPolicy>;
using RT32BlkStatsT = RT16BlkBase<RT32HdrStatsPolicy>;

// noopblk: the floor for the block variants. It runs the same block loop as
// rt16blk and classicblk (requests built before the clock, taken a block at a
// time, the done callback stamped once per message) but keeps no book: each
// request is only read, so the read is not optimised away. What it measures is
// the harness; an engine's latency minus noopblk's is the book code. The
// per-message noop above is the floor for per-message passes (the serialised
// latency pass applies every variant that way).
struct NoopBlkBook : NoopBook {
  static const char* name() { return "noopblk"; }
  static constexpr bool BLOCK = true;
  using NoopBook::NoopBook;
  std::vector<lob::request> requests;  // requests[index] is timed message timedFrom + index
  void prepare(const Workload& workload, const u64* handles, const u32* books) {
    requests.resize(workload.msgs.size() - workload.timedFrom);
    for (size_t index = 0; index < requests.size(); ++index)
      requests[index] = to_request<RT16BlkT::Book>(
          workload.msgs[workload.timedFrom + index], handles[workload.timedFrom + index],
          books[workload.timedFrom + index]);
  }
  // Applies timed messages first .. first+count-1; done(offset, result) gets the
  // offset from first, as the engines' process() callback does.
  template <class Done>
  void run(size_t first, size_t count, Done&& done) {
    for (size_t offset = 0; offset < count; ++offset) {
      const lob::request& request = requests[first + offset];
      cks += (u64)request.qty + request.price + request.type + request.side;
      done(offset, 0);
    }
  }
};

// classicblk: lob::classic_engine<> (include/lob/classic/engine.hpp), the
// baseline with rt_engine's full contract (tickets, crossing check, results,
// leaves, rejects), driven exactly as rt16blk is: process() blocks of at most
// g_blk requests built before the clock starts, warm-up through add/cancel.
struct ClassicBlkT {
  using Book = lob::classic_engine<ClassicHdrPolicy>;
  using Handle = Book::handle;
  static const char* name() { return "classicblk"; }
  static constexpr bool BLOCK = true;
  Book b;
  u64 cks = 0;
  // The pool holds live orders; the harness's capacity hint is 2 * liveTarget
  // + 65536 (nodes, with slack), so only the ticket table bounds this run.
  ClassicBlkT(u32 nBooks, u32, bool) : b(nBooks) {}
  static Handle unpack(u64 h) { return Handle(h); }
  u64 add(u32 g, u32 qty, u32 ext) {
    u32 book = g / Book::levels_per_book, price = g % Book::levels_per_book;
    auto res = b.add(book, Book::side::sell, price, qty, ext,
                     [](u32, u32, u32, u32, u32) {});
    return res.resting.value();
  }
  void cancel(u64 h) { b.cancel(unpack(h)); }
  u64 amend(u64 h, u32 g, u32 qty) {
    auto res = b.amend(unpack(h), g % Book::levels_per_book, qty,
                       [&](u32, u32 owner, u32 q, u32, u32) {
                         cks += mix(owner) * (u64)q;
                       });
    return res.resting.value();
  }
  void match(u32 book, u32 Qty) {
    b.add(
        book, Book::side::buy, Book::levels_per_book - 1, Qty, 0,
        [&](u32, u32 owner, u32 qty, u32, u32) {
          cks += mix(owner) * (u64)qty;
        },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return b.resting_lots(); }
  u32 high_water() const { return (u32)b.node_high_water(); }
  // high_water_bytes() counts the whole ticket table; subtract it as rt16hdr does.
  double mb() const {
    return (double)(b.high_water_bytes() - Book::max_live_orders * 8) / 1e6;
  }
  std::vector<lob::request> reqs;  // reqs[k] is timed message timedFrom + k
  void prepare(const Workload& w, const u64* h, const u32* hb) {
    reqs.resize(w.msgs.size() - w.timedFrom);
    for (size_t k = 0; k < reqs.size(); ++k)
      reqs[k] = to_request<Book>(w.msgs[w.timedFrom + k], h[w.timedFrom + k],
                                 hb[w.timedFrom + k]);
  }
  template <class Done>
  void run(size_t k, size_t cnt, Done&& done) {
    b.process(
        std::span<const lob::request>(reqs.data() + k, cnt),
        [&](u32, u32 owner, u32 qty, u32, u32) {
          cks += mix(owner) * (u64)qty;
        },
        done);
  }
};
// The per-workload header line. Unchanged at amend=0 (scripts parse it).
[[maybe_unused]] static void print_workload(u32 nb, const Workload& w, const char* mix) {
  printf("\nbooks=%u live=%u mix=%s  (timed adds %zu, cancels %zu, matches %zu",
         nb, w.liveTarget, mix, w.nAdd, w.nCancel, w.nMatch);
  if (w.nAmendAll) printf(", amends %zu", w.nAmend);
  printf("; %zu warm-up msgs)\n", w.timedFrom);
}

// stats=1: prints one rt16 variant's counters and census as a compact block.
// Every counter comes from for_each_counter(), so a new counter shows up here
// and in the csv with no change to this code. Names are the engine's field
// names; lines wrap near 100 columns.
static double stat_pct(u64 part, u64 whole) {
  return whole ? 100.0 * (double)part / (double)whole : 0.0;
}
template <class Counters>
static void print_counter_lines(const Counters& counters) {
  size_t column = 100;
  counters.for_each_counter([&](const std::string& name, u64 value) {
    const std::string token = name + "=" + std::to_string(value);
    if (column + token.size() > 100) {
      printf("\n   ");
      column = 3;
    }
    printf(" %s", token.c_str());
    column += token.size() + 1;
  });
  printf("\n");
}
[[maybe_unused]] static void print_stats(const Variant& variant, u32 book_count,
                                         const char* mix_name) {
  const lob::rt_stats& stats = variant.stats;
  const lob::rt_census& census = variant.census;
  auto as_number = [](u64 value) { return (unsigned long long)value; };
  printf("  stats %s [stats on] (books=%u mix=%s; whole workload, %s)",
         variant.name, book_count, mix_name, variant.statsNote);
  print_counter_lines(stats);
  // The question the merge counters were added to answer: how often does a
  // node of each position fold when it comes due?
  printf("    fold rate at due time:");
  for (size_t position = 0; position < lob::rt_node_position_count; ++position) {
    const u64 folded = stats.due_folded_at[position];
    const u64 failed = stats.due_failed_at[position];
    printf("  %s %llu of %llu (%.1f%%)", lob::rt_node_position_names[position],
           as_number(folded), as_number(folded + failed),
           stat_pct(folded, folded + failed));
  }
  printf("\n  census %s", variant.name);
  print_counter_lines(census);
  const u64 books = census.books_with_orders ? census.books_with_orders : 1;
  const std::string busiest = census.books_with_orders
                                  ? std::to_string(census.busiest_book)
                                  : std::string("none");
  printf("    per book (%llu books with orders; busiest book %s): nodes max %llu mean "
         "%.1f, orders max %llu mean %.1f, levels max %llu mean %.1f, span max %llu "
         "mean %.1f ticks\n",
         as_number(census.books_with_orders), busiest.c_str(),
         as_number(census.max_nodes_per_book), (double)census.live_nodes / (double)books,
         as_number(census.max_orders_per_book), (double)census.live_orders / (double)books,
         as_number(census.max_levels_per_book),
         (double)census.levels_with_orders / (double)books,
         as_number(census.max_span_ticks), (double)census.sum_span_ticks / (double)books);
}
// The same numbers as rows of books,mix,variant,key,value.
[[maybe_unused]] static void write_stats_csv(FILE* out, const Variant& variant,
                                             u32 book_count, const char* mix_name) {
  auto write_row = [&](const std::string& key, u64 value) {
    fprintf(out, "%u,%s,%s,%s,%llu\n", book_count, mix_name, variant.name,
            key.c_str(), (unsigned long long)value);
  };
  variant.stats.for_each_counter(write_row);
  variant.census.for_each_counter(write_row);
}

#ifndef LOB_NO_MAIN  // the check programs and aeron_e2e include this file for
                     // the workload and the variants
int main(int argc, char** argv) {
  std::vector<u32> books;
  u32 perBook = 10000;
  size_t timed = 2000000;
  const char* csvName = "results.csv";
  std::string only;
  double churn = 2.0, amendFrac = 0, wideFrac = 0;
  Cfg defaults{};
  bool wideRest = defaults.wideRest;
  u64 seedOff = 0;  // seed=N: a different workload draw; 0 = the historical one
  std::vector<double> loadRates;
  std::vector<u32> burstSizes{1};
  bool loadMode = false;
  // LIST parsing shared by load= and burst=: comma-separated tokens, each
  // turned into T by parseOne.
  auto parse_list = [](const std::string& s, auto parseOne) {
    using T = decltype(parseOne(std::string()));
    std::vector<T> out;
    size_t i = 0;
    while (i <= s.size()) {
      size_t j = s.find(',', i);
      out.push_back(parseOne(
          s.substr(i, j == std::string::npos ? std::string::npos : j - i)));
      if (j == std::string::npos) break;
      i = j + 1;
    }
    return out;
  };
  auto parse_rate = [](const std::string& tok) {
    double mult = 1;
    std::string t = tok;
    if (!t.empty() && (t.back() == 'K' || t.back() == 'k')) {
      mult = 1e3;
      t.pop_back();
    } else if (!t.empty() && (t.back() == 'M' || t.back() == 'm')) {
      mult = 1e6;
      t.pop_back();
    }
    return atof(t.c_str()) * mult;
  };
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("per=", 0) == 0)
      perBook = (u32)atoi(a.c_str() + 4);
    else if (a.rfind("timed=", 0) == 0)
      timed = (size_t)atol(a.c_str() + 6);
    else if (a.rfind("csv=", 0) == 0)
      csvName = argv[i] + 4;
    else if (a.rfind("churn=", 0) == 0)
      churn = atof(a.c_str() + 6);
    else if (a.rfind("amend=", 0) == 0)
      amendFrac = atof(a.c_str() + 6);
    else if (a.rfind("wide=", 0) == 0)
      wideFrac = atof(a.c_str() + 5);
    else if (a.rfind("widerest=", 0) == 0)
      wideRest = atoi(a.c_str() + 9) != 0;
    else if (a.rfind("seed=", 0) == 0)
      seedOff = strtoull(a.c_str() + 5, nullptr, 10);
    else if (a.rfind("stats=", 0) == 0)
      g_stats = atoi(a.c_str() + 6) != 0;
    else if (a.rfind("hist=", 0) == 0)
      g_hist = atoi(a.c_str() + 5) != 0;
    else if (a.rfind("blk=", 0) == 0)
      g_blk = (u32)std::max(1, atoi(a.c_str() + 4));
    else if (a.rfind("only=", 0) == 0)
      only = a.substr(5);
    else if (a.rfind("load=", 0) == 0) {
      loadMode = true;
      loadRates = parse_list(a.substr(5), parse_rate);
    } else if (a.rfind("burst=", 0) == 0)
      burstSizes = parse_list(a.substr(6), [](const std::string& t) {
        return (u32)atoi(t.c_str());
      });
    else
      books.push_back((u32)atoi(a.c_str()));
  }
  if (books.empty()) books = {1, 10};
  u64 t0 = __rdtsc();
  double a = now_ns();
  while (now_ns() - a < 2e8) {
  }
  double nsPerTick = (now_ns() - a) / (double)(__rdtsc() - t0);
  printf("tsc %.3f GHz, %u orders per book, %zu timed messages",
         1.0 / nsPerTick, perBook, timed);
  if (amendFrac > 0) printf(", amend=%g", amendFrac);
  if (wideFrac > 0) printf(", wide=%g", wideFrac);
  printf("\n");

  std::vector<double> calC, calM;
  u64 steal0 = steal_ticks();
  auto calibrate = [&]() {
    calC.push_back(cal_cpu());
    calM.push_back(cal_mem());
  };
  for (int i = 0; i < 5; ++i) calibrate();

  const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  const int R = 5, MAXV = 6;
  FILE* csv = fopen(csvName, "w");
  FILE* bcsv = fopen((std::string(csvName) + ".bins.csv").c_str(), "w");
  fprintf(bcsv, "books,mix,variant,type,size,depth,queue,count,mean,p50,p99\n");
  fprintf(csv,
          "books,live,mix,variant,thr_min,thr_med,thr_max,lat_mean,add_p50,"
          "cancel_p50,match_p50,add_p99,cancel_p99,match_p99,slots,mb,ok,add_"
          "mean,cancel_mean,match_mean,amend_p50,amend_p99,amend_mean,stats\n");
  FILE* scsv = nullptr;
  if (g_stats) {
    scsv = fopen((std::string(csvName) + ".stats.csv").c_str(), "w");
    if (!scsv) {
      perror("stats csv");
      return 1;
    }
    fprintf(scsv, "books,mix,variant,key,value\n");
  }
  FILE* hcsv = nullptr;
  if (g_hist) {
    hcsv = fopen((std::string(csvName) + ".hist.csv").c_str(), "w");
    if (!hcsv) {
      perror("hist csv");
      return 1;
    }
    fputs(kHistHeader, hcsv);
  }
  FILE* lcsv = nullptr;
  if (loadMode) {
    lcsv = fopen((std::string(csvName) + ".load.csv").c_str(), "w");
    fprintf(
        lcsv,
        "books,mix,variant,rate,burst,ok,n,mean,p50,p90,p99,p999,p9999,max,add_"
        "p50,add_p99,add_p999,add_max,cancel_p50,cancel_p99,cancel_p999,cancel_"
        "max,match_p50,match_p99,match_p999,match_max,late_frac,max_backlog,"
        "amend_p50,amend_p99,amend_p999,amend_max,stats\n");
  }
  for (u32 nb : books)
    // retired: the 1-lots and small mixes (settled). To bring them back, start
    // mixi at 0.
    for (int mixi = 2; mixi < 4; ++mixi) {
      Cfg c{nb, perBook, mixi, 0.5, timed, churn, 99 + nb * 7 + mixi + seedOff * 1000,
            amendFrac, wideFrac, wideRest};
      Workload w = generate(c);
      std::array<Variant, MAXV> v;
      int NV = 0;
      auto want = [&](const char* nm, bool dflt) {
        if (only.empty()) return dflt;
        if (only == "all") return true;
        return ("," + only + ",").find("," + std::string(nm) + ",") !=
               std::string::npos;
      };
      if (want("noop", loadMode)) bind<NoopBook>(v.at(NV++));
      if (want("noopblk", false)) bind<NoopBlkBook>(v.at(NV++));
      if (want("rt16hdr", false)) {
        if (g_stats) bind<RT16HdrStatsT>(v.at(NV++));
        else bind<RT16HdrT>(v.at(NV++));
      }
      if (want("rt16blk", true)) {
        if (g_stats) bind<RT16BlkStatsT>(v.at(NV++));
        else bind<RT16BlkT>(v.at(NV++));
      }
      if (want("rt32blk", false)) {
        if (g_stats) bind<RT32BlkStatsT>(v.at(NV++));
        else bind<RT32BlkT>(v.at(NV++));
      }
      if (want("classicblk", true)) bind<ClassicBlkT>(v.at(NV++));
      if (NV == 0) {
        fprintf(stderr, "no variant matches only=%s\n", only.c_str());
        return 1;
      }
      for (int k = 0; k < NV; ++k)
        v[k].rec(w);  // correctness check: runs in every mode
      const bool am = w.nAmend > 0;
      // stats=1: the counters of each rt16 variant, once the header line is out.
      auto report_stats = [&]() {
        if (!g_stats) return;
        for (int index = 0; index < NV; ++index) {
          if (v[index].hasStats) {
            print_stats(v[index], nb, mixName[mixi]);
            write_stats_csv(scsv, v[index], nb, mixName[mixi]);
          } else {
            printf("  stats: not supported for %s\n", v[index].name);
          }
        }
      };
      if (loadMode) {
        print_workload(nb, w, mixName[mixi]);
        report_stats();
        for (int k = 0; k < NV; ++k) {
          for (double rate : loadRates) {
            for (u32 burst : burstSizes) {
              LoadStat ls = v[k].load(w, nsPerTick, rate, burst);
              printf(
                  "  %-13s rate %10.0f burst %5u n %8zu %s | mean %6.1f p50 "
                  "%6.1f p90 %7.1f p99 %8.1f p999 %9.1f p9999 %10.1f max "
                  "%10.1f | add p50 %6.1f p99 %8.1f | cxl p50 %6.1f p99 %8.1f "
                  "| match p50 %6.1f p99 %8.1f | late %5.2f%% backlog %llu%s\n",
                  v[k].name, rate, burst, ls.n, ls.ok ? "OK" : "MISMATCH",
                  ls.mean, ls.p50, ls.p90, ls.p99, ls.p999, ls.p9999, ls.mx,
                  ls.addP50, ls.addP99, ls.cxlP50, ls.cxlP99, ls.matchP50,
                  ls.matchP99, ls.lateFrac * 100.0,
                  (unsigned long long)ls.maxBacklog,
                  v[k].hasStats ? "  [stats on: not a clean timing]" : "");
              if (am)
                printf("  %-13s   amend p50 %6.1f p99 %8.1f p999 %9.1f max %10.1f\n",
                       "", ls.amdP50, ls.amdP99, ls.amdP999, ls.amdMax);
              fprintf(lcsv,
                      "%u,%s,%s,%.0f,%u,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.4f,%llu,%.2f,%.2f,%.2f,%.2f,%d\n",
                      nb, mixName[mixi], v[k].name, rate, burst, (int)ls.ok,
                      ls.n, ls.mean, ls.p50, ls.p90, ls.p99, ls.p999, ls.p9999,
                      ls.mx, ls.addP50, ls.addP99, ls.addP999, ls.addMax,
                      ls.cxlP50, ls.cxlP99, ls.cxlP999, ls.cxlMax, ls.matchP50,
                      ls.matchP99, ls.matchP999, ls.matchMax, ls.lateFrac,
                      (unsigned long long)ls.maxBacklog, ls.amdP50, ls.amdP99,
                      ls.amdP999, ls.amdMax, (int)v[k].hasStats);
              if (hcsv) {
                char rateText[32], burstText[32];
                snprintf(rateText, sizeof rateText, "%.0f", rate);
                snprintf(burstText, sizeof burstText, "%u", burst);
                write_hist_rows(hcsv, nb, mixName[mixi], v[k].name, rateText,
                                burstText, ls.hist);
              }
            }
          }
        }
        fflush(stdout);
        fflush(lcsv);
      } else {
        std::vector<double> t[MAXV];
        OpLat ol[MAXV];
        for (int rep = 0; rep < R; ++rep)
          for (int k = 0; k < NV; ++k) t[k].push_back(v[k].thr(w));
        for (int k = 0; k < NV; ++k) ol[k] = v[k].lat(w, nsPerTick);
        calibrate();
        print_workload(nb, w, mixName[mixi]);
        report_stats();
        for (int k = 0; k < NV; ++k) {
          std::sort(t[k].begin(), t[k].end());
          printf(
              "  %-13s thr ns/msg min %6.1f med %6.1f max %6.1f | lat mean "
              "%6.1f  p50 add %5.0f cxl %5.0f match %5.0f | p99 add %5.0f cxl "
              "%5.0f match %5.0f | mean add %5.1f cxl %5.1f match %5.1f | %8u "
              "slots %7.1f MB %s%s\n",
              v[k].name, t[k][0], t[k][R / 2], t[k][R - 1], ol[k].mean,
              ol[k].p50[0], ol[k].p50[1], ol[k].p50[2], ol[k].p99[0],
              ol[k].p99[1], ol[k].p99[2], ol[k].mu[0], ol[k].mu[1], ol[k].mu[2],
              v[k].hw, v[k].mb, v[k].ok ? "OK" : "MISMATCH",
              v[k].hasStats ? "  [stats on: not a clean timing]" : "");
          if (am)
            printf("  %-13s amend p50 %5.0f p99 %5.0f mean %5.1f\n", "",
                   ol[k].p50[3], ol[k].p99[3], ol[k].mu[3]);
          fprintf(csv,
                  "%u,%u,%s,%s,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%."
                  "1f,%u,%.1f,%d,%.2f,%.2f,%.2f,%.1f,%.1f,%.2f,%d\n",
                  nb, w.liveTarget, mixName[mixi], v[k].name, t[k][0],
                  t[k][R / 2], t[k][R - 1], ol[k].mean, ol[k].p50[0],
                  ol[k].p50[1], ol[k].p50[2], ol[k].p99[0], ol[k].p99[1],
                  ol[k].p99[2], v[k].hw, v[k].mb, (int)v[k].ok, ol[k].mu[0],
                  ol[k].mu[1], ol[k].mu[2], ol[k].p50[3], ol[k].p99[3],
                  ol[k].mu[3], (int)v[k].hasStats);
        }
        if (hcsv)
          for (int variant_index = 0; variant_index < NV; ++variant_index)
            write_hist_rows(hcsv, nb, mixName[mixi], v[variant_index].name, "", "",
                            ol[variant_index].hist);
        for (int variant_index = 0; variant_index < NV; ++variant_index)
          for (const BinStat& bin : ol[variant_index].bins)
            fprintf(bcsv, "%u,%s,%s,%s,%s,%s,%s,%u,%.2f,%.1f,%.1f\n", nb,
                    mixName[mixi], v[variant_index].name,
                    bin.type == ADD      ? "add"
                    : bin.type == CANCEL ? "cancel"
                    : bin.type == AMEND  ? "amend"
                                         : "match",
                    kSizeBin[bin.bin & 7], kDepthBin[(bin.bin >> 3) & 3],
                    kQueueBin[bin.type][(bin.bin >> 5) & 3], bin.n, bin.mean,
                    bin.p50, bin.p99);
        fflush(stdout);
        fflush(csv);
        fflush(bcsv);
      }
    }
  fclose(csv);
  fclose(bcsv);
  if (lcsv) fclose(lcsv);
  if (hcsv) fclose(hcsv);
  if (scsv) fclose(scsv);
  for (int i = 0; i < 5; ++i) calibrate();
  auto spread = [](std::vector<double> x, const char* nm) {
    std::sort(x.begin(), x.end());
    printf(
        "noise %-4s n=%zu  min %.3f  med %.3f  max %.3f ns/op  (max/min "
        "%.2fx)\n",
        nm, x.size(), x[0], x[x.size() / 2], x.back(), x.back() / x[0]);
  };
  printf("\n");
  spread(calC, "cpu");
  spread(calM, "mem");
  printf("steal ticks during run: %llu\n",
         (unsigned long long)(steal_ticks() - steal0));
  std::ifstream mi("/proc/meminfo");
  std::string line;
  while (std::getline(mi, line))
    if (line.rfind("AnonHugePages", 0) == 0)
      printf("%s (at exit)\n", line.c_str());
  return 0;
}
#endif
