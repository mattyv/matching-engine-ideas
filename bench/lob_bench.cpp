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
#include <charconv>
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
#include <string_view>
#include <vector>

#include "huge_page_report.hpp"
#include "lob/classic/engine.hpp"
#include "lob/rt/engine.hpp"

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu;
static const u32 kLevelsPerBook = 128;  // price levels per book in the workload
// The levels in each engine's books. -DLOB_BENCH_LEVELS=132 gives every engine
// spare levels that the workload never uses, to time the staggered width
// (lob::staggered_levels) against 128. 132 is staggered for 16-byte level
// entries (rt16, classic); rt32's 32-byte entries are staggered at 130.
#ifndef LOB_BENCH_LEVELS
#define LOB_BENCH_LEVELS 128
#endif
static constexpr u32 kEngineLevels = LOB_BENCH_LEVELS;
static_assert(kEngineLevels >= kLevelsPerBook);
// Where the generated messages, handles and hints live, which the timed loops
// read: huge pages, like the engines. A harness that forks (aeron_e2e) sets
// ordinary memory before it generates any, because a private page from the
// reserved pool cannot be safely shared with a child.
static std::pmr::memory_resource* g_inputMemory = &lob::huge_page_resource();

// Pack or split the workload's flat book-and-price level index.
static inline size_t level_index(u32 book, u32 price) { return (size_t)book * kLevelsPerBook + price; }
static inline u32 book_of(u32 level) { return level / kLevelsPerBook; }
static inline u32 price_of(u32 level) { return level % kLevelsPerBook; }

static inline u64 mix(u64 value) {
  value ^= value >> 33;
  value *= 0xff51afd7ed558ccdULL;
  value ^= value >> 33;
  value *= 0xc4ceb9fe1a85ec53ULL;
  value ^= value >> 33;
  return value;
}
static inline void keep(u64 value) { asm volatile("" : : "r"(value) : "memory"); }
struct WorkloadRng {
  u64 state;
  explicit WorkloadRng(u64 seed) : state(seed * 0x9E3779B97F4A7C15ULL + 1) {}
  u64 next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }
  double unit_interval() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
  u32 below(u32 limit) { return (u32)((next() >> 32) * (u64)limit >> 32); }
};

struct Arena {
  void* base = nullptr;
  size_t mappedBytes = 0;
  void init(size_t bytes, bool touch) {
    mappedBytes = lob::detail::rounded_to_huge_pages(bytes);
    if (!mappedBytes) mappedBytes = lob::detail::huge_page_size;
    base = lob::detail::map_huge_pages(mappedBytes);
    if (base == MAP_FAILED) {
      perror("mmap");
      exit(1);
    }
    if (touch) memset(base, 0, mappedBytes);
  }
  ~Arena() {
    if (base) munmap(base, mappedBytes);
  }
};


static u32 g_maxBlockRequests = 64;  // blk=N: cap on a process() block
[[maybe_unused]] static bool g_collectStats = false;  // stats=1: rt16 variants count and report (see main)

// AMEND (amend=F): orderId names the live order; book, price and qty are its new
// price and size. Same price and a lower size reduces in place (keeps queue
// priority); anything else is cancel + re-add at the back, as
// lob::rt_engine::amend() does. Adds are all sells, so a re-add never trades.
enum message_kind : u32 { ADD = 0, CANCEL = 1, MATCH = 2, AMEND = 3 };
struct Message {
  u32 type, book, price, qty, orderId;
};

// Classify synthetic requests and the type codes recorded for their samples.
static inline message_kind kind_of(u32 type) {
  return type == ADD ? ADD : type == CANCEL ? CANCEL : type == AMEND ? AMEND : MATCH;
}
static inline message_kind kind_of(const Message& request) { return kind_of(request.type); }

// Give each synthetic kind its CSV label.
static const char* kind_name(message_kind kind) {
  switch (kind) {
    case ADD: return "add";
    case CANCEL: return "cancel";
    case AMEND: return "amend";
    default: return "match";
  }
}

// ---------------------------------------------------------------- noop
struct NoopBook {
  static const char* name() { return "noop"; }
  u64 checksum = 0;
  NoopBook(u32, u32, bool) {}
  u64 add(u32 level, u32 qty, u32 orderId) {
    keep(level + qty + orderId);
    return 0;
  }
  void cancel(u64 handle) { keep(handle); }
  u64 amend(u64 handle, u32 level, u32 qty) {
    keep(handle + level + qty);
    return handle;
  }
  void match(u32 book, u32 qty) { keep(book + qty); }
  u64 lots() const { return 0; }
  u32 high_water() const { return 0; }
  double megabytes() const { return 0; }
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
static inline u8 size_bin(u32 qty) {
  return qty <= 1 ? 0 : qty <= 4 ? 1 : qty <= 19 ? 2 : qty <= 99 ? 3 : 4;
}
static inline u8 depth_bin(u32 price) {
  return price == 0 ? 0 : price <= 7 ? 1 : price <= 31 ? 2 : 3;
}
// Group adds by how many orders are already at the price.
static inline u8 queue_bin_for_add(u32 resting) {
  return resting == 0 ? 0 : resting <= 15 ? 1 : resting <= 63 ? 2 : 3;
}

// Group cancels by the order's arrival relative to the queue ends.
static inline u8 queue_bin_for_cancel(u32 seq, u32 oldest, u32 newest) {
  return seq == oldest ? 0 : seq == newest ? 3
                        : (u64)(seq - oldest) * 2 < (u64)(newest - oldest) ? 1 : 2;
}

// Group matches by the number of resting orders they touch.
static inline u8 sweep_bin(u32 touched) {
  return touched <= 1 ? 0 : touched <= 3 ? 1 : touched <= 7 ? 2 : 3;
}

// Pack and unpack the size, depth and queue fields of a bin label.
static constexpr int kBinLabels = 128;
static constexpr size_t kMinBinSamples = 50;
static inline u8 make_bin(u8 sizeBin, u8 depthBin, u8 queueBin) {
  return (u8)(sizeBin | (depthBin << 3) | (queueBin << 5));
}
static inline u8 bin_size(u8 label) { return label & 7; }
static inline u8 bin_depth(u8 label) { return (label >> 3) & 3; }
static inline u8 bin_queue(u8 label) { return (label >> 5) & 3; }
struct Workload {
  std::pmr::vector<u8> bin{g_inputMemory};  // one label per message, parallel to messages
  std::pmr::vector<Message> messages{g_inputMemory};
  size_t timedFrom = 0;
  u32 totalAdds = 0, bookCount = 0, liveTarget = 0;
  u64 referenceChecksum = 0, refLots = 0;
  u64 refOrders = 0;   // orders resting at the end of the workload
  std::vector<u32> refBookOrders;  // the same, for each benchmark book
  u64 refTraded = 0;   // resting orders traded (whole or in part), all matches
  size_t nAdd = 0, nCancel = 0, nMatch = 0, nAmend = 0;
  size_t nAmendAll = 0;  // amends anywhere, warm-up included
};
enum size_mix { one_lot, small, large, mixed };

struct WorkloadConfig {
  u32 bookCount, perBook;
  size_mix mix;
  double locality;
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

static u32 draw_qty(WorkloadRng& rng, size_mix mix) {
  constexpr double kSmallLotContinuation = 0.7;
  constexpr double kMixedOneLotCutoff = 0.50;
  constexpr double kMixedFiveLotCutoff = 0.75;
  constexpr double kMixedTwentyLotCutoff = 0.90;
  constexpr double kMixedHundredLotCutoff = 0.98;

  if (mix == one_lot) return 1;
  if (mix == small) {
    u32 qty = 1;
    while (qty < 20 && rng.unit_interval() < kSmallLotContinuation) ++qty;
    return qty;
  }
  if (mix == large) return 40 + rng.below(361);
  // mix 3, "mixed": an assumed exchange-like spread, not fitted to any data.
  // Half the orders are one lot, sizes cluster on round numbers, and a 2% tail
  // of 200 to 1000 lots carries about 60% of the volume. Median 1 lot, mean
  // about 20, 98% of orders under 256 lots.
  double draw = rng.unit_interval();
  if (draw < kMixedOneLotCutoff) return 1;
  if (draw < kMixedFiveLotCutoff) return 2 + rng.below(4);  // 2-5
  if (draw < kMixedTwentyLotCutoff) {
    u32 lotChoice = rng.below(5);
    return lotChoice < 2 ? 10 : lotChoice == 2 ? 20 : 6 + rng.below(15);
  }  // 6-20
  if (draw < kMixedHundredLotCutoff) {
    u32 lotChoice = rng.below(5);
    return lotChoice == 0 ? 25 : lotChoice == 1 ? 50 : lotChoice == 2 ? 100 : 21 + rng.below(80);
  }                               // 21-100
  return 100 * (2 + rng.below(9));  // 200-1000
}
static u32 draw_match(WorkloadRng& rng, size_mix mix) {
  if (mix == one_lot) return 1 + rng.below(5);
  if (mix == small) return 1 + rng.below(10);
  if (mix == large) return 40 + rng.below(361);
  return draw_qty(rng, mixed) +
         draw_qty(rng, mixed);  // aggressors run a little larger than resting orders
}

// wide=F: a size from 65536 to 262143 lots. size_bin() puts these in its top
// bin (100+). Keep F small: engine level totals are u32, so a level must stay
// under 4 billion lots (per=10000, F<=0.05 is far below that).
static u32 draw_wide(WorkloadRng& rng) { return 65536 + rng.below(262144 - 65536); }

static Workload generate(const WorkloadConfig& config) {
  constexpr u32 kRecentRing = 4096;
  constexpr double kAmendReductionFraction = 0.7;
  constexpr double kMatchFraction = 0.05;
  constexpr double kAddFractionBelowTarget = 0.6;
  constexpr double kAddFractionAtTarget = 0.4;
  constexpr double kStepsPerChurnOrder = 2.1;

  // seq: arrival order at the order's current level. Equal to its index
  // unless an amend re-added it, so amend=0 workloads are unchanged.
  struct RestingOrder {
    u32 level, qty;
    bool alive;
    u32 seq;
  };
  // A queue entry is stale once its order is dead or re-added elsewhere.
  struct QueueEntry {
    u32 orderId, seq;
  };
  Workload workload;
  workload.bookCount = config.bookCount;
  WorkloadRng rng(config.seed);
  u32 target = config.bookCount * config.perBook;
  workload.liveTarget = target;
  size_t levelCount = (size_t)config.bookCount * kLevelsPerBook;
  std::vector<RestingOrder> orders;
  std::vector<std::deque<QueueEntry>> queues(levelCount);
  u32 nextArrival = 0;
  std::vector<u64> levelLots(levelCount, 0);
  std::vector<u32> levelOrderCounts(levelCount, 0);
  std::vector<u32> live, livePositions;
  std::vector<u32> recent(kRecentRing, NIL);
  u32 recentCursor = 0;
  auto pick_book = [&]() {
    double draw = rng.unit_interval();
    u32 book = (u32)(config.bookCount * draw * draw);
    return book >= config.bookCount ? config.bookCount - 1 : book;
  };
  auto kill = [&](u32 orderId) {
    u32 livePosition = livePositions[orderId], last = live.back();
    live[livePosition] = last;
    livePositions[last] = livePosition;
    live.pop_back();
    livePositions[orderId] = NIL;
    orders[orderId].alive = false;
    --levelOrderCounts[orders[orderId].level];
  };
  auto do_add = [&]() {
    u32 book = pick_book();
    double draw = rng.unit_interval();
    u32 price = (u32)(kLevelsPerBook * draw * draw);
    if (price >= kLevelsPerBook) price = kLevelsPerBook - 1;
    u32 level = level_index(book, price), qty = draw_qty(rng, config.mix), orderId = (u32)orders.size();
    if (config.wide > 0 && config.wideRest && rng.unit_interval() < config.wide) qty = draw_wide(rng);
    orders.push_back({level, qty, true, nextArrival});
    queues[level].push_back({orderId, nextArrival++});
    levelLots[level] += qty;
    livePositions.push_back((u32)live.size());
    live.push_back(orderId);
    recent[recentCursor++ & (kRecentRing - 1)] = orderId;
    u32 restingCount = levelOrderCounts[level]++;
    workload.bin.push_back(make_bin(size_bin(qty), depth_bin(price), queue_bin_for_add(restingCount)));
    workload.messages.push_back({ADD, book, price, qty, orderId});
    workload.refLots += qty;
  };
  auto valid = [&](const QueueEntry& entry) {
    return orders[entry.orderId].alive && orders[entry.orderId].seq == entry.seq;
  };
  auto pick_live = [&]() {  // cancel's and amend's target
    u32 orderId = NIL;
    if (config.locality > 0 && rng.unit_interval() < config.locality)
      for (int attempt = 0; attempt < 4 && orderId == NIL; ++attempt) {
        u32 candidate = recent[rng.below(kRecentRing)];
        if (candidate != NIL && orders[candidate].alive) orderId = candidate;
      }
    if (orderId == NIL) orderId = live[rng.below((u32)live.size())];
    return orderId;
  };
  auto do_cancel = [&]() {
    u32 orderId = pick_live();
    {  // seq rises with arrival, so within a level it gives the queue order
      auto& queue = queues[orders[orderId].level];
      while (!valid(queue.front())) queue.pop_front();
      while (!valid(queue.back())) queue.pop_back();
      u32 arrival = orders[orderId].seq, oldest = queue.front().seq, newest = queue.back().seq;
      u8 where = queue_bin_for_cancel(arrival, oldest, newest);
      workload.bin.push_back(make_bin(size_bin(orders[orderId].qty),
                                      depth_bin(price_of(orders[orderId].level)), where));
    }
    levelLots[orders[orderId].level] -= orders[orderId].qty;
    workload.refLots -= orders[orderId].qty;
    kill(orderId);
    workload.messages.push_back({CANCEL, 0, 0, 0, orderId});
  };
  // 70% size down in place (new size uniform in [1, old-1]); 30%, or any
  // 1-lot, a price move of 1-3 ticks either way at the same size (re-added at
  // the back). All resting orders are sells and matches are IOC, so nothing
  // ever crosses. The live count does not change.
  auto do_amend = [&]() {
    u32 orderId = pick_live();
    RestingOrder& order = orders[orderId];
    const u32 book = book_of(order.level), price = price_of(order.level), old = order.qty;
    const bool move = old == 1 || rng.unit_interval() >= kAmendReductionFraction;
    workload.bin.push_back(make_bin(size_bin(old), depth_bin(price), move ? 1 : 0));
    if (!move) {
      const u32 newQty = 1 + rng.below(old - 1);
      order.qty = newQty;
      levelLots[order.level] -= old - newQty;
      workload.refLots -= old - newQty;
      workload.messages.push_back({AMEND, book, price, newQty, orderId});
      return;
    }
    const u32 priceDelta = 1 + rng.below(3);
    const bool up = rng.below(2) != 0;
    u32 newPrice = up ? price + priceDelta : price - priceDelta;  // wraps past 0: caught below
    if (newPrice >= kLevelsPerBook) newPrice = up ? price - priceDelta : price + priceDelta;
    levelLots[order.level] -= old;
    --levelOrderCounts[order.level];
    order.level = level_index(book, newPrice);
    levelLots[order.level] += old;
    ++levelOrderCounts[order.level];
    order.seq = nextArrival++;
    queues[order.level].push_back({orderId, order.seq});
    workload.messages.push_back({AMEND, book, newPrice, old, orderId});
  };
  auto do_match = [&]() {
    u32 book = pick_book(), remainingQty = draw_match(rng, config.mix);
    if (config.wide > 0 && rng.unit_interval() < config.wide) remainingQty = draw_wide(rng);
    workload.messages.push_back({MATCH, book, 0, remainingQty, 0});
    u32 touched = 0;
    u8 sizeBin = size_bin(remainingQty);
    size_t binIndex = workload.bin.size();
    workload.bin.push_back(0);
    for (u32 price = 0; price < kLevelsPerBook && remainingQty; ++price) {
      size_t level = level_index(book, price);
      while (levelLots[level] && remainingQty) {
        if (!valid(queues[level].front())) {
          queues[level].pop_front();
          continue;
        }
        u32 orderId = queues[level].front().orderId;
        u32 filledQty = remainingQty < orders[orderId].qty ? remainingQty : orders[orderId].qty;
        workload.referenceChecksum += mix(orderId) * filledQty;
        orders[orderId].qty -= filledQty;
        levelLots[level] -= filledQty;
        workload.refLots -= filledQty;
        remainingQty -= filledQty;
        ++touched;
        ++workload.refTraded;
        if (orders[orderId].qty == 0) {
          kill(orderId);
          queues[level].pop_front();
        }
      }
    }
    workload.bin[binIndex] = make_bin(sizeBin, 0, sweep_bin(touched));
  };
  auto step = [&](bool count) {
    // amend=0 draws nothing extra, so existing workloads are unchanged.
    if (config.amend > 0 && !live.empty() && rng.unit_interval() < config.amend) {
      do_amend();
      ++workload.nAmendAll;
      if (count) ++workload.nAmend;
      return;
    }
    double draw = rng.unit_interval();
    if (draw < kMatchFraction) {
      do_match();
      if (count) ++workload.nMatch;
      return;
    }
    double pAdd = live.size() < target ? kAddFractionBelowTarget : kAddFractionAtTarget;
    if (live.empty() || rng.unit_interval() < pAdd) {
      do_add();
      if (count) ++workload.nAdd;
    } else {
      do_cancel();
      if (count) ++workload.nCancel;
    }
  };
  while (live.size() < target) do_add();
  size_t churnMessages = (size_t)(config.churn * kStepsPerChurnOrder * target);
  for (size_t stepIndex = 0; stepIndex < churnMessages; ++stepIndex) step(false);
  workload.timedFrom = workload.messages.size();
  for (size_t stepIndex = 0; stepIndex < config.timed; ++stepIndex) step(true);
  workload.totalAdds = (u32)orders.size();
  workload.refOrders = live.size();
  workload.refBookOrders.assign(config.bookCount, 0);
  for (u32 resting : live) ++workload.refBookOrders[book_of(orders[resting].level)];
  return workload;
}

// Leave room for the order count to fluctuate while recording handles.
static inline u32 recording_node_capacity(u32 liveTarget) {
  return 2 * liveTarget + 65536;
}

// Check the fill checksum and remaining lots against the generated workload.
template <class Book>
static bool matches_reference(const Book& book, const Workload& workload) {
  return book.checksum == workload.referenceChecksum && book.lots() == workload.refLots;
}

// -------------------------------------------------------------- harness
// A variant with BLOCK is driven through prepare() and run(), not apply();
// the others (noop, rt16hdr) take one call per message through apply().
template <class Adapter>
inline constexpr bool IsBlockAdapter = requires { Adapter::BLOCK; };
template <class Adapter>
static inline void apply(Adapter& adapter, const Message& message, u64 handle) {
  switch (message.type) {
    case ADD:
      adapter.add(message.book * kLevelsPerBook + message.price, message.qty, message.orderId);
      break;
    case CANCEL:
      adapter.cancel(handle);
      break;
    case AMEND:
      adapter.amend(handle, message.book * kLevelsPerBook + message.price, message.qty);
      break;
    default:
      adapter.match(message.book, message.qty);
  }
}
static double now_ns() {
  return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
// Estimate the TSC's nanoseconds per tick against the monotonic clock.
static double calibrate_ns_per_tick() {
  constexpr double kCalibrationNs = 2e8;
  const u64 start_tick = __rdtsc();
  const double start_ns = now_ns();
  while (now_ns() - start_ns < kCalibrationNs) {
  }
  return (now_ns() - start_ns) / (double)(__rdtsc() - start_tick);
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
static bool g_collectHistograms = false;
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
enum hist_slot { hist_all, hist_add, hist_cancel, hist_match, hist_amend, hist_count };
static constexpr const char* kHistTypeNames[hist_count] = {"all", "add", "cancel",
                                                   "match", "amend"};
struct RunHist {
  LatHist type[hist_count];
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

// On AMD Zen, RDTSC ticks in ~10 ns steps, so the means per message type
// have finer resolution than p50 and p99.
struct BinStat {
  u8 type, bin;
  u32 sampleCount;
  double mean, p50, p99;
};
struct OperationLatency {
  double p50[4] = {}, p99[4] = {}, meanByType[4] = {}, mean = 0;
  std::vector<BinStat> bins;
  RunHist hist;  // filled only under hist=1
};
// Load-test mode (load=): mean/p50/p90/p99/p99.9/p99.99/max in ns, computed by
// repeated nth_element (each call is a correct order statistic over the whole
// range regardless of prior partitioning).
struct PctFull {
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, max = 0;
};
static PctFull pct_full(std::vector<u64>& samples, double nsPerTick) {
  PctFull percentiles;
  if (samples.empty()) return percentiles;
  double sum = 0;
  for (u64 ticks : samples) sum += (double)ticks;
  size_t sampleCount = samples.size();
  percentiles.mean = sum / (double)sampleCount * nsPerTick;
  auto nth = [&](double fraction) {
    size_t sampleIndex = (size_t)(fraction * (double)(sampleCount - 1));
    if (sampleIndex >= sampleCount) sampleIndex = sampleCount - 1;
    std::nth_element(samples.begin(), samples.begin() + sampleIndex, samples.end());
    return (double)samples[sampleIndex] * nsPerTick;
  };
  percentiles.p50 = nth(0.50);
  percentiles.p90 = nth(0.90);
  percentiles.p99 = nth(0.99);
  percentiles.p999 = nth(0.999);
  percentiles.p9999 = nth(0.9999);
  std::nth_element(samples.begin(), samples.end() - 1, samples.end());
  percentiles.max = (double)samples[sampleCount - 1] * nsPerTick;
  return percentiles;
}
// Overall and per-type (add/cancel/match/amend) percentiles for one (variant, rate,
// burst) load run, plus the fraction of messages that started late (arrived
// before being picked up -- see the load loop) and the largest backlog
// observed, in messages.
struct LoadStat {
  bool ok = false;
  size_t messageCount = 0;
  PctFull all;
  struct ByKind {
    double p50 = 0, p99 = 0, p999 = 0, max = 0;
  };
  ByKind add, cancel, match, amend;
  double lateFrac = 0;
  u64 maxBacklog = 0;
  RunHist hist;  // filled only under hist=1
};
struct Variant {
  const char* name;
  // handle for each message (generation << 32 | ticket)
  std::pmr::vector<u64> messageHandles{g_inputMemory};
  // book for each cancel/amend as a look-ahead hint
  std::pmr::vector<u32> messageBooks{g_inputMemory};
  u32 highWater = 0;
  bool ok = false;
  double megabytes = 0;
  // Reserved-pool huge pages taken by the last timed engine built, in kB.
  u64 engineHugetlbKb = 0;
  bool warnedSmallPages = false;  // the warnings below are printed once per variant
  // stats=1, rt16 variants only: the engine's counters and census at the end
  // of a pass over the whole workload on a fresh engine. rt16hdr: the
  // correctness pass, message by message. rt16blk: a second pass, warm-up
  // message by message and the timed part through process() (statsNote says
  // which).
  bool hasStats = false;
  const char* statsNote = "per-message pass";
  lob::rt_stats stats;
  lob::rt_census census;
  std::function<void(const Workload&)> record;
  std::function<double(const Workload&)> throughput;
  std::function<OperationLatency(const Workload&, double)> latency;
  std::function<LoadStat(const Workload&, double, double, u32)>
      load;  // nsPerTick, rate (msg/s), burst
};
template <class Adapter>
concept CountsStats = requires { requires Adapter::COUNTS_STATS; };
// Call after a timed loop, while its engine is alive: warns if the engine's
// tables, or an input array the loop read, are not on huge pages. `before` and
// `after` are the readings around the engine's construction.
template <class Adapter>
[[gnu::noinline]] static void warn_about_small_pages(Variant& variant, const Adapter& adapter,
                                                     const Workload& workload,
                                                     huge_page_reading before,
                                                     huge_page_reading after) {
  variant.engineHugetlbKb = after.reserved_kb - before.reserved_kb;
  if (variant.warnedSmallPages) return;
  const char* const name = Adapter::name();
  bool warned = false;
  if constexpr (requires { adapter.engine.table_bytes(); })
    warned |= warn_unless_on_huge_pages(name, before, after, adapter.engine.table_bytes());
  const auto check = [&](const char* array, const auto& input) {
    warned |= warn_unless_array_on_huge_pages(name, array, input.data(),
                                              input.size() * sizeof(input[0]));
  };
  check("messages", workload.messages);
  check("messageHandles", variant.messageHandles);
  if constexpr (requires { adapter.requests; }) check("requests", adapter.requests);
  variant.warnedSmallPages = warned;
}
template <class Adapter>
static void bind(Variant& variant) {
  variant.name = Adapter::name();
  variant.record = [&variant](const Workload& workload) {
    {
    Adapter adapter(workload.bookCount, recording_node_capacity(workload.liveTarget), false);
    std::vector<u64> orderHandles(workload.totalAdds);
    std::vector<u32> orderBooks(workload.totalAdds);  // each order's book, kept beside its handle
    variant.messageHandles.assign(workload.messages.size(), 0);
    variant.messageBooks.assign(workload.messages.size(), 0);
    for (size_t messageIndex = 0; messageIndex < workload.messages.size(); ++messageIndex) {
      const Message& message = workload.messages[messageIndex];
      const auto kind = kind_of(message);
      if (kind == ADD) {
        orderHandles[message.orderId] =
            adapter.add(level_index(message.book, message.price), message.qty, message.orderId);
        orderBooks[message.orderId] = message.book;
      } else if (kind == CANCEL) {
        variant.messageHandles[messageIndex] = orderHandles[message.orderId];
        variant.messageBooks[messageIndex] = orderBooks[message.orderId];
        adapter.cancel(variant.messageHandles[messageIndex]);
      } else if (kind == AMEND) {
        // A re-add may hand back a new handle.
        variant.messageHandles[messageIndex] = orderHandles[message.orderId];
        variant.messageBooks[messageIndex] = orderBooks[message.orderId];
        orderHandles[message.orderId] = adapter.amend(variant.messageHandles[messageIndex],
                                                      level_index(message.book, message.price),
                                                      message.qty);
      } else
        adapter.match(message.book, message.qty);
    }
    variant.highWater = adapter.high_water();
    variant.megabytes = adapter.megabytes();
    variant.ok = std::string(Adapter::name()).starts_with("noop") ||
           matches_reference(adapter, workload);
    if constexpr (CountsStats<Adapter> && !IsBlockAdapter<Adapter>) {
      variant.hasStats = true;
      variant.stats = adapter.engine.stats();
      variant.census = adapter.engine.census();
    }
    }  // the first engine is gone before the stats pass below makes another
    // A block variant's counters come from a second pass that drives the
    // timed part through process() in blocks, as the timed pass does, so the
    // block-size counters mean something. Warm-up goes message by message.
    if constexpr (CountsStats<Adapter> && IsBlockAdapter<Adapter>) {
      Adapter counted_book(workload.bookCount, variant.highWater + 1, true);
      const Message* messages = workload.messages.data();
      const u64* handles = variant.messageHandles.data();
      for (size_t index = 0; index < workload.timedFrom; ++index)
        apply(counted_book, messages[index], handles[index]);
      counted_book.prepare(workload, handles, variant.messageBooks.data());
      const size_t timed_count = workload.messages.size() - workload.timedFrom;
      for (size_t first = 0; first < timed_count;) {
        const size_t count = std::min<size_t>(g_maxBlockRequests, timed_count - first);
        counted_book.run(first, count, [](size_t, const auto&) {});
        first += count;
      }
      // The counters are only worth reading if this pass did what the
      // reference did: the same fills (checksum) and the same lots resting.
      if (!matches_reference(counted_book, workload)) {
        variant.ok = false;
        fprintf(stderr,
                "MISMATCH: %s stats pass through process() differs from the "
                "reference (cks %llu vs %llu, lots %llu vs %llu)\n",
                Adapter::name(), (unsigned long long)counted_book.checksum,
                (unsigned long long)workload.referenceChecksum,
                (unsigned long long)counted_book.lots(),
                (unsigned long long)workload.refLots);
      }
      variant.hasStats = true;
      variant.statsNote = "warm-up message by message, timed part through process()";
      variant.stats = counted_book.engine.stats();
      variant.census = counted_book.engine.census();
    }
  };
  variant.throughput = [&variant](const Workload& workload) {
    const huge_page_reading before = read_huge_pages();
    Adapter adapter(workload.bookCount, variant.highWater + 1, true);
    const huge_page_reading after = read_huge_pages();
    const Message* messages = workload.messages.data();
    const u64* handles = variant.messageHandles.data();
    size_t messageCount = workload.messages.size();
    for (size_t messageIndex = 0; messageIndex < workload.timedFrom; ++messageIndex)
      apply(adapter, messages[messageIndex], handles[messageIndex]);
    double startNs, endNs;
    if constexpr (IsBlockAdapter<Adapter>) {
      adapter.prepare(workload, handles, variant.messageBooks.data());
      const size_t timedCount = messageCount - workload.timedFrom;
      startNs = now_ns();
      for (size_t first = 0; first < timedCount;) {
        const size_t blockCount = std::min<size_t>(g_maxBlockRequests, timedCount - first);
        adapter.run(first, blockCount, [](size_t, const auto&) {});
        first += blockCount;
      }
      endNs = now_ns();
    } else {
      startNs = now_ns();
      for (size_t messageIndex = workload.timedFrom; messageIndex < messageCount; ++messageIndex)
        apply(adapter, messages[messageIndex], handles[messageIndex]);
      endNs = now_ns();
    }
    keep(adapter.checksum);
    warn_about_small_pages(variant, adapter, workload, before, after);
    return (endNs - startNs) / (double)(messageCount - workload.timedFrom);
  };
  variant.latency = [&variant](const Workload& workload, double nsPerTick) {
    const huge_page_reading before = read_huge_pages();
    Adapter adapter(workload.bookCount, variant.highWater + 1, true);
    const huge_page_reading after = read_huge_pages();
    const Message* messages = workload.messages.data();
    const u64* handles = variant.messageHandles.data();
    size_t messageCount = workload.messages.size();
    for (size_t messageIndex = 0; messageIndex < workload.timedFrom; ++messageIndex)
      apply(adapter, messages[messageIndex], handles[messageIndex]);
    // One per message type, on huge pages. Sized, and so touched, before the
    // timed loop, which only stores into them.
    size_t countByType[4] = {0, 0, 0, 0};
    for (size_t messageIndex = workload.timedFrom; messageIndex < messageCount; ++messageIndex)
      ++countByType[messages[messageIndex].type];
    std::pmr::memory_resource* const huge = &lob::huge_page_resource();
    std::pmr::vector<u32> latencySamples[4] = {
        std::pmr::vector<u32>(countByType[0], huge), std::pmr::vector<u32>(countByType[1], huge),
        std::pmr::vector<u32>(countByType[2], huge), std::pmr::vector<u32>(countByType[3], huge)};
    size_t storedByType[4] = {0, 0, 0, 0};
    for (size_t messageIndex = workload.timedFrom; messageIndex < messageCount; ++messageIndex) {
      _mm_lfence();
      u64 startTick = __rdtsc();
      _mm_lfence();
      apply(adapter, messages[messageIndex], handles[messageIndex]);
      _mm_lfence();
      u64 endTick = __rdtsc();
      _mm_lfence();
      const u32 type = messages[messageIndex].type;
      latencySamples[type][storedByType[type]++] = (u32)(endTick - startTick);
    }
    warn_about_small_pages(variant, adapter, workload, before, after);
    // The totals and bins come from the stored samples afterwards, so that no
    // bin grows between two timed reads.
    double sum = 0, totalTicksByType[4] = {0, 0, 0, 0};
    std::vector<std::vector<u32>> binned[4];
    for (auto& samples : binned) samples.resize(kBinLabels);
    size_t binnedByType[4] = {0, 0, 0, 0};
    for (size_t messageIndex = workload.timedFrom; messageIndex < messageCount; ++messageIndex) {
      const u32 type = messages[messageIndex].type;
      const u32 ticks = latencySamples[type][binnedByType[type]++];
      sum += (double)ticks;
      totalTicksByType[type] += (double)ticks;
      binned[type][workload.bin[messageIndex] & 127].push_back(ticks);
    }
    OperationLatency result;
    if (g_collectHistograms) {  // before the percentiles below reorder the samples
      for (int type = 0; type < 4; ++type) {
        result.hist.type[1 + type].add_ticks(latencySamples[type], nsPerTick);
        result.hist.type[0].add_ticks(latencySamples[type], nsPerTick);
      }
    }
    result.mean = sum / (double)(messageCount - workload.timedFrom) * nsPerTick;
    for (int type = 0; type < 4; ++type) {
      auto& samples = latencySamples[type];
      if (samples.empty()) continue;
      result.meanByType[type] = totalTicksByType[type] / (double)samples.size() * nsPerTick;
      size_t medianIndex = samples.size() / 2, p99Index = (size_t)(samples.size() * 0.99);
      std::nth_element(samples.begin(), samples.begin() + medianIndex, samples.end());
      result.p50[type] = samples[medianIndex] * nsPerTick;
      std::nth_element(samples.begin(), samples.begin() + p99Index, samples.end());
      result.p99[type] = samples[p99Index] * nsPerTick;
    }
    for (int type = 0; type < 4; ++type)
      for (int binIndex = 0; binIndex < kBinLabels; ++binIndex) {
        auto& samples = binned[type][binIndex];
        if (samples.size() < kMinBinSamples) continue;  // too few to mean anything
        double binTotalTicks = 0;
        for (u32 ticks : samples) binTotalTicks += ticks;
        size_t medianIndex = samples.size() / 2, p99Index = (size_t)(samples.size() * 0.99);
        std::nth_element(samples.begin(), samples.begin() + medianIndex, samples.end());
        double p50 = samples[medianIndex] * nsPerTick;
        std::nth_element(samples.begin(), samples.begin() + p99Index, samples.end());
        result.bins.push_back({(u8)type, (u8)binIndex, (u32)samples.size(),
                               binTotalTicks / (double)samples.size() * nsPerTick, p50,
                               samples[p99Index] * nsPerTick});
      }
    return result;
  };
  variant.load = [&variant](const Workload& workload, double nsPerTick, double rateHz,
                            u32 burstSize) {
    const huge_page_reading before = read_huge_pages();
    Adapter adapter(workload.bookCount, variant.highWater + 1, true);
    const huge_page_reading after = read_huge_pages();
    const Message* messages = workload.messages.data();
    const u64* handles = variant.messageHandles.data();
    size_t messageCount = workload.messages.size();
    for (size_t messageIndex = 0; messageIndex < workload.timedFrom; ++messageIndex)
      apply(adapter, messages[messageIndex], handles[messageIndex]);
    size_t timedCount = messageCount - workload.timedFrom;
    LoadStat summary;
    if (timedCount == 0) {
      variant.engineHugetlbKb = after.reserved_kb - before.reserved_kb;
      summary.ok = std::string(Adapter::name()).starts_with("noop") ||
              (adapter.checksum == workload.referenceChecksum && adapter.lots() == workload.refLots);
      return summary;
    }
    u32 messagesPerBurst = burstSize < 1 ? 1 : burstSize;
    // Round to ticks and keep a one-tick minimum.
    u64 period = (u64)(1e9 / (nsPerTick * rateHz) + 0.5);
    if (period < 1) period = 1;
    struct LatencySample {
      u64 ticks;
      u8 type;
    };
    // Value-initialised so the memory is touched before the timed loop.
    std::pmr::vector<LatencySample> samples(timedCount, &lob::huge_page_resource());
    u64 maxBacklog = 0, previousArrival = 0;
    size_t lateCount = 0;
    if constexpr (IsBlockAdapter<Adapter>)
      adapter.prepare(workload, handles, variant.messageBooks.data());  // before the clock starts
    _mm_lfence();
    u64 startTick = __rdtsc();
    _mm_lfence();
    if constexpr (IsBlockAdapter<Adapter>) {
      // Block mode: each step takes every message that has arrived and is not
      // yet applied (at least the one it waited for), up to the block limit, and gives
      // each its own plain rdtsc as it completes.
      for (size_t timedIndex = 0; timedIndex < timedCount;) {
        u64 arrival = startTick + (timedIndex / messagesPerBurst) * (u64)messagesPerBurst * period;
        u64 now = __rdtsc();
        bool late = now >= arrival;
        if (!late) {
          do {
            now = __rdtsc();
          } while (now < arrival);
        }
        u64 lastBurst = (now - startTick) / ((u64)messagesPerBurst * period);
        size_t lastArrived =
            (size_t)std::min<u64>((u64)timedCount - 1, (lastBurst + 1) * (u64)messagesPerBurst - 1);
        u64 backlog = (u64)(lastArrived - timedIndex + 1);
        if (backlog > maxBacklog) maxBacklog = backlog;
        size_t blockCount = (size_t)std::min<u64>(backlog, g_maxBlockRequests);
        lateCount += late ? blockCount : blockCount - 1;
        adapter.run(timedIndex, blockCount, [&](size_t blockOffset, const auto&) {
          size_t sampleIndex = timedIndex + blockOffset;
          samples[sampleIndex].ticks =
              __rdtsc() - (startTick + (sampleIndex / messagesPerBurst) * (u64)messagesPerBurst * period);
          samples[sampleIndex].type = (u8)messages[workload.timedFrom + sampleIndex].type;
        });
        timedIndex += blockCount;
      }
    } else
    for (size_t timedIndex = 0; timedIndex < timedCount; ++timedIndex) {
      size_t messageIndex = workload.timedFrom + timedIndex;
      u64 arrival = startTick + (timedIndex / messagesPerBurst) * (u64)messagesPerBurst * period;
      // One plain rdtsc per message: this read is also the previous message's
      // completion time. A serialised read after every message (lfence) cost
      // about 30 ns and stopped work on one message overlapping the next, which
      // swamped the 10 to 20 ns being measured (run 13, first try).
      u64 now = __rdtsc();
      if (timedIndex) samples[timedIndex - 1].ticks = now - previousArrival;
      previousArrival = arrival;
      bool late = now >= arrival;
      if (!late) {
        do {
          now = __rdtsc();
        } while (now < arrival);
      } else
        ++lateCount;  // no pause: it would overshoot the arrival by tens of ns
      // Backlog: every timed message (this one included) whose arrival tick is
      // <= now and that has not been applied yet. Arrival only ever increases
      // with the timed index, so that is a contiguous run ending at the last message whose
      // group has fully arrived by now.
      u64 lastBurst = (now - startTick) / ((u64)messagesPerBurst * period);
      size_t lastArrived =
          (size_t)std::min<u64>((u64)timedCount - 1, (lastBurst + 1) * (u64)messagesPerBurst - 1);
      u64 backlog = (u64)(lastArrived - timedIndex + 1);
      if (backlog > maxBacklog) maxBacklog = backlog;
      apply(adapter, messages[messageIndex], handles[messageIndex]);
      samples[timedIndex].type = (u8)messages[messageIndex].type;
    }
    if constexpr (!IsBlockAdapter<Adapter>) samples[timedCount - 1].ticks = __rdtsc() - previousArrival;
    keep(adapter.checksum);
    warn_about_small_pages(variant, adapter, workload, before, after);
    summary.ok = std::string(Adapter::name()).starts_with("noop") ||
            (adapter.checksum == workload.referenceChecksum && adapter.lots() == workload.refLots);
    summary.messageCount = timedCount;
    summary.lateFrac = (double)lateCount / (double)timedCount;
    summary.maxBacklog = maxBacklog;
    std::vector<u64> all, addTicks, cancelTicks, matchTicks, amendTicks;
    all.reserve(timedCount);
    for (const LatencySample& sample : samples) {
      all.push_back(sample.ticks);
      if (sample.type == ADD)
        addTicks.push_back(sample.ticks);
      else if (sample.type == CANCEL)
        cancelTicks.push_back(sample.ticks);
      else if (sample.type == AMEND)
        amendTicks.push_back(sample.ticks);
      else
        matchTicks.push_back(sample.ticks);
    }
    if (g_collectHistograms) {
      summary.hist.type[hist_all].add_ticks(all, nsPerTick);
      summary.hist.type[hist_add].add_ticks(addTicks, nsPerTick);
      summary.hist.type[hist_cancel].add_ticks(cancelTicks, nsPerTick);
      summary.hist.type[hist_match].add_ticks(matchTicks, nsPerTick);
      summary.hist.type[hist_amend].add_ticks(amendTicks, nsPerTick);
    }
    // Scalar assignments preserve the measured loop's register allocation.
    const PctFull overall = pct_full(all, nsPerTick);
    summary.all.mean = overall.mean;
    summary.all.p50 = overall.p50;
    summary.all.p90 = overall.p90;
    summary.all.p99 = overall.p99;
    summary.all.p999 = overall.p999;
    summary.all.p9999 = overall.p9999;
    summary.all.max = overall.max;
    const PctFull addPercentiles = pct_full(addTicks, nsPerTick);
    summary.add.p50 = addPercentiles.p50;
    summary.add.p99 = addPercentiles.p99;
    summary.add.p999 = addPercentiles.p999;
    summary.add.max = addPercentiles.max;
    const PctFull cancelPercentiles = pct_full(cancelTicks, nsPerTick);
    summary.cancel.p50 = cancelPercentiles.p50;
    summary.cancel.p99 = cancelPercentiles.p99;
    summary.cancel.p999 = cancelPercentiles.p999;
    summary.cancel.max = cancelPercentiles.max;
    const PctFull matchPercentiles = pct_full(matchTicks, nsPerTick);
    summary.match.p50 = matchPercentiles.p50;
    summary.match.p99 = matchPercentiles.p99;
    summary.match.p999 = matchPercentiles.p999;
    summary.match.max = matchPercentiles.max;
    const PctFull amendPercentiles = pct_full(amendTicks, nsPerTick);
    summary.amend.p50 = amendPercentiles.p50;
    summary.amend.p99 = amendPercentiles.p99;
    summary.amend.p999 = amendPercentiles.p999;
    summary.amend.max = amendPercentiles.max;
    return summary;
  };
}

// ------------------------------------------------- VM noise calibration
[[maybe_unused]] static double cal_cpu() {
  u64 state = 88172645463325252ULL;
  double startNs = now_ns();
  for (int iteration = 0; iteration < 40000000; ++iteration) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
  }
  double endNs = now_ns();
  keep(state);
  return (endNs - startNs) / 40e6;
}
static Arena g_chaseArena;
static u32* g_chase = nullptr;
static const u32 kChaseEntries = 1u << 23;
[[maybe_unused]] static double cal_mem() {
  if (!g_chase) {
    g_chaseArena.init((size_t)kChaseEntries * 4, true);
    g_chase = (u32*)g_chaseArena.base;
    std::vector<u32> permutation(kChaseEntries);
    for (u32 index = 0; index < kChaseEntries; ++index) permutation[index] = index;
    WorkloadRng rng(7);
    for (u32 index = kChaseEntries - 1; index > 0; --index)
      std::swap(permutation[index], permutation[rng.below(index + 1)]);
    for (u32 index = 0; index < kChaseEntries; ++index)
      g_chase[permutation[index]] = permutation[(index + 1) % kChaseEntries];
  }
  u32 position = 0;
  double startNs = now_ns();
  for (int index = 0; index < 3000000; ++index) position = g_chase[position];
  double endNs = now_ns();
  keep(position);
  return (endNs - startNs) / 3e6;
}
[[maybe_unused]] static u64 steal_ticks() {
  std::ifstream statFile("/proc/stat");
  std::string cpu;
  u64 cpuTicks[8] = {0};
  statFile >> cpu;
  for (int fieldIndex = 0; fieldIndex < 8; ++fieldIndex) statFile >> cpuTicks[fieldIndex];
  return cpuTicks[7];
}

// ------------------------------------------------- header engine adapters
// Each benchmark book has the same index as its instrument. An ADD rests on the SELL side at the given
// price; a MATCH is an immediate_or_cancel BUY at the most aggressive price,
// which can only trade against those resting sells. The u64 these variants
// pass around is the engine's handle (generation << 32 | ticket) whole; a
// cancel or amend needs no instrument, and the book travels in a parallel array
// (Variant::messageBooks) only as process()'s look-ahead hint. The owner of each add is
// the workload's per-order id (Message::orderId), which fills report and the checksum
// mixes, as before tickets carried a separate owner.
// Sized for the documented maximum run (up to 500 books, 10,000 resting orders
// per book -- liveTarget 5,000,000), with the same 2x + slack margin the
// harness's node-capacity hint uses. The constructors check the node pool and
// exit loudly rather than run out silently; raise the constants if a run ever
// needs more.
struct RT16HdrPolicy : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = kEngineLevels;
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
  static constexpr std::uint32_t levels_per_book = kEngineLevels;
  static constexpr std::size_t node_capacity = RT16HdrPolicy::node_capacity;
  static constexpr std::size_t max_live_orders = RT16HdrPolicy::max_live_orders;
};
struct RT32HdrStatsPolicy : RT32HdrPolicy {
  static constexpr bool collect_stats = true;
};
// classic_engine's node_capacity counts 32-byte orders.
struct ClassicHdrPolicy : lob::classic_default_policy {
  static constexpr std::uint32_t levels_per_book = kEngineLevels;
  static constexpr std::size_t node_capacity = 5'100'000;
  static constexpr std::size_t max_live_orders = 5'100'000;
};

// The request the block variants feed to process() for a timed message.
// The handle is recorded for that message (generation << 32 | ticket). The book is the
// order's book, which cancel and amend carry as a look-ahead hint only.
template <class Book>
static lob::request to_request(const Message& message, u64 handle, u32 book) {
  static_assert(Book::levels_per_book >= kLevelsPerBook);
  lob::request request{};
  if (message.type == ADD) {
    request.type = (u8)lob::request_type::add;
    request.instrument = message.book;
    request.price = message.price;
    request.qty = message.qty;
    request.owner = message.orderId;
    request.side = (u8)Book::side::sell;
  } else if (message.type == CANCEL) {
    request.type = (u8)lob::request_type::cancel;
    request.instrument = book;
    request.handle = handle;
  } else if (message.type == AMEND) {
    request.type = (u8)lob::request_type::amend;
    request.side = (u8)Book::side::sell;  // every resting order in the workload
    request.instrument = book;
    request.handle = handle;
    request.price = message.price;
    request.qty = message.qty;
  } else {
    request.type = (u8)lob::request_type::add;
    request.instrument = message.book;
    request.price = Book::levels_per_book - 1;
    request.qty = message.qty;
    request.side = (u8)Book::side::buy;
    request.tif = (u8)Book::time_in_force::immediate_or_cancel;
  }
  return request;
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
  Book engine;
  u64 checksum = 0;
  // capacity is the harness's generic per-phase sizing hint (2 * liveTarget
  // + 65536 while recording, node_high_water() + 1 while timing). The pools
  // are fixed on RT16HdrPolicy, so it only feeds the check below.
  RT16HdrBase(u32 bookCount, u32 capacity, bool) : engine(bookCount) {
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
  static Handle unpack(u64 handle) { return Handle(handle); }
  u64 add(u32 level, u32 qty, u32 orderId) {
    u32 book = book_of(level), price = price_of(level);
    auto result = engine.add(book, Book::side::sell, price, qty, orderId,
                     [](u32, u32, u32, u32, u32) {});
    return result.resting.value();
  }
  void cancel(u64 handle) { engine.cancel(unpack(handle)); }
  u64 amend(u64 handle, u32 level, u32 qty) {
    auto result = engine.amend(unpack(handle), price_of(level), qty,
                       [&](u32, u32 owner, u32 filledQty, u32, u32) {
                         checksum += mix(owner) * (u64)filledQty;
                       });
    return result.resting.value();
  }
  void match(u32 book, u32 matchQty) {
    engine.add(
        book, Book::side::buy, Book::levels_per_book - 1, matchQty, 0,
        [&](u32, u32 owner, u32 qty, u32, u32) {
          checksum += mix(owner) * (u64)qty;
        },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return engine.resting_lots(); }
  u32 high_water() const { return (u32)engine.node_high_water(); }
  // high_water_bytes() counts the whole ID table (sized to max_live_orders, not to
  // this run), so subtract that fixed size to keep the column comparable.
  double megabytes() const {
    return (double)(engine.high_water_bytes() - Book::max_live_orders * 8) / 1e6;
  }
};

// rt16blk: the same engine and policy, driven through process(). The harness
// builds the request array for the timed messages before the clock starts
// (that is the input side's work, not the matcher's) and hands process()
// blocks capped at the configured request limit. Warm-up still goes through add/cancel.
template <class Policy>
struct RT16BlkBase : RT16HdrBase<Policy> {
  using Base = RT16HdrBase<Policy>;
  using Base::Base;
  using Book = typename Base::Book;
  using Base::engine;
  using Base::checksum;
  static const char* name() {
    return Policy::total_bits == 32 ? "rt32blk" : "rt16blk";
  }
  static constexpr bool BLOCK = true;
  // indexed from workload.timedFrom; on huge pages, as the timed loop reads it
  std::pmr::vector<lob::request> requests{&lob::huge_page_resource()};
  // Handles and books are parallel to workload.messages.
  void prepare(const Workload& workload, const u64* handles, const u32* books) {
    requests.resize(workload.messages.size() - workload.timedFrom);
    for (size_t timedIndex = 0; timedIndex < requests.size(); ++timedIndex)
      requests[timedIndex] = to_request<Book>(workload.messages[workload.timedFrom + timedIndex],
                                             handles[workload.timedFrom + timedIndex],
                                             books[workload.timedFrom + timedIndex]);
  }
  // Applies count timed messages from first. The callback gets an offset from first.
  template <class Done>
  void run(size_t first, size_t count, Done&& done) {
    engine.process(
        std::span<const lob::request>(requests.data() + first, count),
        [&](u32, u32 owner, u32 qty, u32, u32) {
          checksum += mix(owner) * (u64)qty;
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
  // requests[index] is timed message timedFrom + index
  std::pmr::vector<lob::request> requests{&lob::huge_page_resource()};
  void prepare(const Workload& workload, const u64* handles, const u32* books) {
    requests.resize(workload.messages.size() - workload.timedFrom);
    for (size_t index = 0; index < requests.size(); ++index)
      requests[index] = to_request<RT16BlkT::Book>(
          workload.messages[workload.timedFrom + index], handles[workload.timedFrom + index],
          books[workload.timedFrom + index]);
  }
  // Applies timed messages first .. first+count-1; done(offset, result) gets the
  // offset from first, as the engines' process() callback does.
  template <class Done>
  void run(size_t first, size_t count, Done&& done) {
    for (size_t offset = 0; offset < count; ++offset) {
      const lob::request& request = requests[first + offset];
      checksum += (u64)request.qty + request.price + request.type + request.side;
      done(offset, 0);
    }
  }
};

// classicblk: lob::classic_engine<> (include/lob/classic/engine.hpp), the
// baseline with rt_engine's full contract (tickets, crossing check, results,
// leaves, rejects), driven exactly as rt16blk is: capped process() blocks of
// requests built before the clock starts, warm-up through add/cancel.
struct ClassicBlkT {
  using Book = lob::classic_engine<ClassicHdrPolicy>;
  using Handle = Book::handle;
  static const char* name() { return "classicblk"; }
  static constexpr bool BLOCK = true;
  Book engine;
  u64 checksum = 0;
  // The pool holds live orders; the harness's capacity hint is 2 * liveTarget
  // + 65536 (nodes, with slack), so only the ticket table bounds this run.
  ClassicBlkT(u32 bookCount, u32, bool) : engine(bookCount) {}
  static Handle unpack(u64 handle) { return Handle(handle); }
  u64 add(u32 level, u32 qty, u32 orderId) {
    u32 book = book_of(level), price = price_of(level);
    auto result = engine.add(book, Book::side::sell, price, qty, orderId,
                     [](u32, u32, u32, u32, u32) {});
    return result.resting.value();
  }
  void cancel(u64 handle) { engine.cancel(unpack(handle)); }
  u64 amend(u64 handle, u32 level, u32 qty) {
    auto result = engine.amend(unpack(handle), price_of(level), qty,
                       [&](u32, u32 owner, u32 filledQty, u32, u32) {
                         checksum += mix(owner) * (u64)filledQty;
                       });
    return result.resting.value();
  }
  void match(u32 book, u32 matchQty) {
    engine.add(
        book, Book::side::buy, Book::levels_per_book - 1, matchQty, 0,
        [&](u32, u32 owner, u32 qty, u32, u32) {
          checksum += mix(owner) * (u64)qty;
        },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return engine.resting_lots(); }
  u32 high_water() const { return (u32)engine.node_high_water(); }
  // high_water_bytes() counts the whole ticket table; subtract it as rt16hdr does.
  double megabytes() const {
    return (double)(engine.high_water_bytes() - Book::max_live_orders * 8) / 1e6;
  }
  // indexed from workload.timedFrom; on huge pages, as the timed loop reads it
  std::pmr::vector<lob::request> requests{&lob::huge_page_resource()};
  void prepare(const Workload& workload, const u64* handles, const u32* books) {
    requests.resize(workload.messages.size() - workload.timedFrom);
    for (size_t timedIndex = 0; timedIndex < requests.size(); ++timedIndex)
      requests[timedIndex] = to_request<Book>(workload.messages[workload.timedFrom + timedIndex],
                                             handles[workload.timedFrom + timedIndex],
                                             books[workload.timedFrom + timedIndex]);
  }
  template <class Done>
  void run(size_t first, size_t count, Done&& done) {
    engine.process(
        std::span<const lob::request>(requests.data() + first, count),
        [&](u32, u32 owner, u32 qty, u32, u32) {
          checksum += mix(owner) * (u64)qty;
        },
        done);
  }
};
// The per-workload header line. Unchanged at amend=0 (scripts parse it).
[[maybe_unused]] static void print_workload(u32 bookCount, const Workload& workload, const char* mix) {
  printf("\nbooks=%u live=%u mix=%s  (timed adds %zu, cancels %zu, matches %zu",
         bookCount, workload.liveTarget, mix, workload.nAdd, workload.nCancel, workload.nMatch);
  if (workload.nAmendAll) printf(", amends %zu", workload.nAmend);
  printf("; %zu warm-up msgs)\n", workload.timedFrom);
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

// Return the value after an option prefix, backed by argv.
static const char* option_value(const char* argument, std::string_view prefix) {
  return std::string_view(argument).starts_with(prefix) ? argument + prefix.size() : nullptr;
}

// Parse comma-separated option values, including empty tokens.
static auto parse_list(const std::string& list, auto parseOne) {
  using ParsedValue = decltype(parseOne(std::string()));
  std::vector<ParsedValue> out;
  size_t tokenStart = 0;
  while (tokenStart <= list.size()) {
    size_t comma = list.find(',', tokenStart);
    out.push_back(parseOne(
        list.substr(tokenStart, comma == std::string::npos ? std::string::npos : comma - tokenStart)));
    if (comma == std::string::npos) break;
    tokenStart = comma + 1;
  }
  return out;
}

// An argument that is no known option is a book count: a whole number above 0
// and nothing else. Anything else is printed and ends the program, before it can
// be read as 0 books.
[[maybe_unused]] static u32 book_count_or_exit(const char* argument) {
  const char* const end = argument + strlen(argument);
  u32 count = 0;
  const auto [stopped_at, error] = std::from_chars(argument, end, count);
  if (error != std::errc{} || stopped_at != end || count == 0) {
    fprintf(stderr, "unknown argument '%s' (not a known option, and not a number of books above 0)\n",
            argument);
    exit(2);
  }
  return count;
}

// Accept rates in messages per second, with optional K or M suffixes.
static double parse_rate(const std::string& token) {
  double multiplier = 1;
  std::string rateText = token;
  if (!rateText.empty() && (rateText.back() == 'K' || rateText.back() == 'k')) {
    multiplier = 1e3;
    rateText.pop_back();
  } else if (!rateText.empty() && (rateText.back() == 'M' || rateText.back() == 'm')) {
    multiplier = 1e6;
    rateText.pop_back();
  }
  return atof(rateText.c_str()) * multiplier;
}

#ifndef LOB_NO_MAIN  // the check programs and aeron_e2e include this file for
                     // the workload and the variants
int main(int argc, char** argv) {
  std::vector<u32> books;
  u32 perBook = 10000;
  size_t timed = 2000000;
  std::string csvName = "results.csv";
  std::string only;
  double churn = 2.0, amendFrac = 0, wideFrac = 0;
  WorkloadConfig defaults{};
  bool wideRest = defaults.wideRest;
  u64 seedOffset = 0;  // seed=N: a different workload draw; 0 = the historical one
  std::vector<double> loadRates;
  std::vector<u32> burstSizes{1};
  bool loadMode = false;
  for (int argumentIndex = 1; argumentIndex < argc; ++argumentIndex) {
    const char* argument = argv[argumentIndex];
    if (auto value = option_value(argument, "per="))
      perBook = (u32)atoi(value);
    else if (auto value = option_value(argument, "timed="))
      timed = (size_t)atol(value);
    else if (auto value = option_value(argument, "csv="))
      csvName = value;
    else if (auto value = option_value(argument, "churn="))
      churn = atof(value);
    else if (auto value = option_value(argument, "amend="))
      amendFrac = atof(value);
    else if (auto value = option_value(argument, "wide="))
      wideFrac = atof(value);
    else if (auto value = option_value(argument, "widerest="))
      wideRest = atoi(value) != 0;
    else if (auto value = option_value(argument, "seed="))
      seedOffset = strtoull(value, nullptr, 10);
    else if (auto value = option_value(argument, "stats="))
      g_collectStats = atoi(value) != 0;
    else if (auto value = option_value(argument, "hist="))
      g_collectHistograms = atoi(value) != 0;
    else if (auto value = option_value(argument, "blk="))
      g_maxBlockRequests = (u32)std::max(1, atoi(value));
    else if (auto value = option_value(argument, "only="))
      only = value;
    else if (auto value = option_value(argument, "load=")) {
      loadMode = true;
      loadRates = parse_list(value, parse_rate);
    } else if (auto value = option_value(argument, "burst="))
      burstSizes = parse_list(value, [](const std::string& token) {
        return (u32)atoi(token.c_str());
      });
    else
      books.push_back(book_count_or_exit(argument));
  }
  if (books.empty()) books = {1, 10};
  double nsPerTick = calibrate_ns_per_tick();
  if (kEngineLevels != kLevelsPerBook)
    printf("engine books of %u levels (LOB_BENCH_LEVELS); the workload uses %u\n", kEngineLevels,
           kLevelsPerBook);
  printf("tsc %.3f GHz, %u orders per book, %zu timed messages",
         1.0 / nsPerTick, perBook, timed);
  if (amendFrac > 0) printf(", amend=%g", amendFrac);
  if (wideFrac > 0) printf(", wide=%g", wideFrac);
  printf("\n");

  std::vector<double> cpuSamples, memorySamples;
  u64 startStealTicks = steal_ticks();
  auto calibrate = [&]() {
    cpuSamples.push_back(cal_cpu());
    memorySamples.push_back(cal_mem());
  };
  for (int pass = 0; pass < 5; ++pass) calibrate();

  const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  const int throughputPasses = 5, maxVariants = 6;
  FILE* csv = fopen(csvName.c_str(), "w");
  FILE* binsCsv = fopen((std::string(csvName) + ".bins.csv").c_str(), "w");
  fprintf(binsCsv, "books,mix,variant,type,size,depth,queue,count,mean,p50,p99\n");
  fprintf(csv,
          "books,live,mix,variant,thr_min,thr_med,thr_max,lat_mean,add_p50,"
          "cancel_p50,match_p50,add_p99,cancel_p99,match_p99,slots,mb,ok,add_"
          "mean,cancel_mean,match_mean,amend_p50,amend_p99,amend_mean,stats\n");
  FILE* statsCsv = nullptr;
  if (g_collectStats) {
    statsCsv = fopen((std::string(csvName) + ".stats.csv").c_str(), "w");
    if (!statsCsv) {
      perror("stats csv");
      return 1;
    }
    fprintf(statsCsv, "books,mix,variant,key,value\n");
  }
  FILE* histCsv = nullptr;
  if (g_collectHistograms) {
    histCsv = fopen((std::string(csvName) + ".hist.csv").c_str(), "w");
    if (!histCsv) {
      perror("hist csv");
      return 1;
    }
    fputs(kHistHeader, histCsv);
  }
  FILE* loadCsv = nullptr;
  if (loadMode) {
    loadCsv = fopen((std::string(csvName) + ".load.csv").c_str(), "w");
    fprintf(
        loadCsv,
        "books,mix,variant,rate,burst,ok,n,mean,p50,p90,p99,p999,p9999,max,add_"
        "p50,add_p99,add_p999,add_max,cancel_p50,cancel_p99,cancel_p999,cancel_"
        "max,match_p50,match_p99,match_p999,match_max,late_frac,max_backlog,"
        "amend_p50,amend_p99,amend_p999,amend_max,stats\n");
  }
  for (u32 bookCount : books)
    // retired: the 1-lots and small mixes (settled). To bring them back, start
    // mixIndex at 0.
    for (int mixIndex = 2; mixIndex < 4; ++mixIndex) {
      WorkloadConfig config{bookCount, perBook, static_cast<size_mix>(mixIndex), 0.5, timed,
                            churn, 99 + bookCount * 7 + mixIndex + seedOffset * 1000,
                            amendFrac, wideFrac, wideRest};
      Workload workload = generate(config);
      std::array<Variant, maxVariants> variants;
      int variantCount = 0;
      auto want = [&](const char* name, bool enabledByDefault) {
        if (only.empty()) return enabledByDefault;
        if (only == "all") return true;
        return ("," + only + ",").find("," + std::string(name) + ",") !=
               std::string::npos;
      };
      if (want("noop", loadMode)) bind<NoopBook>(variants.at(variantCount++));
      if (want("noopblk", false)) bind<NoopBlkBook>(variants.at(variantCount++));
      if (want("rt16hdr", false)) {
        if (g_collectStats) bind<RT16HdrStatsT>(variants.at(variantCount++));
        else bind<RT16HdrT>(variants.at(variantCount++));
      }
      if (want("rt16blk", true)) {
        if (g_collectStats) bind<RT16BlkStatsT>(variants.at(variantCount++));
        else bind<RT16BlkT>(variants.at(variantCount++));
      }
      if (want("rt32blk", false)) {
        if (g_collectStats) bind<RT32BlkStatsT>(variants.at(variantCount++));
        else bind<RT32BlkT>(variants.at(variantCount++));
      }
      if (want("classicblk", true)) bind<ClassicBlkT>(variants.at(variantCount++));
      if (variantCount == 0) {
        fprintf(stderr, "no variant matches only=%s\n", only.c_str());
        return 1;
      }
      for (int variantIndex = 0; variantIndex < variantCount; ++variantIndex)
        variants[variantIndex].record(workload);  // correctness check: runs in every mode
      const bool hasAmends = workload.nAmend > 0;
      // stats=1: the counters of each rt16 variant, once the header line is out.
      auto report_stats = [&]() {
        if (!g_collectStats) return;
        for (int index = 0; index < variantCount; ++index) {
          if (variants[index].hasStats) {
            print_stats(variants[index], bookCount, mixName[mixIndex]);
            write_stats_csv(statsCsv, variants[index], bookCount, mixName[mixIndex]);
          } else {
            printf("  stats: not supported for %s\n", variants[index].name);
          }
        }
      };
      if (loadMode) {
        print_workload(bookCount, workload, mixName[mixIndex]);
        report_stats();
        for (int variantIndex = 0; variantIndex < variantCount; ++variantIndex) {
          for (double rate : loadRates) {
            for (u32 burst : burstSizes) {
              LoadStat summary = variants[variantIndex].load(workload, nsPerTick, rate, burst);
              printf(
                  "  %-13s rate %10.0f burst %5u n %8zu %s | mean %6.1f p50 "
                  "%6.1f p90 %7.1f p99 %8.1f p999 %9.1f p9999 %10.1f max "
                  "%10.1f | add p50 %6.1f p99 %8.1f | cxl p50 %6.1f p99 %8.1f "
                  "| match p50 %6.1f p99 %8.1f | late %5.2f%% backlog %llu%s | engine HugetlbPages %llu kB\n",
                  variants[variantIndex].name, rate, burst, summary.messageCount, summary.ok ? "OK" : "MISMATCH",
                  summary.all.mean, summary.all.p50, summary.all.p90, summary.all.p99,
                  summary.all.p999, summary.all.p9999, summary.all.max,
                  summary.add.p50, summary.add.p99, summary.cancel.p50, summary.cancel.p99,
                  summary.match.p50, summary.match.p99, summary.lateFrac * 100.0,
                  (unsigned long long)summary.maxBacklog,
                  variants[variantIndex].hasStats ? "  [stats on: not a clean timing]" : "",
                  (unsigned long long)variants[variantIndex].engineHugetlbKb);
              if (hasAmends)
                printf("  %-13s   amend p50 %6.1f p99 %8.1f p999 %9.1f max %10.1f\n",
                       "", summary.amend.p50, summary.amend.p99, summary.amend.p999,
                       summary.amend.max);
              fprintf(loadCsv,
                      "%u,%s,%s,%.0f,%u,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.4f,%llu,%.2f,%.2f,%.2f,%.2f,%d\n",
                      bookCount, mixName[mixIndex], variants[variantIndex].name, rate, burst, (int)summary.ok,
                      summary.messageCount, summary.all.mean, summary.all.p50, summary.all.p90,
                      summary.all.p99, summary.all.p999, summary.all.p9999, summary.all.max,
                      summary.add.p50, summary.add.p99, summary.add.p999, summary.add.max,
                      summary.cancel.p50, summary.cancel.p99, summary.cancel.p999, summary.cancel.max,
                      summary.match.p50, summary.match.p99, summary.match.p999, summary.match.max,
                      summary.lateFrac, (unsigned long long)summary.maxBacklog,
                      summary.amend.p50, summary.amend.p99, summary.amend.p999, summary.amend.max,
                      (int)variants[variantIndex].hasStats);
              if (histCsv) {
                char rateText[32], burstText[32];
                snprintf(rateText, sizeof rateText, "%.0f", rate);
                snprintf(burstText, sizeof burstText, "%u", burst);
                write_hist_rows(histCsv, bookCount, mixName[mixIndex], variants[variantIndex].name, rateText,
                                burstText, summary.hist);
              }
            }
          }
        }
        fflush(stdout);
        fflush(loadCsv);
      } else {
        std::vector<double> throughputSamples[maxVariants];
        OperationLatency latencies[maxVariants];
        for (int pass = 0; pass < throughputPasses; ++pass)
          for (int variantIndex = 0; variantIndex < variantCount; ++variantIndex)
            throughputSamples[variantIndex].push_back(variants[variantIndex].throughput(workload));
        for (int variantIndex = 0; variantIndex < variantCount; ++variantIndex)
          latencies[variantIndex] = variants[variantIndex].latency(workload, nsPerTick);
        calibrate();
        print_workload(bookCount, workload, mixName[mixIndex]);
        report_stats();
        for (int variantIndex = 0; variantIndex < variantCount; ++variantIndex) {
          std::sort(throughputSamples[variantIndex].begin(), throughputSamples[variantIndex].end());
          printf(
              "  %-13s thr ns/msg min %6.1f med %6.1f max %6.1f | lat mean "
              "%6.1f  p50 add %5.0f cxl %5.0f match %5.0f | p99 add %5.0f cxl "
              "%5.0f match %5.0f | mean add %5.1f cxl %5.1f match %5.1f | %8u "
              "slots %7.1f MB %s%s | engine HugetlbPages %llu kB\n",
              variants[variantIndex].name, throughputSamples[variantIndex][0],
              throughputSamples[variantIndex][throughputPasses / 2],
              throughputSamples[variantIndex][throughputPasses - 1], latencies[variantIndex].mean,
              latencies[variantIndex].p50[0], latencies[variantIndex].p50[1],
              latencies[variantIndex].p50[2], latencies[variantIndex].p99[0],
              latencies[variantIndex].p99[1], latencies[variantIndex].p99[2],
              latencies[variantIndex].meanByType[0], latencies[variantIndex].meanByType[1],
              latencies[variantIndex].meanByType[2], variants[variantIndex].highWater,
              variants[variantIndex].megabytes, variants[variantIndex].ok ? "OK" : "MISMATCH",
              variants[variantIndex].hasStats ? "  [stats on: not a clean timing]" : "",
              (unsigned long long)variants[variantIndex].engineHugetlbKb);
          if (hasAmends)
            printf("  %-13s amend p50 %5.0f p99 %5.0f mean %5.1f\n", "",
                   latencies[variantIndex].p50[3], latencies[variantIndex].p99[3],
                   latencies[variantIndex].meanByType[3]);
          fprintf(csv,
                  "%u,%u,%s,%s,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%."
                  "1f,%u,%.1f,%d,%.2f,%.2f,%.2f,%.1f,%.1f,%.2f,%d\n",
                  bookCount, workload.liveTarget, mixName[mixIndex], variants[variantIndex].name,
                  throughputSamples[variantIndex][0],
                  throughputSamples[variantIndex][throughputPasses / 2],
                  throughputSamples[variantIndex][throughputPasses - 1], latencies[variantIndex].mean,
                  latencies[variantIndex].p50[0], latencies[variantIndex].p50[1],
                  latencies[variantIndex].p50[2], latencies[variantIndex].p99[0],
                  latencies[variantIndex].p99[1], latencies[variantIndex].p99[2],
                  variants[variantIndex].highWater, variants[variantIndex].megabytes,
                  (int)variants[variantIndex].ok, latencies[variantIndex].meanByType[0],
                  latencies[variantIndex].meanByType[1], latencies[variantIndex].meanByType[2],
                  latencies[variantIndex].p50[3], latencies[variantIndex].p99[3],
                  latencies[variantIndex].meanByType[3], (int)variants[variantIndex].hasStats);
        }
        if (histCsv)
          for (int variant_index = 0; variant_index < variantCount; ++variant_index)
            write_hist_rows(histCsv, bookCount, mixName[mixIndex], variants[variant_index].name, "", "",
                            latencies[variant_index].hist);
        for (int variant_index = 0; variant_index < variantCount; ++variant_index)
          for (const BinStat& bin : latencies[variant_index].bins)
            fprintf(binsCsv, "%u,%s,%s,%s,%s,%s,%s,%u,%.2f,%.1f,%.1f\n", bookCount,
                    mixName[mixIndex], variants[variant_index].name,
                    kind_name(kind_of(bin.type)),
                    kSizeBin[bin_size(bin.bin)], kDepthBin[bin_depth(bin.bin)],
                    kQueueBin[bin.type][bin_queue(bin.bin)], bin.sampleCount, bin.mean,
                    bin.p50, bin.p99);
        fflush(stdout);
        fflush(csv);
        fflush(binsCsv);
      }
    }
  fclose(csv);
  fclose(binsCsv);
  if (loadCsv) fclose(loadCsv);
  if (histCsv) fclose(histCsv);
  if (statsCsv) fclose(statsCsv);
  for (int pass = 0; pass < 5; ++pass) calibrate();
  auto spread = [](std::vector<double> samples, const char* name) {
    std::sort(samples.begin(), samples.end());
    printf(
        "noise %-4s n=%zu  min %.3f  med %.3f  max %.3f ns/op  (max/min "
        "%.2fx)\n",
        name, samples.size(), samples[0], samples[samples.size() / 2], samples.back(),
        samples.back() / samples[0]);
  };
  printf("\n");
  spread(cpuSamples, "cpu");
  spread(memorySamples, "mem");
  printf("steal ticks during run: %llu\n",
         (unsigned long long)(steal_ticks() - startStealTicks));
  std::ifstream memoryInfo("/proc/meminfo");
  std::string line;
  while (std::getline(memoryInfo, line))
    if (line.rfind("AnonHugePages", 0) == 0)
      printf("%s (at exit)\n", line.c_str());
  return 0;
}
#endif
