// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Differential test: lob::classic_engine against lob::rt_engine, with 16-bit
// running totals (rt16) and with 32-bit ones (rt32, lob::rt32_engine).
//
// Identical random two-sided request streams go through both engines and
// every observable must be identical: each fill (ticket, owner, qty, price,
// leaves) in order, each result (handle value, filled, remaining, rejected,
// stale), and the resting totals (overall and per level). Handles match too:
// both engines hand out tickets from a LIFO free list in the same order and
// bump a ticket's generation on reuse, retiring it at the policy's limit.
// A share of cancels and amends carry stale or forged handles (a graveyard of
// dead ones, handle 0, all ones, tickets never issued, a live handle's
// generation off by one, random values); both engines must refuse them alike
// (result.stale, no fills, no state change).
//
// Two modes per config: direct add/cancel/amend calls, and process() blocks.
// For process() a third rt16 engine (the generator, driven call by call) runs
// ahead of the two under test so the block's cancel and amend targets and
// handles are valid at the moment each request is applied.
//
// Pools: rt16's node pool is made big enough never to be the limit; each
// config's rt16 max_live_orders equals the number of live orders classic can
// hold (min of its pool and ticket table), so rejects line up exactly. The
// pool-limited configs give classic a small node_capacity, the ticket-limited
// ones a small max_live_orders.
//
// A reject is atomic (no fills, nothing changed): every result is checked,
// and atomic_reject() builds the one case where only a ticket is missing.
//
// Build and run: make check (or make quick), which use GCC 16.2 (toolchain.mk); make
// check-clang builds it with Clang 22. With contracts and sanitizers: scripts/test_header.sh
// (step 1, Clang, ASan and UBSan, -D_GLIBCXX_ASSERTIONS).
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <span>
#include <cstdlib>
#include <iterator>
#include <new>
#include <ranges>
#include <random>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "huge_page_report.hpp"
#include "lob/classic/engine.hpp"
#include "lob/rt/engine.hpp"

// Every global operator new in this program is counted, so that an engine table
// that goes back to the ordinary heap shows up (see
// tables_come_from_one_allocation). The array and nothrow forms call these two.
static std::size_t heap_allocations = 0;
[[gnu::noinline]] void* operator new(std::size_t bytes) {
  ++heap_allocations;
  if (void* memory = std::malloc(bytes != 0 ? bytes : 1)) return memory;
  throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new(std::size_t bytes, std::align_val_t align) {
  ++heap_allocations;
  const auto alignment = static_cast<std::size_t>(align);
  const std::size_t rounded = (bytes + alignment - 1) / alignment * alignment;
  if (void* memory = std::aligned_alloc(alignment, rounded != 0 ? rounded : alignment)) {
    return memory;
  }
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* memory) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}
[[gnu::noinline]] void operator delete(void* memory, std::align_val_t) noexcept {
  std::free(memory);
}
[[gnu::noinline]] void operator delete(void* memory, std::size_t,
                                       std::align_val_t) noexcept {
  std::free(memory);
}

namespace {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

// This is the only test helper layer that packs or unpacks handle words.
constexpr u64 one_generation = u64{1} << 32;
constexpr u64 largest_level_total = 0xFFFFFFFFU;

// Build a handle with the chosen ticket and generation.
constexpr u64 make_handle(u32 ticket, u32 generation) {
  return (u64{generation} << 32) | ticket;
}

// Identify the ticket named by a handle.
constexpr u32 ticket_of(u64 handle) { return static_cast<u32>(handle); }

// Identify the generation named by a handle.
constexpr u32 generation_of(u64 handle) { return static_cast<u32>(handle >> 32); }

static int g_failures = 0;
#define EXPECT(cond, ...)                                      \
  do {                                                         \
    if (!(cond)) {                                             \
      std::printf("  FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond); \
      std::printf(__VA_ARGS__);                                \
      std::printf("\n");                                       \
      ++g_failures;                                            \
      throw 1;                                                 \
    }                                                          \
  } while (0)

struct Fill {
  u32 ticket;
  u64 owner;
  u32 qty, price, leaves;
  bool operator==(const Fill&) const = default;
};
struct Res {
  u64 handle;
  u32 filled, remaining;
  bool rejected;
  bool stale;
  bool operator==(const Res&) const = default;
};

struct Config {
  const char* name;
  u32 instruments;
  u32 live_cap;       // live orders classic can hold == rt16 max_live_orders
  bool pool_limited;  // classic limit is node_capacity (else the tickets)
  u32 big_qty_pct;    // percent of adds with a large size (rt16 wide nodes)
  u32 price_span;     // adds use prices in [mid - span, mid + span]
  // Percent of adds with a huge size, 2^28 to 2^30 lots, so that a level's
  // total passes 2^31 and reaches the limit of 0xFFFFFFFF (see
  // keep_level_total_in_range()).
  u32 huge_qty_pct = 0;
  // For policies with allow_wide_orders off: orders that rest (a resting add,
  // an amend) are cut down to 65,535 lots, the most a node's total holds, while
  // immediate-or-cancel orders keep their size, however big. Both engines see
  // the same, cut, requests.
  bool resting_fits_node = false;
};

template <class Policy>
struct EngineOf;

// Policies are built from the config's compile-time knobs.
template <u32 LPB, std::size_t LIVE, std::size_t CLASSIC_POOL,
          std::size_t CLASSIC_TICKETS, u32 GenBits, u32 LaT, u32 LaN, u32 Delay,
          u32 TotalBits = 16, bool AllowWide = true>
struct Pol {
  struct rt : lob::rt16_default_policy {
    static constexpr u32 total_bits = TotalBits;
    static constexpr bool allow_wide_orders = AllowWide;
    static constexpr u32 generation_bits = GenBits;
    static constexpr u32 levels_per_book = LPB;
    static constexpr u32 merge_delay = Delay;
    static constexpr u32 lookahead_table = LaT;
    static constexpr u32 lookahead_node = LaN;
    static constexpr std::size_t node_capacity = 4 * LIVE + 64;
    static constexpr std::size_t max_live_orders = LIVE;
  };
  struct cl : lob::classic_default_policy {
    static constexpr u32 generation_bits = GenBits;
    static constexpr u32 levels_per_book = LPB;
    static constexpr u32 lookahead_table = LaT;
    static constexpr u32 lookahead_node = LaN;
    static constexpr std::size_t node_capacity = CLASSIC_POOL;
    static constexpr std::size_t max_live_orders = CLASSIC_TICKETS;
  };
};

struct Live {
  u64 handle;
  u32 inst, side, price, qty;
  size_t pos;
};

template <class P>
struct Runner {
  using RT = lob::rt_engine<typename P::rt>;
  using CL = lob::classic_engine<typename P::cl>;
  static constexpr u32 LPB = RT::levels_per_book;
  static_assert(RT::levels_per_book == CL::levels_per_book);
  static_assert(static_cast<int>(RT::side::buy) ==
                    static_cast<int>(CL::side::buy) &&
                static_cast<int>(RT::side::sell) ==
                    static_cast<int>(CL::side::sell));

  Config cfg;
  std::mt19937_64 rng;
  RT rt, gen;
  CL cl;
  std::unordered_map<u64, Live> live;
  std::vector<u64> ids;
  std::vector<u64> graveyard;  // handles of orders that are dead for good
  u64 next_id = 1;
  bool gen_used = false;  // process() mode drives the generator engine
  u64 op_count = 0;
  u64 target_id = 0;  // the order gen_op() chose to cancel or amend
  bool amend_target_live = false;  // gen_op() chose an amend of a live order
  // coverage counters
  u64 n_add = 0, n_ioc = 0, n_cancel = 0, n_amend_in = 0, n_amend_re = 0,
      n_amend_same = 0, n_cross = 0, n_partial_rest = 0, n_fills = 0,
      n_reject = 0, n_amend_reject = 0, n_big = 0, n_stale = 0, n_bad_price = 0;
  u64 top_level_total = 0;  // the most lots seen at one price level

  Runner(const Config& c, u64 seed)
      : cfg(c), rng(seed), rt(c.instruments), gen(c.instruments),
        cl(c.instruments) {}

  u32 rnd(u32 n) { return static_cast<u32>(rng() % n); }

  void forget(u64 id) {
    auto it = live.find(id);
    if (it == live.end()) return;
    const size_t pos = it->second.pos;
    ids[pos] = ids.back();
    live[ids[pos]].pos = pos;
    ids.pop_back();
    live.erase(id);
  }
  void bury(u64 handle) {
    if (graveyard.size() < 512) {
      graveyard.push_back(handle);
    } else {
      graveyard[rng() % graveyard.size()] = handle;
    }
  }
  // A cancel or amend request with a handle that names no live order.
  lob::request stale_op() {
    lob::request r{};
    r.type = static_cast<std::uint8_t>(rnd(2) == 0 ? lob::request_type::cancel
                                                   : lob::request_type::amend);
    r.instrument = rnd(cfg.instruments);
    r.side = static_cast<std::uint8_t>(rnd(2));
    r.price = pick_price(r.side);
    r.qty = pick_qty();
    const u32 k = rnd(8);
    if ((k < 3 || ids.empty()) && !graveyard.empty()) {
      r.handle = graveyard[rnd(static_cast<u32>(graveyard.size()))];
    } else if (k == 3 && !ids.empty()) {  // a live ticket, generation off by one
      const u64 h = live.at(ids[rnd(static_cast<u32>(ids.size()))]).handle;
      r.handle = rnd(2) == 0 ? h + one_generation : h - one_generation;
    } else if (k == 4) {
      r.handle = rnd(2) == 0 ? 0 : ~u64{0};
    } else if (k == 5) {  // ticket never issued, any generation
      r.handle = (u64{rnd(1000)} << 32) | (cfg.live_cap + rnd(4));
    } else if (k == 6) {  // anywhere in the ticket range, generation 0
      r.handle = rnd(cfg.live_cap + 2);
    } else {
      r.handle = rng();
    }
    return r;
  }
  // An add, or an amend of a live order, at a price outside the book. The
  // price is 0xFFFFFFFF or close to it, or a little past the last level.
  lob::request bad_price_op() {
    static constexpr u32 offsets[] = {0, 1, 2, 1000, 0x7FFFFFFFu};
    lob::request r{};
    const u32 pick = rnd(8);
    r.price = pick < 5 ? LPB + offsets[pick] : 0xFFFFFFFFu - rnd(16);
    r.qty = pick_qty();
    if (!ids.empty() && rnd(2) == 0) {
      const u64 id = ids[rnd(static_cast<u32>(ids.size()))];
      const Live& l = live.at(id);
      target_id = id;
      r.type = static_cast<std::uint8_t>(lob::request_type::amend);
      r.instrument = l.inst;
      r.handle = l.handle;
      r.side = static_cast<std::uint8_t>(l.side);
      return r;
    }
    r.type = static_cast<std::uint8_t>(lob::request_type::add);
    r.instrument = rnd(cfg.instruments);
    r.side = static_cast<std::uint8_t>(rnd(2));
    r.owner = static_cast<u32>(next_id++);
    r.tif = static_cast<std::uint8_t>(rnd(100) < 25
                                       ? lob::time_in_force::immediate_or_cancel
                                       : lob::time_in_force::rest);
    return r;
  }
  // Update the model from one op's fills and result (uses the generator's).
  void note_fills(const std::vector<Fill>& fs) {
    for (const Fill& f : fs) {
      // The fill names the resting order's ticket: the low half of its handle.
      EXPECT(f.ticket == ticket_of(live.at(f.owner).handle),
             "fill ticket %u vs handle %llx", f.ticket,
             (unsigned long long)live.at(f.owner).handle);
      if (f.leaves == 0) {
        bury(live.at(f.owner).handle);
        forget(f.owner);
      } else {
        live.at(f.owner).qty = f.leaves;
      }
    }
  }

  u32 pick_qty() {
    if (rnd(100) < cfg.big_qty_pct) {
      ++n_big;
      return 60000 + rnd(80000);  // crosses u16 range: wide nodes in rt16
    }
    if (rnd(100) < cfg.huge_qty_pct) {
      ++n_big;
      return 0x10000000U + rnd(0x30000000U);
    }
    const u32 k = rnd(10);
    return k < 6 ? 1 + rnd(6) : (k < 9 ? 1 + rnd(40) : 1 + rnd(400));
  }
  // Mostly passive prices (buys below the mid, sells above it) so books fill
  // up and pools run out; a quarter anywhere in the band, so orders cross.
  u32 pick_price(u32 side) {
    const u32 mid = LPB / 2;
    const u32 span = std::min(cfg.price_span, mid - 1);
    if (rnd(100) < 25) return mid - span + rnd(2 * span + 1);
    return static_cast<lob::side>(side) == lob::side::buy ? mid - 1 - rnd(span) : mid + rnd(span);
  }
  // Phases: 2000 ops with few cancels (books grow into the pool limits), then
  // 2000 with many (they drain, tickets and orders recycle).
  bool growing_phase() const {
    constexpr u32 phase_length = 2000;
    return (op_count / phase_length) % 2 == 0;
  }
  u32 cancel_pct() const { return growing_phase() ? 4 : 30; }
  u32 amend_pct() const { return growing_phase() ? 4 : 20; }

  // The engines' precondition on a level's lots: the total at one price, with
  // an order that rests there, fits in 32 bits. The huge sizes would break it,
  // so an order that would not fit is cut down to what does, which makes some
  // levels reach exactly 0xFFFFFFFF; one that has no room at all is made
  // immediate-or-cancel (an add) or left as it is (an amend).
  void keep_level_total_in_range(lob::request& request) {
    if (cfg.huge_qty_pct == 0 || request.price >= LPB) return;
    const RT& view = gen_used ? gen : rt;
    const auto type = static_cast<lob::request_type>(request.type);
    if (type == lob::request_type::add) {
      const u64 room = largest_level_total -
          view.level_total(request.instrument, static_cast<typename RT::side>(request.side), request.price);
      if (request.qty > room) {
        if (room == 0) {
          request.tif = static_cast<std::uint8_t>(lob::time_in_force::immediate_or_cancel);
        } else {
          request.qty = static_cast<u32>(room);
        }
      }
    } else if (type == lob::request_type::amend && amend_target_live) {
      const Live& resting = live.at(target_id);
      u64 others =
          view.level_total(resting.inst, static_cast<typename RT::side>(resting.side), request.price);
      if (request.price == resting.price) others -= resting.qty;
      const u64 room = largest_level_total - others;
      if (request.qty > room) {
        if (room == 0) {
          request.price = resting.price;
          request.qty = resting.qty;
        } else {
          request.qty = static_cast<u32>(room);
        }
      }
    }
  }

  // With resting_fits_node: no order that may rest is above 65,535 lots (an add
  // that rests, any amend), which is the precondition of an engine without
  // wide orders. An immediate-or-cancel add is left alone.
  static void cut_resting_to_node_total(lob::request& request) {
    constexpr u32 largest_total = 65535;
    const auto type = static_cast<lob::request_type>(request.type);
    const bool rests = type == lob::request_type::add &&
                       static_cast<lob::time_in_force>(request.tif) == lob::time_in_force::rest;
    if ((rests || type == lob::request_type::amend) && request.qty > largest_total) {
      request.qty = largest_total;
    }
  }

  // One generated op, as a request (handles/ids valid right now).
  lob::request gen_op() {
    amend_target_live = false;
    lob::request r = gen_op_unclamped();
    keep_level_total_in_range(r);
    if (cfg.resting_fits_node) cut_resting_to_node_total(r);
    return r;
  }
  lob::request gen_op_unclamped() {
    lob::request r{};
    const u32 k = rnd(100);
    ++op_count;
    if (rnd(100) < 8) {
      return stale_op();
    }
    if (rnd(100) < 3) {
      return bad_price_op();
    }
    if (k < cancel_pct() && !ids.empty()) {  // cancel
      const u64 id = ids[rnd(static_cast<u32>(ids.size()))];
      const Live& l = live.at(id);
      target_id = id;
      r.type = static_cast<std::uint8_t>(lob::request_type::cancel);
      r.instrument = l.inst;
      r.handle = l.handle;
      return r;
    }
    if (k < cancel_pct() + amend_pct() && !ids.empty()) {  // amend
      const u64 id = ids[rnd(static_cast<u32>(ids.size()))];
      const Live& l = live.at(id);
      target_id = id;
      amend_target_live = true;
      r.type = static_cast<std::uint8_t>(lob::request_type::amend);
      r.instrument = l.inst;
      r.handle = l.handle;
      r.side = static_cast<std::uint8_t>(l.side);
      const u32 m = rnd(10);
      if (m < 3) {  // same price, lower size (in place) when it can be
        r.price = l.price;
        r.qty = l.qty > 1 ? 1 + rnd(l.qty - 1) : 1;
      } else if (m < 4) {  // same price, same size
        r.price = l.price;
        r.qty = l.qty;
      } else if (m < 5) {  // same price, larger size: re-add
        r.price = l.price;
        r.qty = static_cast<u32>(std::min<u64>(u64{l.qty} + 1 + rnd(8), 0xFFFFFFFFU));
      } else {  // new price (may cross, may equal), any size
        r.price = pick_price(l.side);
        r.qty = pick_qty();
      }
      return r;
    }
    r.type = static_cast<std::uint8_t>(lob::request_type::add);
    r.instrument = rnd(cfg.instruments);
    r.side = static_cast<std::uint8_t>(rnd(2));
    // Mostly passive-ish adds near the mid; a share are deliberately
    // aggressive so they cross and sweep several levels.
    const u32 a = rnd(100);
    if (a < 12) {
      r.price = static_cast<lob::side>(r.side) == lob::side::buy ? LPB - 1 - rnd(3) : rnd(3);  // far through the book
    } else {
      r.price = pick_price(r.side);
    }
    r.qty = pick_qty();
    r.owner = static_cast<u32>(next_id++);
    r.tif = static_cast<std::uint8_t>(rnd(100) < 25
                                       ? lob::time_in_force::immediate_or_cancel
                                       : lob::time_in_force::rest);
    return r;
  }

  // Apply one request to engine E in call-by-call form.
  template <class E>
  static auto apply(E& e, const lob::request& r, std::vector<Fill>& out) {
    auto fill = [&](u32 t, u32 owner, u32 q, u32 p, u32 lv) {
      out.push_back(Fill{t, owner, q, p, lv});
    };
    using H = typename E::handle;
    switch (static_cast<lob::request_type>(r.type)) {
      case lob::request_type::add:
        return e.add(r.instrument, static_cast<typename E::side>(r.side),
                     r.price, r.qty, r.owner, fill,
                     static_cast<typename E::time_in_force>(r.tif));
      case lob::request_type::cancel: {
        const bool ok = e.cancel(H{r.handle});
        return typename E::result{H{}, 0, 0, false, !ok};
      }
      case lob::request_type::amend:
        return e.amend(H{r.handle}, r.price, r.qty, fill);
    }
    std::abort();
  }
  template <class E>
  static Res to_res(const typename E::result& x) {
    return Res{x.resting.value(), x.filled, x.remaining, x.rejected, x.stale};
  }

  // Update the model after the generator applied r with result g.
  void note_result(const lob::request& r, const Res& g,
                   const std::vector<Fill>& fs) {
    const auto t = static_cast<lob::request_type>(r.type);
    // A reject is atomic: it never follows a fill.
    EXPECT(!g.rejected || g.filled == 0, "rejected with %u filled", g.filled);
    EXPECT(!g.rejected || fs.empty(), "rejected with %zu fill calls",
           fs.size());
    if (g.stale) {  // refused: nothing changed, no fills, nothing to learn
      EXPECT(fs.empty() && g.filled == 0 && g.remaining == 0 &&
                 g.handle == 0 && !g.rejected,
             "a stale result carries fills or a handle");
      ++n_stale;
      return;
    }
    if (t == lob::request_type::cancel) {
      bury(live.at(target_id).handle);
      forget(target_id);
      ++n_cancel;
      return;
    }
    if (r.price >= LPB && t != lob::request_type::cancel) {
      // Outside the book: refused whole. An add leaves nothing, an amend
      // leaves the order resting and its handle live (the model keeps both).
      // A refused amend leaves the order resting: its handle comes back.
      const u64 expected_handle =
          t == lob::request_type::amend ? live.at(target_id).handle : 0;
      EXPECT(g.rejected && g.filled == 0 && g.remaining == r.qty &&
                 g.handle == expected_handle && fs.empty(),
             "bad price %u not refused cleanly", r.price);
      ++n_bad_price;
      return;
    }
    if (t == lob::request_type::add) {
      ++n_add;
      if (r.tif == 1) ++n_ioc;
      if (g.filled != 0) ++n_cross;
      if (g.filled != 0 && g.remaining != 0 && r.tif == 0 && !g.rejected)
        ++n_partial_rest;
      if (g.rejected) ++n_reject;
      note_fills(fs);
      if (g.remaining != 0 && r.tif == 0 && !g.rejected) {
        live[r.owner] = Live{g.handle, r.instrument, r.side, r.price,
                             g.remaining, ids.size()};
        ids.push_back(r.owner);
      }
      return;
    }
    const u64 id = target_id;
    const Live l = live.at(id);
    const bool same_price = r.price == l.price;
    if (same_price && r.qty == l.qty) {
      ++n_amend_same;
      return;  // nothing changed
    }
    if (same_price && r.qty < l.qty) {
      ++n_amend_in;
      live.at(id).qty = r.qty;
      return;
    }
    ++n_amend_re;
    if (g.rejected) ++n_amend_reject;
    // The amended order is gone from its old place; fills may include others.
    forget(id);
    note_fills(fs);
    if (g.remaining != 0 && !g.rejected) {
      EXPECT(g.handle == l.handle, "amend moved the handle");
      live[id] = Live{g.handle, r.instrument, r.side, r.price, g.remaining,
                      ids.size()};
      ids.push_back(id);
    } else {
      bury(l.handle);  // filled in full or rejected: the old handle is stale
    }
  }

  void check_totals(const char* where) {
    EXPECT(rt.resting_lots() == cl.resting_lots(), "%s: lots rt=%llu cl=%llu",
           where, (unsigned long long)rt.resting_lots(),
           (unsigned long long)cl.resting_lots());
    for (u32 i = 0; i < cfg.instruments; ++i)
      for (u32 p = 0; p < LPB; ++p)
        for (int s = 0; s < 2; ++s) {
          const u64 total = rt.level_total(i, static_cast<typename RT::side>(s), p);
          EXPECT(total == cl.level_total(i, static_cast<typename CL::side>(s), p),
                 "%s: level total inst %u side %d price %u", where, i, s, p);
          top_level_total = std::max(top_level_total, total);
        }
  }

  // Direct calls.
  void run_direct(size_t ops) {
    for (size_t k = 0; k < ops; ++k) {
      const lob::request r = gen_op();
      std::vector<Fill> fr, fc;
      const Res a = to_res<RT>(apply(rt, r, fr));
      const Res b = to_res<CL>(apply(cl, r, fc));
      EXPECT(a == b, "op %zu type %u: result rt(h=%llu f=%u r=%u rej=%d st=%d) "
                     "cl(h=%llu f=%u r=%u rej=%d st=%d)",
             k, r.type, (unsigned long long)a.handle, a.filled, a.remaining,
             a.rejected, a.stale, (unsigned long long)b.handle, b.filled,
             b.remaining, b.rejected, b.stale);
      EXPECT(fr == fc, "op %zu type %u: fill sequences differ (rt %zu, cl %zu)",
             k, r.type, fr.size(), fc.size());
      n_fills += fr.size();
      EXPECT(!b.rejected || (b.filled == 0 && fc.empty()),
             "classic rejected after a fill");
      note_result(r, a, fr);
      if ((k & 255) == 255) check_totals("direct");
    }
    check_totals("direct end");
  }

  // process() blocks.
  void run_blocks(size_t ops, u32 max_block) {
    gen_used = true;
    size_t done_ops = 0;
    while (done_ops < ops) {
      const u32 len = 1 + rnd(max_block);
      std::vector<lob::request> blk;
      std::vector<Res> gres;
      std::vector<std::vector<Fill>> gfills;
      for (u32 j = 0; j < len; ++j) {
        const lob::request r = gen_op();
        std::vector<Fill> fs;
        const Res g = to_res<RT>(apply(gen, r, fs));
        note_result(r, g, fs);
        blk.push_back(r);
        gres.push_back(g);
        gfills.push_back(std::move(fs));
      }
      // Occasionally view the block strided inside larger frames, as an
      // Aeron block is.
      const bool strided = rnd(3) == 0;
      std::vector<std::byte> frames;
      std::vector<Fill> fa, fb;
      std::vector<std::pair<size_t, Res>> ra, rb;
      auto run = [&](auto& eng, auto&& block, std::vector<Fill>& fo,
                     std::vector<std::pair<size_t, Res>>& ro) {
        using E = std::remove_reference_t<decltype(eng)>;
        eng.process(
            block,
            [&](u32 t, u32 owner, u32 q, u32 p, u32 lv) {
              fo.push_back(Fill{t, owner, q, p, lv});
            },
            [&](size_t i, const typename E::result& x) {
              ro.emplace_back(i, to_res<E>(x));
            });
      };
      if (strided) {
        constexpr size_t stride = 64, off = 32;
        frames.assign(stride * blk.size() + off, std::byte{0});
        for (size_t i = 0; i < blk.size(); ++i)
          std::memcpy(frames.data() + off + (i * stride), &blk[i],
                      sizeof(lob::request));
        // offset is 8-aligned within a vector of std::byte (>=16 aligned)
        lob::strided_requests v(frames.data() + off, stride, blk.size());
        run(rt, v, fa, ra);
        run(cl, v, fb, rb);
      } else {
        run(rt, std::span<const lob::request>(blk), fa, ra);
        run(cl, std::span<const lob::request>(blk), fb, rb);
      }
      EXPECT(ra.size() == blk.size() && rb.size() == blk.size(),
             "done count");
      for (size_t i = 0; i < blk.size(); ++i) {
        EXPECT(ra[i].first == i && rb[i].first == i, "done index");
        EXPECT(ra[i].second == rb[i].second,
               "block req %zu type %u: result mismatch", i, blk[i].type);
        EXPECT(ra[i].second == gres[i], "rt16 process vs rt16 call-by-call");
        EXPECT(!rb[i].second.rejected || rb[i].second.filled == 0,
               "classic rejected after a fill");
      }
      EXPECT(fa == fb, "block fill sequences differ (rt %zu, cl %zu)",
             fa.size(), fb.size());
      std::vector<Fill> fg;
      for (auto& f : gfills) fg.insert(fg.end(), f.begin(), f.end());
      EXPECT(fa == fg, "process() fills vs call-by-call fills");
      n_fills += fa.size();
      done_ops += blk.size();
      check_totals("blocks");
      EXPECT(gen.resting_lots() == rt.resting_lots(), "generator drifted");
    }
  }

  void drain() {
    // Cancel everything left: both engines must come back empty.
    std::vector<u64> all = ids;
    for (u64 id : all) {
      const Live l = live.at(id);
      EXPECT(rt.cancel(typename RT::handle{l.handle}), "drain: live handle stale");
      EXPECT(cl.cancel(typename CL::handle{l.handle}), "drain: live handle stale");
      if (gen_used) gen.cancel(typename RT::handle{l.handle});
      EXPECT(!rt.cancel(typename RT::handle{l.handle}) &&
                 !cl.cancel(typename CL::handle{l.handle}),
             "drain: a second cancel was not refused");
      bury(l.handle);
      forget(id);
    }
    EXPECT(rt.resting_lots() == 0 && cl.resting_lots() == 0, "drain");
    check_totals("drain");
    EXPECT(cl.free_nodes() == cl.node_capacity, "classic leaked orders");
  }
};

template <class P>
bool run_config(const Config& cfg, u64 seed, size_t ops, bool blocks) {
  try {
    Runner<P> r(cfg, seed);
    if (blocks)
      r.run_blocks(ops, 40);
    else
      r.run_direct(ops);
    r.drain();
    // A second wave after a full drain: recycled pools, same handles.
    if (blocks)
      r.run_blocks(ops / 4, 7);
    else
      r.run_direct(ops / 4);
    r.drain();
    // A config built for huge sizes (a quarter or more of the adds, on a few
    // levels) must have taken a level past 2^31 lots.
    EXPECT(cfg.huge_qty_pct < 25 || r.top_level_total > (u64{1} << 31),
           "huge sizes never took a level past 2^31 (top %llu)",
           (unsigned long long)r.top_level_total);
    std::printf(
        "%-26s %-7s seed %llu OK  (adds %llu ioc %llu cancels %llu amend: "
        "in-place %llu re-add %llu same %llu; crossing %llu, part-fill+rest "
        "%llu, fills %llu, rejects %llu (amend %llu), big %llu, stale %llu, bad price %llu, top level %llu)\n",
        cfg.name, blocks ? "process" : "direct", (unsigned long long)seed,
        (unsigned long long)r.n_add, (unsigned long long)r.n_ioc,
        (unsigned long long)r.n_cancel, (unsigned long long)r.n_amend_in,
        (unsigned long long)r.n_amend_re, (unsigned long long)r.n_amend_same,
        (unsigned long long)r.n_cross, (unsigned long long)r.n_partial_rest,
        (unsigned long long)r.n_fills, (unsigned long long)r.n_reject,
        (unsigned long long)r.n_amend_reject, (unsigned long long)r.n_big,
        (unsigned long long)r.n_stale, (unsigned long long)r.n_bad_price,
        (unsigned long long)r.top_level_total);
    return true;
  } catch (int) {
    std::printf("%-26s %-7s seed %llu FAILED\n", cfg.name,
                blocks ? "process" : "direct", (unsigned long long)seed);
    return false;
  }
}

//          LPB LIVE  CPOOL CTICK  gen LaT LaN Delay
using P1 = Pol<16, 64, 64, 4096, 32, 8, 4, 8>;
using P2 = Pol<64, 300, 300, 300, 32, 6, 2, 1>;
using P3 = Pol<128, 1500, 1500, 5000, 32, 8, 4, 64>;
// pool-limited classic: pool 40, tickets plenty; rt16 live == 40. rt16's
// ticket table is full at the same moment; its marketable resting adds must
// still be accepted, as classic's are (the match frees tickets).
using P4 = Pol<200, 40, 40, 5000, 32, 12, 3, 1>;
// ticket-limited classic: pool plenty, tickets 30
using P5 = Pol<32, 30, 5000, 30, 32, 8, 4, 4>;
using P6 = Pol<48, 3, 3, 3, 32, 5, 4, 8>;  // tiny
using P7 = Pol<256, 100000, 100000, 100000, 32, 8, 4, 8>;
// 3-bit generations: tickets wrap, retire, and the table runs dry
using P8 = Pol<32, 2000, 5000, 2000, 3, 8, 4, 4>;
using P9 = Pol<64, 40, 40, 40, 1, 6, 2, 2>;  // 1 bit: fast exhaustion
// The same shapes with 32-bit totals (8 orders to a node), where sizes above
// 65,535 lots share nodes, and huge sizes drive level totals to 0xFFFFFFFF.
using P1x32 = Pol<16, 64, 64, 4096, 32, 8, 4, 8, 32>;
using P3x32 = Pol<128, 1500, 1500, 5000, 32, 8, 4, 64, 32>;
using P4x32 = Pol<200, 40, 40, 5000, 32, 12, 3, 1, 32>;
using P5x32 = Pol<32, 30, 5000, 30, 32, 8, 4, 4, 32>;
using P6x32 = Pol<48, 3, 3, 3, 32, 5, 4, 8, 32>;
using P8x32 = Pol<32, 2000, 5000, 2000, 3, 8, 4, 4, 32>;
using P9x32 = Pol<64, 40, 40, 40, 1, 6, 2, 2, 32>;
// Huge sizes on a few levels, so level totals pass 2^31 and reach 0xFFFFFFFF.
using P10x32 = Pol<64, 300, 300, 300, 32, 8, 4, 8, 32>;
using P11x32 = Pol<16, 40, 40, 5000, 32, 2, 1, 1, 32>;
// 16-bit totals with wide orders off: big orders (60,000 to 140,000 lots) are
// immediate-or-cancel only, and the ones that rest are cut to 65,535.
using P1nw = Pol<16, 64, 64, 4096, 32, 8, 4, 8, 16, false>;
using P3nw = Pol<128, 1500, 1500, 5000, 32, 8, 4, 64, 16, false>;
using P4nw = Pol<200, 40, 40, 5000, 32, 12, 3, 1, 16, false>;
using P8nw = Pol<32, 2000, 5000, 2000, 3, 8, 4, 4, 16, false>;
// Staggered widths (132 and 130 levels), as a wide book would have.
using P12 = Pol<lob::staggered_levels(128), 300, 300, 300, 32, 8, 4, 8>;
using P12x32 =
    Pol<lob::staggered_levels(128, 32), 300, 300, 300, 32, 8, 4, 8, 32>;

}  // namespace

// high_water_bytes() from the layout: fresh orders x 32 bytes + ticket table x 8.
struct Small : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 4;
  static constexpr std::size_t max_live_orders = 5;
};
bool high_water_bytes_exact() {
  lob::classic_engine<Small> e(1);
  auto nf = [](u32, u32, u32, u32, u32) {};
  using E = lob::classic_engine<Small>;
  bool ok = e.high_water_bytes() == 5u * 8u;
  const auto a = e.add(0, E::side::sell, 1, 1, 1, nf).resting;
  e.add(0, E::side::sell, 2, 1, 2, nf);
  e.add(0, E::side::sell, 3, 1, 3, nf);
  ok &= e.high_water_bytes() == 3u * 32u + 5u * 8u;
  e.cancel(a);
  ok &= e.high_water_bytes() == 3u * 32u + 5u * 8u;  // high-water mark
  std::printf("%-26s %s\n", "classic high_water_bytes", ok ? "OK" : "FAILED");
  return ok;
}

// A block of stale cancels and amends whose instrument, side and price hints
// are garbage must complete with every result stale and the book unchanged.
// The look-ahead reads those hints, so a sanitizer build catches an unclamped
// one.
template <class E>
bool garbage_hints_stale(const char* name) {
  E e(2);
  auto nf = [](u32, u32, u32, u32, u32) {};
  e.add(0, E::side::buy, 10, 5, 1, nf);
  e.add(0, E::side::sell, 50, 7, 2, nf);
  e.add(1, E::side::buy, 20, 3, 3, nf);
  const u64 lots = e.resting_lots();
  const u64 l0 = e.level_total(0, E::side::buy, 10);
  const u32 inst[] = {2, 3, 1000000, 0xFFFFFFFFu};
  std::vector<lob::request> blk(24);
  for (std::size_t i = 0; i < blk.size(); ++i) {
    lob::request& r = blk[i];
    r = lob::request{};
    r.type = (i % 3 == 2) ? 2 : 1;  // cancel, cancel, amend
    r.handle = (i % 2 == 0) ? 0 : make_handle(0xFFFFFFF0u, 0xDEAD);
    r.instrument = inst[i % 4];
    r.side = static_cast<std::uint8_t>(200 + i);
    r.price = (i % 2 == 0) ? 0xFFFFFFFFu : 1000000u;
    r.qty = 1;
  }
  // Amends must name an in-range price; their hints are the handle alone.
  for (auto& r : blk) {
    if (r.type == 2) r.price = 1;
  }
  std::size_t stale = 0;
  e.process(blk, nf, [&](std::size_t, const typename E::result& x) {
    stale += x.stale ? 1U : 0U;
  });
  const bool ok = stale == blk.size() && e.resting_lots() == lots &&
                  e.level_total(0, E::side::buy, 10) == l0;
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A price outside the book (price >= levels_per_book, here 128) is refused by
// both engines alike: result::rejected with the whole quantity remaining, no
// fills, nothing changed. An amend to such a price leaves the order resting,
// untouched, and its handle live. A stale handle still reads as stale. The
// same holds for requests inside a process() block. The prices include values
// near 2^32, which would wrap any arithmetic that added to them.
template <class E>
bool bad_price_refused(const char* name) {
  constexpr u32 levels = 128;
  E engine(2);
  u32 fills = 0;
  auto count_fill = [&](u32, u32, u32, u32, u32) { ++fills; };
  auto no_fill = [](u32, u32, u32, u32, u32) {};
  const auto sell = engine.add(0, E::side::sell, 50, 3, 1, no_fill).resting;
  const auto buy = engine.add(0, E::side::buy, 40, 2, 2, no_fill).resting;
  const u64 lots = engine.resting_lots();
  const u32 bad_prices[] = {levels,     levels + 1, 1000,       65536,
                            0x7FFFFFFFu, 0x80000000u, 0xFFFFFFF0u, 0xFFFFFFFEu,
                            0xFFFFFFFFu};
  bool ok = sell != typename E::handle{} && buy != typename E::handle{};
  for (const u32 price : bad_prices) {
    for (const auto side : {E::side::buy, E::side::sell}) {
      for (const auto tif : {E::time_in_force::rest,
                             E::time_in_force::immediate_or_cancel}) {
        const auto refusal = engine.add(0, side, price, 5, 9, count_fill, tif);
        ok &= refusal.rejected && refusal.filled == 0 && refusal.remaining == 5 &&
              refusal.resting == typename E::handle{} && !refusal.stale;
      }
    }
    const auto amended_sell = engine.amend(sell, price, 3, count_fill);
    ok &= amended_sell.rejected && amended_sell.filled == 0 && amended_sell.remaining == 3 && !amended_sell.stale &&
          amended_sell.resting == sell;
    const auto amended_buy = engine.amend(buy, price, 1, count_fill);  // a smaller size too
    ok &= amended_buy.rejected && amended_buy.filled == 0 && !amended_buy.stale && amended_buy.resting == buy;
  }
  ok &= fills == 0 && engine.resting_lots() == lots &&
        engine.level_total(0, E::side::sell, 50) == 3 &&
        engine.level_total(0, E::side::buy, 40) == 2;
  // The last price inside the book still works, and the orders can still be
  // amended and cancelled: their handles are live.
  const auto edge = engine.add(0, E::side::sell, levels - 1, 1, 3, no_fill);
  ok &= !edge.rejected && edge.resting != typename E::handle{};
  ok &= engine.cancel(edge.resting);
  const auto same = engine.amend(sell, 50, 3, no_fill);
  ok &= !same.rejected && same.resting == sell;
  // A request block mixing bad and good requests, in order.
  std::vector<lob::request> blk(5);
  for (auto& slot : blk) slot = lob::request{};
  blk[0].type = 0; blk[0].instrument = 0; blk[0].side = 1;  // add, bad price
  blk[0].price = 0xFFFFFFFFu; blk[0].qty = 4; blk[0].owner = 7;
  blk[1].type = 2; blk[1].handle = sell.value(); blk[1].price = levels;  // amend
  blk[1].qty = 3; blk[1].instrument = 0; blk[1].side = 1;
  blk[2].type = 0; blk[2].instrument = 0; blk[2].side = 1;  // add, good price
  blk[2].price = 60; blk[2].qty = 4; blk[2].owner = 7;
  blk[3].type = 2; blk[3].handle = buy.value(); blk[3].price = 0x80000000u;
  blk[3].qty = 2; blk[3].instrument = 0; blk[3].side = 0;  // amend, bad price
  blk[4].type = 1; blk[4].handle = sell.value(); blk[4].instrument = 0;
  blk[4].side = 1;  // cancel: the amend above must have left it live
  std::array<bool, 5> rejected{};
  std::array<bool, 5> stale{};
  engine.process(blk, no_fill, [&](std::size_t index, const typename E::result& outcome) {
    rejected[index] = outcome.rejected;
    stale[index] = outcome.stale;
  });
  ok &= rejected[0] && rejected[1] && !rejected[2] && rejected[3] &&
        !rejected[4] && !stale[1] && !stale[3] && !stale[4];
  ok &= engine.level_total(0, E::side::sell, 60) == 4 &&
        engine.level_total(0, E::side::sell, 50) == 0 &&
        engine.level_total(0, E::side::buy, 40) == 2;
  // A stale handle with a bad price is stale, not rejected.
  const auto late = engine.amend(sell, 0xFFFFFFFFu, 1, no_fill);
  ok &= late.stale && !late.rejected;
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A fill callback gets its own copies of the order's ticket and owner. This one
// takes them by reference and writes over both. If the engine passed the ones
// it keeps in the book, an order for owner 42 that was part filled would next
// trade as owner 99's, and its handle would be dead. The orders are swept in
// every way the engine has: part of an order, whole orders, a whole price
// level, and (70,000 lots) an order too big for a 16-bit total.
// Only a release build can fail this: in a debug build the contract checks
// stand between the engine and the callback, and pass copies.
template <class E>
bool callbacks_cannot_change_the_book(const char* name) {
  bool ok = true;
  auto no_fill = [](u32, u32, u32, u32, u32) {};
  for (const u32 order_lots : {10u, 70000u}) {
    E engine(1);
    u64 lots_filled = 0;
    auto overwrite = [&](auto&& ticket, auto&& owner, u32 qty, u32, u32) {
      lots_filled += qty;
      ticket += 1;
      owner = 99;
    };
    std::array<typename E::handle, 4> resting{};
    for (u32 index = 0; index < resting.size(); ++index) {
      resting[index] =
          engine.add(0, E::side::sell, 50, order_lots, 42 + index, no_fill).resting;
    }
    // Part of the first order, then the rest of it, all of the second and part
    // of the third.
    const u32 part = 3;
    ok &= engine.add(0, E::side::buy, 50, part, 1, overwrite).filled == part;
    ok &= engine.level_total(0, E::side::sell, 50) == 4 * order_lots - part;
    ok &= engine.add(0, E::side::buy, 50, 2 * order_lots, 1, overwrite).filled ==
          2 * order_lots;
    ok &= lots_filled == 2 * order_lots + part;
    ok &= engine.level_total(0, E::side::sell, 50) == 2 * order_lots - part;
    ok &= !engine.cancel(resting[0]) && !engine.cancel(resting[1]);
    // The next fill still names the third order and its owner.
    u32 next_ticket = 0;
    u32 next_owner = 0;
    auto record = [&](u32 ticket, u32 owner, u32, u32, u32) {
      next_ticket = ticket;
      next_owner = owner;
    };
    engine.add(0, E::side::buy, 50, 1, 1, record);
    ok &= next_ticket == static_cast<u32>(resting[2].value()) && next_owner == 44;
    ok &= engine.cancel(resting[2]);
    // Sweep the level empty through a block.
    std::vector<lob::request> block(2);
    for (auto& req : block) {
      req = lob::request{};
      req.type = 0;
      req.side = 0;
      req.price = 50;
      req.qty = order_lots / 2;
    }
    engine.process(block, overwrite, [](std::size_t, const typename E::result&) {});
    ok &= lots_filled == 3 * order_lots + part && engine.resting_lots() == 0 && !engine.cancel(resting[3]);
  }
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// ---------------------------------------------------------------------------
// Directed tests of mistakes that a random stream is unlikely to make. Each
// runs on all three engines (classic, rt16, rt32) wherever the mistake could
// be made in any of them.

// A policy with its price ladder and pools set, so that one test can build the
// same small book on every engine.
template <class Base, u32 Levels, std::size_t Nodes, std::size_t Tickets>
struct SizedPolicy : Base {
  static constexpr u32 levels_per_book = Levels;
  static constexpr std::size_t node_capacity = Nodes;
  static constexpr std::size_t max_live_orders = Tickets;
};
template <u32 Levels, std::size_t Nodes, std::size_t Tickets>
struct EnginesOf {
  using classic = lob::classic_engine<
      SizedPolicy<lob::classic_default_policy, Levels, Nodes, Tickets>>;
  using rt16 = lob::rt_engine<
      SizedPolicy<lob::rt16_default_policy, Levels, Nodes, Tickets>>;
  using rt32 = lob::rt32_engine<
      SizedPolicy<lob::rt32_default_policy, Levels, Nodes, Tickets>>;
};

// Prints what a check was about when it fails, and passes the verdict on.
bool require(bool condition, const char* what) {
  if (!condition) {
    std::printf("  FAIL: %s\n", what);
  }
  return condition;
}

// The three kinds of request, for a block.
lob::request add_request(u32 instrument, lob::side order_side, u32 price,
                         u32 qty, u32 owner,
                         lob::time_in_force tif = lob::time_in_force::rest) {
  lob::request request{};
  request.type = static_cast<std::uint8_t>(lob::request_type::add);
  request.instrument = instrument;
  request.side = static_cast<std::uint8_t>(order_side);
  request.price = price;
  request.qty = qty;
  request.owner = owner;
  request.tif = static_cast<std::uint8_t>(tif);
  return request;
}
lob::request cancel_request(u64 handle_value, u32 instrument_hint = 0,
                            lob::side side_hint = lob::side::buy) {
  lob::request request{};
  request.type = static_cast<std::uint8_t>(lob::request_type::cancel);
  request.handle = handle_value;
  request.instrument = instrument_hint;
  request.side = static_cast<std::uint8_t>(side_hint);
  return request;
}
lob::request amend_request(u64 handle_value, u32 instrument_hint,
                           lob::side side_hint, u32 price, u32 qty) {
  lob::request request{};
  request.type = static_cast<std::uint8_t>(lob::request_type::amend);
  request.handle = handle_value;
  request.instrument = instrument_hint;
  request.side = static_cast<std::uint8_t>(side_hint);
  request.price = price;
  request.qty = qty;
  return request;
}

template <class E>
Res as_res(const typename E::result& outcome) {
  return Res{outcome.resting.value(), outcome.filled, outcome.remaining,
             outcome.rejected, outcome.stale};
}

// A fill, or the end of a request, as the caller of process() sees them.
struct Event {
  bool is_fill = false;
  Fill fill{};
  std::size_t request_index = 0;  // a completion: which request
  Res result{};                   // a completion: what it returned
  u64 lots_in_book = 0;           // a completion: lots resting when it came
  bool operator==(const Event&) const = default;
};

// Applies a block with process() and returns every fill and completion in the
// order they came. A completion carries the lots resting at that moment.
// `Block` is anything process() takes.
template <class E, class Block>
std::vector<Event> run_block(E& engine, const Block& block) {
  std::vector<Event> events;
  engine.process(
      block,
      [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
        events.push_back(Event{true, Fill{ticket, owner, qty, price, leaves}});
      },
      [&](std::size_t request_index, const typename E::result& outcome) {
        events.push_back(Event{false, Fill{}, request_index, as_res<E>(outcome),
                               engine.resting_lots()});
      });
  return events;
}

// The same requests as direct add, cancel and amend calls, one at a time, in
// the same form: what each call filled, then its completion.
template <class E>
std::vector<Event> run_one_at_a_time(E& engine,
                                     const std::vector<lob::request>& block) {
  std::vector<Event> events;
  const auto record = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
    events.push_back(Event{true, Fill{ticket, owner, qty, price, leaves}});
  };
  for (std::size_t request_index = 0; request_index < block.size(); ++request_index) {
    const lob::request& request = block[request_index];
    typename E::result outcome{};
    switch (static_cast<lob::request_type>(request.type)) {
      case lob::request_type::add:
        outcome = engine.add(request.instrument,
                             static_cast<typename E::side>(request.side),
                             request.price, request.qty, request.owner, record,
                             static_cast<typename E::time_in_force>(request.tif));
        break;
      case lob::request_type::cancel:
        outcome = typename E::result{typename E::handle{}, 0, 0, false,
                                     !engine.cancel(typename E::handle{request.handle})};
        break;
      case lob::request_type::amend:
        outcome = engine.amend(typename E::handle{request.handle}, request.price,
                               request.qty, record);
        break;
    }
    events.push_back(Event{false, Fill{}, request_index, as_res<E>(outcome),
                           engine.resting_lots()});
  }
  return events;
}

// A request in a block sees what the requests before it did. With room for
// one order in the book, a block cancels it, adds another that takes its
// place, then trades against that one. Every request must succeed, and the
// outcome must equal the same requests made one call at a time. The mistake:
// deciding at the start of the block that no new order can be placed (the book
// is full then), and so refusing the add that comes after the cancel.
template <class E>
bool block_sees_room_freed_earlier(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  E blocked(1);
  E single(1);
  const auto resting = blocked.add(0, E::side::sell, 100, 5, 1, no_fill).resting;
  const auto resting_single = single.add(0, E::side::sell, 100, 5, 1, no_fill).resting;
  ok &= require(resting != typename E::handle{} && resting == resting_single,
                "the first order rests");
  const std::vector<lob::request> block{
      cancel_request(resting.value(), 0, lob::side::sell),
      add_request(0, lob::side::sell, 101, 7, 2),
      add_request(0, lob::side::buy, 101, 2, 3)};
  const std::vector<Event> events = run_block(blocked, block);
  ok &= require(events == run_one_at_a_time(single, block),
                "the block gives what the same calls one at a time give");
  ok &= require(events.size() == 4, "three completions and one fill");
  if (events.size() == 4) {
    ok &= require(!events[0].is_fill && events[0].request_index == 0 &&
                      !events[0].result.stale && events[0].lots_in_book == 0,
                  "the cancel succeeds and leaves nothing resting");
    const Res& placed = events[1].result;
    ok &= require(!events[1].is_fill && events[1].request_index == 1 &&
                      !placed.rejected && !placed.stale && placed.handle != 0 &&
                      placed.filled == 0 && placed.remaining == 7 &&
                      events[1].lots_in_book == 7,
                  "the add after the cancel is not refused, and rests 7 lots");
    ok &= require(events[2].is_fill &&
                      events[2].fill ==
                          Fill{ticket_of(placed.handle), 2, 2, 101, 5},
                  "the buy trades 2 lots against the new order, leaving 5");
    ok &= require(!events[3].is_fill && events[3].request_index == 2 &&
                      events[3].result.filled == 2 &&
                      events[3].result.remaining == 0 &&
                      events[3].lots_in_book == 5,
                  "the buy completes with 5 lots resting");
  }
  ok &= require(blocked.level_total(0, E::side::sell, 101) == 5 &&
                    blocked.level_total(0, E::side::sell, 100) == 0,
                "the book holds the new order's 5 lots at 101");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// One resting order of 3,000,000,000 lots (more than 2^31, so a signed 32-bit
// compare sees a negative number) is traded by a taker of 4 lots, and a taker
// of 3,000,000,000 trades against small orders. Only the lots asked for may
// change hands. The mistake: comparing the taker's lots with the resting order's
// as signed integers, so that the 3,000,000,000-lot order looks smaller than 4
// lots and the whole of it is reported filled.
template <class E>
bool orders_above_2_pow_31_trade_exactly(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  constexpr u32 huge = 3'000'000'000U;
  {
    E engine(1);
    const auto big = engine.add(0, E::side::sell, 100, huge, 1, no_fill).resting;
    const auto small = engine.add(0, E::side::sell, 100, 7, 2, no_fill).resting;
    std::vector<Fill> fills;
    const auto record = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
      fills.push_back(Fill{ticket, owner, qty, price, leaves});
    };
    const auto taker = engine.add(0, E::side::buy, 100, 4, 3, record);
    ok &= require(fills == std::vector<Fill>{{static_cast<u32>(big.value()), 1, 4, 100,
                                              huge - 4}},
                  "one fill: 4 lots of the big order, which keeps 2,999,999,996");
    ok &= require(taker.filled == 4 && taker.remaining == 0 && !taker.rejected,
                  "the taker's 4 lots all traded");
    ok &= require(engine.level_total(0, E::side::sell, 100) == huge + 7 - 4 &&
                      engine.resting_lots() == u64{huge} + 7 - 4,
                  "the level holds 3,000,000,003 lots");
    ok &= require(engine.cancel(big), "the big order is still live under its handle");
    ok &= require(engine.level_total(0, E::side::sell, 100) == 7 &&
                      engine.resting_lots() == 7 && engine.cancel(small),
                  "cancelling the big order leaves the small one's 7 lots");
  }
  {
    E engine(1);
    engine.add(0, E::side::sell, 100, 4, 1, no_fill);
    engine.add(0, E::side::sell, 101, 5, 2, no_fill);
    std::vector<Fill> fills;
    const auto record = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
      fills.push_back(Fill{ticket, owner, qty, price, leaves});
    };
    const auto taker = engine.add(0, E::side::buy, 101, huge, 3, record,
                                  E::time_in_force::immediate_or_cancel);
    ok &= require(fills.size() == 2 && fills[0].qty == 4 && fills[0].price == 100 &&
                      fills[0].leaves == 0 && fills[1].qty == 5 &&
                      fills[1].price == 101 && fills[1].leaves == 0,
                  "a taker of 3,000,000,000 trades 4 and 5 lots");
    ok &= require(taker.filled == 9 && taker.remaining == huge - 9 &&
                      engine.resting_lots() == 0,
                  "9 lots traded, the rest of the taker dropped");
  }
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// Each completion arrives right after its own request, before the next
// request's fills, with the book as that request left it. The block's two
// immediate-or-cancel buys trade against the same order, so a consumer that
// got the first completion late would pair it with the second buy's fills.
// All events go into one list, so the order between fills and completions is
// what is checked. The mistake: holding completions back until the end of the
// block.
template <class E>
bool completions_come_between_requests(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  E engine(1);
  const u32 ticket_a = static_cast<u32>(engine.add(0, E::side::sell, 100, 3, 11, no_fill).resting.value());
  const u32 ticket_b = static_cast<u32>(engine.add(0, E::side::sell, 101, 4, 12, no_fill).resting.value());
  const std::vector<lob::request> block{
      add_request(0, lob::side::buy, 100, 2, 21, lob::time_in_force::immediate_or_cancel),
      add_request(0, lob::side::buy, 101, 3, 22, lob::time_in_force::immediate_or_cancel)};
  const std::vector<Event> expected{
      Event{true, Fill{ticket_a, 11, 2, 100, 1}},
      Event{false, Fill{}, 0, Res{0, 2, 0, false, false}, 5},
      Event{true, Fill{ticket_a, 11, 1, 100, 0}},
      Event{true, Fill{ticket_b, 12, 2, 101, 2}},
      Event{false, Fill{}, 1, Res{0, 3, 0, false, false}, 2}};
  ok &= require(run_block(engine, block) == expected,
                "fill, completion 0 (5 lots resting), two fills, completion 1 (2 lots resting)");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A live order is found by its handle alone: the instrument and side a block's
// amend or cancel carries are only hints for the look-ahead, and may be wrong.
// Here an amend names instrument 0 and the buy side for an order that sells on
// instrument 1; it must move that order, with its handle unchanged. The
// mistake: taking a mismatch between the hint and the order for a stale handle.
template <class E>
bool wrong_hints_do_not_stale_a_live_order(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  E engine(2);
  const auto moved = engine.add(1, E::side::sell, 101, 5, 1, no_fill).resting;
  const auto bystander = engine.add(0, E::side::sell, 101, 3, 2, no_fill).resting;
  const std::vector<Event> amended = run_block(
      engine, std::vector<lob::request>{
                  amend_request(moved.value(), 0, lob::side::buy, 100, 4)});
  ok &= require(amended.size() == 1 && !amended[0].is_fill &&
                    amended[0].result == Res{moved.value(), 0, 4, false, false},
                "the amend finds its order: no fill, not stale, not rejected, same handle");
  ok &= require(engine.level_total(1, E::side::sell, 100) == 4 &&
                    engine.level_total(1, E::side::sell, 101) == 0 &&
                    engine.level_total(0, E::side::sell, 101) == 3,
                "instrument 1 now offers 4 lots at 100; instrument 0 is untouched");
  std::vector<Fill> fills;
  const auto record = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
    fills.push_back(Fill{ticket, owner, qty, price, leaves});
  };
  engine.add(1, E::side::buy, 100, 2, 3, record);
  ok &= require(fills == std::vector<Fill>{{static_cast<u32>(moved.value()), 1, 2, 100, 2}},
                "a buy of 2 at 100 on instrument 1 trades against the moved order");
  // A cancel with wrong hints is found too, and so is a second amend.
  const std::vector<Event> second = run_block(
      engine, std::vector<lob::request>{
                  amend_request(bystander.value(), 1, lob::side::buy, 102, 2),
                  cancel_request(moved.value(), 0, lob::side::buy)});
  ok &= require(second.size() == 2 && second[0].result.handle == bystander.value() &&
                    !second[0].result.stale && !second[0].result.rejected &&
                    !second[1].result.stale,
                "a later amend and a cancel with wrong hints find their orders");
  ok &= require(engine.level_total(0, E::side::sell, 102) == 2 &&
                    engine.resting_lots() == 2,
                "only the amended bystander's 2 lots are left");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A handle's ticket is 32 bits, and a block gives it back whole. With 65,537
// tickets in use the new order's ticket is 65,536, which a 16-bit copy would
// turn into ticket 0, another live order. Check what the block returns
// against what a trade and a cancel then do with it: the order must be the
// one that trades, and cancelling by the returned handle must empty its level
// and leave the other 65,536 orders alone.
template <class E>
bool tickets_above_65535_come_back_whole(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  constexpr u32 resting_orders = 65536;
  bool ok = true;
  E engine(1);
  for (u32 owner = 0; owner < resting_orders; ++owner) {
    engine.add(0, E::side::sell, 101, 1, owner, no_fill);
  }
  const std::vector<Event> placed = run_block(
      engine, std::vector<lob::request>{add_request(0, lob::side::sell, 100, 3, 7)});
  ok &= require(placed.size() == 1 && !placed[0].result.rejected &&
                    placed[0].result.handle != 0,
                "the add in the block rests");
  const typename E::handle returned{placed.empty() ? 0 : placed[0].result.handle};
  ok &= require(generation_of(returned.value()) == 1 &&
                    ticket_of(returned.value()) == resting_orders,
                "a new ticket: number 65,536, first generation");
  std::vector<Fill> fills;
  const auto record = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
    fills.push_back(Fill{ticket, owner, qty, price, leaves});
  };
  engine.add(0, E::side::buy, 100, 2, 8, record);
  ok &= require(fills == std::vector<Fill>{{resting_orders, 7, 2, 100, 1}},
                "a buy of 2 trades against ticket 65,536, which keeps 1 lot");
  ok &= require(engine.cancel(returned), "the returned handle cancels its order");
  ok &= require(engine.level_total(0, E::side::sell, 100) == 0 &&
                    engine.level_total(0, E::side::sell, 101) == resting_orders &&
                    engine.resting_lots() == resting_orders,
                "level 100 is empty and level 101 still holds 65,536 lots");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// Fills are priced from the book's price ladder, which converts a price to a
// position and back. Prices above 65,535 must come back as themselves, on both
// sides of the book, and the order of the ladder must still be the order of
// the prices: with 140,000 levels, a sell at 65,536 sits at position 65,536 and
// a buy at 65,535 at position 74,464. The mistake: a 16-bit result in the
// conversion, turning tick 65,536 into 0 so that it trades first, at tick 0.
template <class E>
bool prices_above_65535_trade_at_their_own_price(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  const auto trade = [](E& engine, typename E::side taker_side, u32 price, u32 qty,
                        std::vector<Fill>& fills) {
    return engine.add(0, taker_side, price, qty, 9,
                      [&](u32 ticket, u32 owner, u32 trade_qty, u32 trade_price, u32 leaves) {
                        fills.push_back(Fill{ticket, owner, trade_qty, trade_price, leaves});
                      });
  };
  {  // Asks at 65,536 and 65,535: the lower trades first.
    E engine(1);
    const auto far = engine.add(0, E::side::sell, 65536, 3, 1, no_fill).resting;
    const auto near = engine.add(0, E::side::sell, 65535, 4, 2, no_fill).resting;
    std::vector<Fill> fills;
    const auto taker = trade(engine, E::side::buy, 65536, 5, fills);
    ok &= require(fills == std::vector<Fill>{{static_cast<u32>(near.value()), 2, 4, 65535, 0},
                                             {static_cast<u32>(far.value()), 1, 1, 65536, 2}},
                  "a buy of 5 trades 4 at 65,535 then 1 at 65,536");
    ok &= require(taker.filled == 5 && taker.remaining == 0, "the buy is filled in full");
    ok &= require(engine.level_total(0, E::side::sell, 65536) == 2 &&
                      engine.level_total(0, E::side::sell, 65535) == 0,
                  "2 lots are left at 65,536");
  }
  {  // Bids at 65,536 and 65,535: the higher trades first.
    E engine(1);
    const auto high = engine.add(0, E::side::buy, 65536, 3, 1, no_fill).resting;
    const auto low = engine.add(0, E::side::buy, 65535, 4, 2, no_fill).resting;
    std::vector<Fill> fills;
    const auto taker = trade(engine, E::side::sell, 65536, 4, fills);
    ok &= require(fills == std::vector<Fill>{{static_cast<u32>(high.value()), 1, 3, 65536, 0}},
                  "a sell of 4 with limit 65,536 trades only the 3 lots at 65,536");
    ok &= require(taker.filled == 3 && taker.remaining == 1 &&
                      taker.resting != typename E::handle{},
                  "its last lot rests");
    ok &= require(engine.level_total(0, E::side::sell, 65536) == 1 &&
                      engine.level_total(0, E::side::buy, 65535) == 4 &&
                      engine.level_total(0, E::side::buy, 65536) == 0,
                  "an ask for 1 lot at 65,536 and the bid for 4 at 65,535");
    fills.clear();
    trade(engine, E::side::buy, 65536, 1, fills);
    ok &= require(fills.size() == 1 && fills[0].price == 65536 && fills[0].qty == 1,
                  "a buy of 1 at 65,536 trades the new ask at 65,536");
    (void)low;
  }
  {  // The last tick of the book, and the first.
    E engine(1);
    engine.add(0, E::side::sell, 139999, 3, 1, no_fill);
    engine.add(0, E::side::buy, 0, 3, 2, no_fill);
    std::vector<Fill> fills;
    trade(engine, E::side::buy, 139999, 1, fills);
    trade(engine, E::side::sell, 0, 1, fills);
    ok &= require(fills.size() == 2 && fills[0].price == 139999 &&
                      fills[1].price == 0,
                  "the ends of the book trade at their own prices");
  }
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// Two resting orders from one owner stay two orders: each has its own handle
// and its own place in the queue. The owner is an account, not an order. Here
// A and B belong to account 7, C to account 9, all at one price, and A is
// grown, which sends it to the back of the queue behind C. The mistake:
// merging a new order into the last one at its level when both have the same
// owner, which would lose B's handle and A's place in the queue.
template <class E>
bool same_owner_orders_stay_separate(const char* name) {
  const auto no_fill = [](u32, u32, u32, u32, u32) {};
  bool ok = true;
  E engine(1);
  const auto order_a = engine.add(0, E::side::sell, 100, 3, 7, no_fill).resting;
  const auto order_b = engine.add(0, E::side::sell, 100, 4, 7, no_fill).resting;
  const auto order_c = engine.add(0, E::side::sell, 100, 5, 9, no_fill).resting;
  ok &= require(order_a != typename E::handle{} && order_b != typename E::handle{} &&
                    order_c != typename E::handle{} && order_a != order_b &&
                    order_b != order_c && order_a != order_c,
                "three orders, three different handles");
  const auto grown = engine.amend(order_a, 100, 6, no_fill);
  ok &= require(grown.resting == order_a && grown.filled == 0 && !grown.rejected &&
                    !grown.stale,
                "growing A keeps its handle");
  ok &= require(engine.level_total(0, E::side::sell, 100) == 15, "15 lots rest at 100");
  std::vector<Fill> fills;
  engine.add(0, E::side::buy, 100, 6, 8,
             [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
               fills.push_back(Fill{ticket, owner, qty, price, leaves});
             });
  ok &= require(fills == std::vector<Fill>{{static_cast<u32>(order_b.value()), 7, 4, 100, 0},
                                           {static_cast<u32>(order_c.value()), 9, 2, 100, 3}},
                "a buy of 6 trades B (4 lots) then C (2 lots, 3 left): A went to the back");
  ok &= require(engine.cancel(order_a) && engine.level_total(0, E::side::sell, 100) == 3,
                "cancelling A removes its 6 lots and leaves C's 3");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A block need not be laid out as a packed array: Aeron frames put each request
// behind a header, and the distance between requests is the caller's. Three
// requests at three different distances must give what a packed block of the
// same requests gives, completion by completion; the iterator must walk the
// same distance in steps, differences and indexing. The mistake: stepping a fixed
// 64 bytes whatever the stride that was passed in.
template <class E>
bool strided_blocks_follow_their_stride(const char* name) {
  bool ok = true;
  const std::vector<lob::request> requests{
      add_request(0, lob::side::sell, 100, 3, 1),
      add_request(0, lob::side::sell, 101, 4, 2),
      add_request(0, lob::side::buy, 101, 5, 3)};
  E packed_engine(1);
  const std::vector<Event> expected =
      run_block(packed_engine, std::span<const lob::request>(requests));
  E single_engine(1);
  ok &= require(expected == run_one_at_a_time(single_engine, requests),
                "a packed block gives what calls one at a time give");
  ok &= require(expected.size() == 5 && expected[0].result.remaining == 3 &&
                    expected[3].fill == Fill{expected[3].fill.ticket, 2, 2, 101, 2} &&
                    expected[4].result.filled == 5,
                "the requests do what they should: the buy trades 3 at 100 and 2 at 101");
  for (const std::size_t stride : {std::size_t{40}, std::size_t{96}, std::size_t{200}}) {
    // The requests are 8-aligned, stride bytes apart; the bytes between them
    // are filled with garbage that would be a different request.
    std::vector<u64> storage((stride * requests.size() + 7) / 8 + 8, 0x0101010101010101ULL);
    std::byte* const first = reinterpret_cast<std::byte*>(storage.data());
    for (std::size_t index = 0; index < requests.size(); ++index) {
      std::memcpy(first + index * stride, &requests[index], sizeof(lob::request));
    }
    const lob::strided_requests view(first, stride, requests.size());
    ok &= require(view.size() == 3 && view.end() - view.begin() == 3 &&
                      (view.begin() + 2)->price == 101 && view.begin()[1].price == 101 &&
                      view.begin()->price == 100 &&
                      reinterpret_cast<const std::byte*>(&*(view.begin() + 2)) ==
                          first + 2 * stride &&
                      view.begin() + 3 == view.end(),
                  "the iterator steps by the stride");
    E engine(1);
    const std::vector<Event> events = run_block(engine, view);
    ok &= require(events == expected, "a strided block gives what the packed block gives");
    ok &= require(engine.level_total(0, E::side::sell, 101) == 2 &&
                      engine.level_total(0, E::side::sell, 100) == 0,
                  "2 lots are left at 101");
  }
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A marketable resting order with no usable ticket is refused before it
// matches: no fills, nothing changed. With 1-bit generations every ticket
// serves one order, so after two cancels the free list holds only retired
// tickets and no fresh one is left. The match would have freed tickets, but
// they are retired too, so a reject after the match would have followed fills.
struct AtomicRt : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 4;
  static constexpr std::uint32_t generation_bits = 1;
};
struct AtomicRt32 : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 4;
  static constexpr std::uint32_t generation_bits = 1;
};
struct AtomicCl : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 4;
  static constexpr std::uint32_t generation_bits = 1;
};
template <class E>
bool atomic_reject(const char* name) {
  E e(1);
  u32 fills = 0;
  auto count = [&](u32, u32, u32, u32, u32) { ++fills; };
  auto nf = [](u32, u32, u32, u32, u32) {};
  const auto a = e.add(0, E::side::sell, 50, 3, 1, nf).resting;
  const auto b = e.add(0, E::side::sell, 51, 2, 2, nf).resting;
  const auto c = e.add(0, E::side::sell, 52, 1, 3, nf).resting;
  const auto d = e.add(0, E::side::sell, 53, 1, 4, nf).resting;
  bool ok = e.cancel(c) && e.cancel(d);
  // Fresh tickets are used up and both free ones are retired.
  const auto full = e.add(0, E::side::sell, 54, 1, 5, nf);
  ok &= full.rejected && full.filled == 0;
  const u64 lots = e.resting_lots();
  const u64 l50 = e.level_total(0, E::side::sell, 50);
  const u64 l51 = e.level_total(0, E::side::sell, 51);
  const auto r = e.add(0, E::side::buy, 60, 100, 6, count);
  ok &= r.rejected && r.filled == 0 && r.remaining == 100 &&
        r.resting == typename E::handle{} && !r.stale && fills == 0;
  ok &= e.resting_lots() == lots && lots == 5;
  ok &= e.level_total(0, E::side::sell, 50) == l50 && l50 == 3;
  ok &= e.level_total(0, E::side::sell, 51) == l51 && l51 == 2;
  ok &= e.level_total(0, E::side::buy, 60) == 0;
  // Same state, but the order is exactly the first order's 3 lots. It fills
  // that order whole and has nothing left to rest, so it needs no ticket: it
  // is not refused, and nothing is left resting at 60.
  const auto exact = e.add(0, E::side::buy, 60, 3, 8, count);
  ok &= !exact.rejected && exact.filled == 3 && exact.remaining == 0 &&
        exact.resting == typename E::handle{} && !exact.stale && fills == 1;
  ok &= e.level_total(0, E::side::sell, 50) == 0 &&
        e.level_total(0, E::side::buy, 60) == 0 && e.resting_lots() == 2;
  ok &= !e.cancel(a);  // a filled in full: stale
  // The first order is now b (2 lots, retired ticket, still no usable
  // ticket). One lot more than b is refused; one lot fewer fits inside it.
  const auto over = e.add(0, E::side::buy, 60, 3, 9, count);
  ok &= over.rejected && over.filled == 0 && over.remaining == 3 &&
        fills == 1 && e.resting_lots() == 2;
  const auto inside = e.add(0, E::side::buy, 60, 1, 10, count);
  ok &= !inside.rejected && inside.filled == 1 && inside.remaining == 0 &&
        inside.resting == typename E::handle{} && fills == 2;
  ok &= e.level_total(0, E::side::sell, 51) == 1;
  const auto ioc = e.add(0, E::side::buy, 60, 100, 7, count,
                         E::time_in_force::immediate_or_cancel);
  ok &= !ioc.rejected && ioc.filled == 1 && ioc.remaining == 99 &&
        ioc.resting == typename E::handle{} && fills == 3;
  ok &= e.resting_lots() == 0 && !e.cancel(b);  // b filled in full: stale
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// A full ticket table (every ticket live) does not refuse a marketable
// resting order: its match releases tickets and the remainder takes one.
struct FullRt : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 3;
};
struct FullRt32 : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 3;
};
struct FullCl : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 3;
};
template <class E>
bool full_table_accepts(const char* name) {
  E e(1);
  u32 fills = 0;
  auto count = [&](u32, u32, u32, u32, u32) { ++fills; };
  auto nf = [](u32, u32, u32, u32, u32) {};
  e.add(0, E::side::sell, 50, 3, 1, nf);
  e.add(0, E::side::sell, 51, 2, 2, nf);
  e.add(0, E::side::sell, 52, 1, 3, nf);
  const auto full = e.add(0, E::side::sell, 53, 1, 4, nf);
  bool ok = full.rejected;  // all three tickets are live
  const auto r = e.add(0, E::side::buy, 55, 7, 5, count);
  ok &= !r.rejected && r.filled == 6 && r.remaining == 1 && fills == 3 &&
        r.resting != typename E::handle{};
  ok &= e.level_total(0, E::side::buy, 55) == 1 && e.cancel(r.resting);
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// ---- What the callbacks are handed, and what the headers promise about it.

// The view over a buffer that ends right after its last record. Two 32-byte
// requests 64 bytes apart fit in 96 bytes; the old iterator formed a pointer
// at byte 128 for end(). Here the iterator counts records, so the loop below
// never leaves the 96 bytes, and the compiler can check it (constant
// evaluation rejects a pointer beyond one past the end).
constexpr bool strided_view_ends_with_the_last_record() {
  std::array<std::byte, 96> buffer{};
  const lob::strided_requests view(buffer.data(), 64, 2);
  const auto first = view.begin();
  const auto last = view.end();
  bool ok = view.size() == 2 && last - first == 2 && first - last == -2;
  auto forward = first;
  ++forward;
  ok = ok && forward - first == 1 && forward != last;
  ++forward;
  ok = ok && forward == last && first < last && last > first;
  auto backward = last;
  --backward;
  ok = ok && backward - first == 1 && (backward + 1) == last;
  backward -= 1;
  ok = ok && backward == first && (first + 2) == last && (2 + first) == last &&
       (last - 2) == first;
  const lob::strided_requests::iterator unset;
  ok = ok && unset == lob::strided_requests::iterator{} &&
       lob::strided_requests().begin() == lob::strided_requests().end() &&
       std::ranges::distance(view) == 2;
  return ok;
}
static_assert(strided_view_ends_with_the_last_record());
static_assert(std::random_access_iterator<lob::strided_requests::iterator>);

// A view of one record, and of none. The stride is still a real one, so the
// single record is not skipped (begin() != end()) and distances are 1 and 0.
constexpr bool strided_view_of_one_record_and_of_none() {
  std::array<std::byte, 32> buffer{};
  const lob::strided_requests single(buffer.data(), 64, 1);
  bool ok = single.size() == 1 && single.begin() != single.end() &&
            single.end() - single.begin() == 1 &&
            single.begin() - single.end() == -1 &&
            single.begin() + 1 == single.end() &&
            single.end() - 1 == single.begin() &&
            std::ranges::distance(single) == 1;
  const lob::strided_requests empty(buffer.data(), 64, 0);
  ok = ok && empty.size() == 0 && empty.begin() == empty.end() &&
       empty.end() - empty.begin() == 0 && std::ranges::distance(empty) == 0 &&
       empty.empty();
  const lob::strided_requests unset;
  ok = ok && unset.size() == 0 && unset.begin() == unset.end() &&
       unset.end() - unset.begin() == 0;
  return ok;
}
static_assert(strided_view_of_one_record_and_of_none());

// The one-record view read for real, from exactly 32 bytes.
bool strided_view_reads_a_single_record() {
  alignas(8) std::byte buffer[32] = {};
  lob::request only_request = add_request(0, lob::side::sell, 100, 3, 1);
  std::memcpy(buffer, &only_request, sizeof(lob::request));
  const lob::strided_requests view(buffer, 64, 1);
  u32 price_sum = 0;
  std::size_t visited = 0;
  for (const lob::request& request : view) {
    price_sum += request.price;
    ++visited;
  }
  const lob::strided_requests empty(buffer, 64, 0);
  std::size_t visited_when_empty = 0;
  for ([[maybe_unused]] const lob::request& request : empty)
    ++visited_when_empty;
  const bool ok = view.begin()->price == 100 && view.begin()[0].price == 100 &&
                  (view.end() - 1)->price == 100 && price_sum == 100 &&
                  visited == 1 && visited_when_empty == 0;
  std::printf("%-26s %s\n", "strided view, 1 and 0", ok ? "OK" : "FAILED");
  return ok;
}

// The same view read for real, from a buffer of exactly 96 bytes.
bool strided_view_reads_a_buffer_that_ends_after_the_last_record() {
  alignas(8) std::byte buffer[96] = {};
  lob::request first_request = add_request(0, lob::side::sell, 100, 3, 1);
  lob::request second_request = add_request(0, lob::side::buy, 101, 4, 2);
  std::memcpy(buffer, &first_request, sizeof(lob::request));
  std::memcpy(buffer + 64, &second_request, sizeof(lob::request));
  const lob::strided_requests view(buffer, 64, 2);
  bool ok = view.begin()->price == 100 && view.begin()[1].price == 101 &&
            (view.end() - 1)->price == 101 && (view.end() - 2)->price == 100;
  u32 forward_sum = 0;
  for (auto it = view.begin(); it != view.end(); ++it) forward_sum += it->price;
  u32 backward_sum = 0;
  for (auto it = view.end(); it != view.begin();) backward_sum += (--it)->price;
  ok = ok && forward_sum == 201 && backward_sum == 201;
  std::printf("%-26s %s\n", "strided view at buffer end", ok ? "OK" : "FAILED");
  return ok;
}

// The huge-page resource must give the alignment asked for, or refuse with
// std::bad_alloc. mmap alone promises only a page.
bool huge_page_resource_honours_alignment() {
  bool ok = true;
  for (const std::size_t alignment :
       {std::size_t{64}, std::size_t{4096}, std::size_t{8192},
        std::size_t{1} << 22, std::size_t{1} << 26, std::size_t{1} << 30}) {
    void* memory = nullptr;
    try {
      memory = lob::huge_page_resource().allocate(4096, alignment);
    } catch (const std::bad_alloc&) {
      ok &= alignment > 4096;  // only an over-aligned request may be refused
      continue;
    }
    ok &= reinterpret_cast<std::uintptr_t>(memory) % alignment == 0;
    lob::huge_page_resource().deallocate(memory, 4096, alignment);
  }
  std::printf("%-26s %s\n", "huge page alignment", ok ? "OK" : "FAILED");
  return ok;
}

// Fills the block with a pattern that differs between neighbouring bytes, then
// reads it all back.
bool holds_what_is_written(void* memory, std::size_t bytes) {
  const std::span block(static_cast<unsigned char*>(memory), bytes);
  const auto pattern = [](std::size_t at) {
    return static_cast<unsigned char>(at * 31 + 7);
  };
  for (std::size_t at = 0; at < block.size(); ++at) block[at] = pattern(at);
  bool ok = true;
  for (std::size_t at = 0; at < block.size(); ++at) ok &= block[at] == pattern(at);
  return ok;
}

// HugetlbPages of this process, in kB, before a block is allocated, while it is
// held and written, and after it is freed.
struct hugetlb_readings {
  std::uint64_t before, held, after;
};

// The block came from the reserved pool, all of it, and went back.
constexpr bool came_from_the_pool(hugetlb_readings kb,
                                  std::uint64_t block_kb) {
  return kb.held == kb.before + block_kb && kb.after == kb.before;
}
constexpr bool left_the_pool_alone(hugetlb_readings kb) {
  return kb.held == kb.before && kb.after == kb.before;
}
// A machine with no pool cannot produce the good readings, so the two rules are
// checked here on made-up ones.
static_assert(came_from_the_pool({0, 2048, 0}, 2048));
static_assert(!came_from_the_pool({0, 0, 0}, 2048));        // never taken
static_assert(!came_from_the_pool({0, 2048, 2048}, 2048));  // never given back
static_assert(!came_from_the_pool({0, 2048, 0}, 4096));     // only partly taken
static_assert(left_the_pool_alone({2048, 2048, 2048}));
static_assert(!left_the_pool_alone({0, 2048, 0}));

// Whether the pool of 2 MiB pages, if that is the default size, has `bytes`
// that are neither in use nor promised to a mapping.
bool pool_has_room(std::size_t bytes) {
  const auto meminfo = [](const char* key) {
    return proc_field("/proc/meminfo", key);
  };
  return meminfo("Hugepagesize:") == lob::detail::huge_page_size / 1024 &&
         meminfo("HugePages_Free:") - meminfo("HugePages_Rsvd:") >=
             bytes / lob::detail::huge_page_size;
}

bool is_unmapped(const std::byte* page) {
  return msync(const_cast<std::byte*>(page), 4096, MS_ASYNC) != 0 &&
         errno == ENOMEM;
}

// Writes and frees one block. Its whole rounded mapping must be gone
// afterwards, and if the pool had room for it, it must have come from there.
bool block_is_usable_and_released(std::size_t bytes, bool pool_had_room) {
  std::pmr::memory_resource& resource = lob::huge_page_resource();
  const std::size_t mapped = lob::detail::rounded_to_huge_pages(bytes);
  hugetlb_readings kb{};
  kb.before = reserved_huge_kb();
  void* memory = resource.allocate(bytes, 64);
  bool ok = holds_what_is_written(memory, bytes);
  kb.held = reserved_huge_kb();
  resource.deallocate(memory, bytes, 64);
  ok &= is_unmapped(static_cast<std::byte*>(memory) + mapped - 4096);
  kb.after = reserved_huge_kb();
  if (pool_had_room) ok &= came_from_the_pool(kb, mapped / 1024);
  return ok;
}

// A block bigger than the pool can ever be must be served without it. The
// kernel may refuse anything so big outright (std::bad_alloc); that passes too,
// as the pool did not serve it either.
bool larger_than_the_pool_leaves_it_alone() {
  std::pmr::memory_resource& resource = lob::huge_page_resource();
  const std::size_t most_pool_pages =
      proc_field("/proc/meminfo", "HugePages_Total:") +
      proc_field("/proc/sys/vm/nr_overcommit_hugepages", "");
  const std::size_t too_big =
      (most_pool_pages + 1) * lob::detail::huge_page_size;
  hugetlb_readings kb{};
  kb.before = reserved_huge_kb();
  unsigned char* memory = nullptr;
  try {
    memory = static_cast<unsigned char*>(resource.allocate(too_big, 64));
  } catch (const std::bad_alloc&) {
    return true;
  }
  memory[0] = 1;  // only its ends are touched
  memory[too_big - 1] = 2;
  bool ok = memory[0] == 1 && memory[too_big - 1] == 2;
  kb.held = reserved_huge_kb();
  resource.deallocate(memory, too_big, 64);
  kb.after = reserved_huge_kb();
  return ok && left_the_pool_alone(kb);
}

// Every byte asked for must be usable, around one huge page. Passes with no
// reserved pool, and says then that the reserved path was not tested.
bool huge_page_resource_gives_usable_memory() {
  constexpr std::size_t huge_page = lob::detail::huge_page_size;
  bool ok = true;
  int blocks = 0, blocks_from_pool = 0;
  for (const std::size_t bytes : {huge_page - 1, huge_page, huge_page + 1}) {
    const bool room = pool_has_room(lob::detail::rounded_to_huge_pages(bytes));
    ok &= block_is_usable_and_released(bytes, room);
    ++blocks;
    blocks_from_pool += room;
  }
  ok &= larger_than_the_pool_leaves_it_alone();
  std::printf("%-26s %s (reserved path %s: the pool had room for %d of %d blocks)\n",
              "huge page memory", ok ? "OK" : "FAILED",
              blocks_from_pool > 0 ? "exercised" : "NOT exercised",
              blocks_from_pool, blocks);
  return ok;
}

// ----- Where an engine's tables live: one allocation from the given resource.

// Hands out huge-page memory and records what was asked for and given back.
struct counting_resource final : std::pmr::memory_resource {
  struct block {
    void* memory = nullptr;
    std::size_t bytes = 0, align = 0;
    bool operator==(const block&) const = default;
  };
  std::size_t allocations = 0, deallocations = 0;
  block taken, returned;  // the last of each

 private:
  void* do_allocate(std::size_t bytes, std::size_t align) override {
    ++allocations;
    taken = {lob::huge_page_resource().allocate(bytes, align), bytes, align};
    return taken.memory;
  }
  void do_deallocate(void* memory, std::size_t bytes,
                     std::size_t align) override {
    ++deallocations;
    returned = {memory, bytes, align};
    lob::huge_page_resource().deallocate(memory, bytes, align);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};

// Adds, cancels, amends and matches on four instruments, one at a time and in a
// block, without allocating. Returns the lots traded.
template <class E>
u64 churn(E& engine) {
  constexpr u32 instruments = 4, steps = 4000, block_size = 16;
  std::array<typename E::handle, 256> kept{};
  std::array<lob::request, block_size> block{};
  u64 traded = 0;
  const auto fill = [&](u32, u32, u32 qty, u32, u32) { traded += qty; };
  for (u32 step = 0; step < steps; ++step) {
    const u32 instrument = step % instruments;
    const lob::side order_side = (step / instruments) % 2 == 0 ? lob::side::buy
                                                               : lob::side::sell;
    const u32 price = 60 + (step * 5) % 9;
    const u32 qty = 1 + step % 7;
    kept[step % kept.size()] =
        engine.add(instrument, order_side, price, qty, step, fill).resting;
    if (step % 3 == 0) {
      engine.cancel(kept[(step * 7) % kept.size()]);
    }
    if (step % 5 == 0) {
      engine.amend(kept[(step * 11) % kept.size()], price, qty + 1, fill);
    }
    block[step % block_size] =
        step % 2 == 0
            ? add_request(instrument, order_side, price, qty, step)
            : cancel_request(kept[(step * 13) % kept.size()].value(), instrument);
    if (step % block_size == block_size - 1) {
      engine.process(std::span<const lob::request>(block), fill,
                     [](std::size_t, const lob::result&) {});
    }
  }
  return traded;
}

// Has the ordinary heap been left alone since `before`? Builds that check
// contracts keep their records there, so only a release build can ask.
bool heap_untouched_since(std::size_t before, const char* what) {
  return lob::detail::contracts_enabled ||
         require(heap_allocations == before, what);
}

bool heap_counter_counts() {
  const std::size_t before = heap_allocations;
  ::operator delete(::operator new(8));
  return require(heap_allocations == before + 1, "operator new is counted");
}

// What an engine's tables should take, worked out here and not by the engine, so
// that a table built elsewhere and also left out of its total still shows.
template <class E>
std::size_t tables_expected_bytes(std::size_t instruments) {
  const auto rounded = [](std::size_t bytes) { return (bytes + 127) / 128 * 128; };
  const std::size_t books = 2 * instruments;
  std::size_t layer = (E::levels_per_book + 63) / 64, words = layer;
  std::size_t total = 0;
#ifndef LOB_LADDER_SEARCH_SCAN
  while (layer > 1) words += layer = (layer + 63) / 64;
  total += rounded(books * 4);  // best level of each book
#endif
  total += rounded(books * words * 8);                // bitmap
  total += rounded(E::max_live_orders * 8);           // tickets
  constexpr bool is_rt = requires { E::slots_per_node; };
  if constexpr (is_rt) {
    total += rounded(books * E::levels_per_book * (E::total_bits == 32 ? 32 : 16));  // levels
    total += rounded(E::node_capacity * 64);                                         // nodes
    total += rounded(E::node_capacity * E::slots_per_node * 8);                      // id rows
  } else {
    total += rounded(books * E::levels_per_book * 16);  // levels
    total += rounded(E::node_capacity * 32);            // orders
  }
  return total;
}

// The engine takes all its tables from `memory` in one allocation when built,
// asks it for nothing more, never touches the ordinary heap, and gives the one
// block back when destroyed.
template <class E>
bool tables_come_from_one_allocation(const char* name) {
  counting_resource memory;
  bool ok = heap_counter_counts();
  {
    const std::size_t heap_before = heap_allocations;
    E engine(4, memory);
    ok &= heap_untouched_since(heap_before, "building uses the ordinary heap");
    ok &= require(memory.allocations == 1 && memory.deallocations == 0,
                  "one allocation from the resource when built");
    ok &= require(engine.tables_fill_block() &&
                      memory.taken.bytes == engine.table_bytes(),
                  "the tables fill the one block exactly");
    ok &= require(engine.table_bytes() == tables_expected_bytes<E>(4),
                  "the block holds every table");
    const std::size_t heap_built = heap_allocations;
    ok &= require(churn(engine) > 0, "the traffic traded");
    ok &= heap_untouched_since(heap_built, "matching uses the ordinary heap");
    ok &= require(memory.allocations == 1 && memory.deallocations == 0,
                  "nothing more from the resource while matching");
  }
  ok &= require(memory.deallocations == 1 && memory.returned == memory.taken,
                "the one block is given back as it was taken");
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// Policy numbers the engine stores as 32 bits must fit 32 bits. A look-ahead
// of 2^32 + 4 would be stored as 4 and pass the "table > node" test on the
// original values. A value that fits stays accepted, whatever its type.
struct wide_lookahead_rt : lob::rt16_default_policy {
  static constexpr std::uint64_t lookahead_table = (std::uint64_t{1} << 32) + 4;
  static constexpr std::uint32_t lookahead_node = 4;
};
struct wide_levels_rt : lob::rt16_default_policy {
  static constexpr std::uint64_t levels_per_book = (std::uint64_t{1} << 32) + 128;
};
struct wide_merge_delay_rt : lob::rt16_default_policy {
  static constexpr std::uint64_t merge_delay = (std::uint64_t{1} << 32) + 2;
};
struct narrow_value_in_wide_type_rt : lob::rt16_default_policy {
  static constexpr std::uint64_t lookahead_table = 8;
};
struct wide_lookahead_classic : lob::classic_default_policy {
  static constexpr std::uint64_t lookahead_table = (std::uint64_t{1} << 32) + 4;
  static constexpr std::uint32_t lookahead_node = 4;
};
struct wide_levels_classic : lob::classic_default_policy {
  static constexpr std::uint64_t levels_per_book = (std::uint64_t{1} << 32) + 128;
};
struct narrow_value_in_wide_type_classic : lob::classic_default_policy {
  static constexpr std::uint64_t lookahead_table = 8;
};
static_assert(!lob::rt_policy<wide_lookahead_rt>);
static_assert(!lob::rt_policy<wide_levels_rt>);
static_assert(!lob::rt_policy<wide_merge_delay_rt>);
static_assert(lob::rt_policy<narrow_value_in_wide_type_rt>);
static_assert(!lob::classic_policy<wide_lookahead_classic>);
static_assert(!lob::classic_policy<wide_levels_classic>);
static_assert(lob::classic_policy<narrow_value_in_wide_type_classic>);

// A fill receiver whose overloads tell what it was handed: the first argument
// only binds a prvalue (u32&&), and the last has an int and a u32 version.
// Used by every engine in debug and release alike, so the counts must be the
// same in both.
struct overload_fill {
  u32 last_as_int = 0;
  u32 last_as_u32 = 0;
  void operator()(u32&&, u32, u32, u32, int) { ++last_as_int; }
  void operator()(u32&&, u32, u32, u32, u32) { ++last_as_u32; }
};
// A done receiver overloaded on const result& and result&&.
struct overload_done {
  u32 got_const_reference = 0;
  u32 got_rvalue = 0;
  void operator()(std::size_t, const lob::result&) { ++got_const_reference; }
  void operator()(std::size_t, lob::result&&) { ++got_rvalue; }
};

// Fills by every path (a part fill, a whole-node fill, a wide order) and the
// completions of a block, then the counts. Every fill must reach the u32
// overload and every completion the const reference one.
template <class E>
bool callbacks_get_the_same_arguments_in_every_build(const char* name) {
  E engine(1);
  overload_fill fills;
  overload_done completions;
  engine.add(0, E::side::sell, 100, 3, 1, fills);
  engine.add(0, E::side::sell, 100, 4, 2, fills);
  engine.add(0, E::side::sell, 101, 70000, 3, fills);
  engine.add(0, E::side::buy, 100, 5, 4, fills);  // 3 whole, then 2 of 4: 2 fills
  engine.add(0, E::side::buy, 100, 100, 5, fills,  // the 2 left, a whole node: 1
             E::time_in_force::immediate_or_cancel);
  engine.add(0, E::side::buy, 101, 70000, 6, fills);  // the big order whole: 1
  const std::vector<lob::request> block{
      add_request(0, lob::side::sell, 100, 1, 7),
      add_request(0, lob::side::buy, 100, 1, 8),  // 1 fill
      cancel_request(0)};
  engine.process(std::span<const lob::request>(block), fills, completions);
  std::printf("%-26s fills as u32 %u as int %u, done as const& %u as && %u\n",
              name, fills.last_as_u32, fills.last_as_int,
              completions.got_const_reference, completions.got_rvalue);
  const bool ok = fills.last_as_int == 0 && fills.last_as_u32 == 5 &&
                  completions.got_const_reference == 3 &&
                  completions.got_rvalue == 0;
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// Four of the five amend outcomes, reached through a real engine.
template <class E>
bool amend_outcomes_are_named(const char* name) {
  using lob::amend_outcome;
  E engine(1);
  auto no_fill = [](u32, u32, u32, u32, u32) {};
  const auto resting_buy = engine.add(0, E::side::buy, 50, 10, 1, no_fill);
  engine.add(0, E::side::sell, 60, 4, 2, no_fill);
  bool ok = true;
  // stale: a handle that names no order.
  ok &= lob::amend_outcome_of(
            engine.amend(typename E::handle{12345}, 51, 10, no_fill)) ==
        amend_outcome::stale;
  // refused_kept: the price is outside the book and the order stays as it was.
  const auto outside =
      engine.amend(resting_buy.resting, E::levels_per_book, 10, no_fill);
  ok &= lob::amend_outcome_of(outside) == amend_outcome::refused_kept &&
        outside.resting == resting_buy.resting &&
        engine.level_total(0, E::side::buy, 50) == 10;
  // resting: a size cut in place keeps the handle...
  const auto shrunk = engine.amend(resting_buy.resting, 50, 6, no_fill);
  ok &= lob::amend_outcome_of(shrunk) == amend_outcome::resting &&
        shrunk.resting == resting_buy.resting;
  // ...and a move to a price that crosses nothing re-adds the order.
  const auto moved = engine.amend(resting_buy.resting, 52, 6, no_fill);
  ok &= lob::amend_outcome_of(moved) == amend_outcome::resting &&
        moved.resting != typename E::handle{};
  // filled: a buy of 4 moved up to 60 trades the sell's 4 and has nothing left.
  const auto low_buy = engine.add(0, E::side::buy, 40, 4, 3, no_fill);
  const auto crossing = engine.amend(low_buy.resting, 60, 4, no_fill);
  ok &= lob::amend_outcome_of(crossing) == amend_outcome::filled &&
        crossing.filled == 4 && crossing.resting == typename E::handle{};
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// refused_removed: rt takes an order out to re-add it at a new price, finds no
// free node, and the order is gone. One node in the pool holds two orders at
// 100, so moving one to 101 needs a node that does not exist.
template <class E>
bool amend_without_room_removes_the_order(const char* name) {
  E engine(1);
  auto no_fill = [](u32, u32, u32, u32, u32) {};
  const auto first = engine.add(0, E::side::sell, 100, 5, 1, no_fill);
  const auto second = engine.add(0, E::side::sell, 100, 5, 2, no_fill);
  const auto moved = engine.amend(first.resting, 101, 5, no_fill);
  const bool ok = lob::amend_outcome_of(moved) == lob::amend_outcome::refused_removed &&
                  !engine.cancel(first.resting) && engine.cancel(second.resting) &&
                  engine.resting_lots() == 0;
  std::printf("%-26s %s\n", name, ok ? "OK" : "FAILED");
  return ok;
}

// `quick` as the first argument runs one seed with a quarter of the ops (for
// `make quick`); the directed tests run in full either way.
int main(int argc, char** argv) {
  const bool quick = argc > 1 && std::strcmp(argv[1], "quick") == 0;
  bool ok = true;
  ok &= full_table_accepts<lob::classic_engine<FullCl>>("classic full table");
  ok &= full_table_accepts<lob::rt_engine<FullRt>>("rt16 full table");
  ok &= full_table_accepts<lob::rt32_engine<FullRt32>>("rt32 full table");
  ok &= atomic_reject<lob::classic_engine<AtomicCl>>("classic atomic reject");
  ok &= atomic_reject<lob::rt_engine<AtomicRt>>("rt16 atomic reject");
  ok &= atomic_reject<lob::rt32_engine<AtomicRt32>>("rt32 atomic reject");
  ok &= bad_price_refused<lob::classic_engine<>>("classic bad prices");
  ok &= bad_price_refused<lob::rt_engine<>>("rt16 bad prices");
  ok &= bad_price_refused<lob::rt32_engine<>>("rt32 bad prices");
  ok &= callbacks_cannot_change_the_book<lob::classic_engine<>>("classic callback writes");
  ok &= callbacks_cannot_change_the_book<lob::rt_engine<>>("rt16 callback writes");
  ok &= callbacks_cannot_change_the_book<lob::rt32_engine<>>("rt32 callback writes");
  using Small = EnginesOf<128, 64, 64>;
  ok &= block_sees_room_freed_earlier<EnginesOf<128, 1, 8>::classic>("classic block room");
  ok &= block_sees_room_freed_earlier<EnginesOf<128, 1, 8>::rt16>("rt16 block room");
  ok &= block_sees_room_freed_earlier<EnginesOf<128, 1, 8>::rt32>("rt32 block room");
  ok &= orders_above_2_pow_31_trade_exactly<Small::classic>("classic huge orders");
  ok &= orders_above_2_pow_31_trade_exactly<Small::rt16>("rt16 huge orders");
  ok &= orders_above_2_pow_31_trade_exactly<Small::rt32>("rt32 huge orders");
  ok &= completions_come_between_requests<Small::classic>("classic completions");
  ok &= completions_come_between_requests<Small::rt16>("rt16 completions");
  ok &= completions_come_between_requests<Small::rt32>("rt32 completions");
  ok &= wrong_hints_do_not_stale_a_live_order<Small::classic>("classic wrong hints");
  ok &= wrong_hints_do_not_stale_a_live_order<Small::rt16>("rt16 wrong hints");
  ok &= wrong_hints_do_not_stale_a_live_order<Small::rt32>("rt32 wrong hints");
  ok &= tickets_above_65535_come_back_whole<EnginesOf<128, 70000, 70000>::classic>("classic big tickets");
  ok &= tickets_above_65535_come_back_whole<EnginesOf<128, 70000, 70000>::rt16>("rt16 big tickets");
  ok &= tickets_above_65535_come_back_whole<EnginesOf<128, 70000, 70000>::rt32>("rt32 big tickets");
  ok &= prices_above_65535_trade_at_their_own_price<EnginesOf<140000, 64, 64>::classic>("classic high prices");
  ok &= prices_above_65535_trade_at_their_own_price<EnginesOf<140000, 64, 64>::rt16>("rt16 high prices");
  ok &= prices_above_65535_trade_at_their_own_price<EnginesOf<140000, 64, 64>::rt32>("rt32 high prices");
  ok &= same_owner_orders_stay_separate<Small::classic>("classic same owner");
  ok &= same_owner_orders_stay_separate<Small::rt16>("rt16 same owner");
  ok &= same_owner_orders_stay_separate<Small::rt32>("rt32 same owner");
  ok &= strided_blocks_follow_their_stride<Small::classic>("classic strided blocks");
  ok &= strided_blocks_follow_their_stride<Small::rt16>("rt16 strided blocks");
  ok &= strided_blocks_follow_their_stride<Small::rt32>("rt32 strided blocks");
  ok &= garbage_hints_stale<lob::classic_engine<>>("classic garbage hints");
  ok &= garbage_hints_stale<lob::rt_engine<>>("rt16 garbage hints");
  ok &= garbage_hints_stale<lob::rt32_engine<>>("rt32 garbage hints");
  ok &= high_water_bytes_exact();
  ok &= strided_view_reads_a_buffer_that_ends_after_the_last_record();
  ok &= strided_view_reads_a_single_record();
  ok &= huge_page_resource_honours_alignment();
  ok &= huge_page_resource_gives_usable_memory();
  using SmallTables = EnginesOf<128, 64, 64>;
  ok &= tables_come_from_one_allocation<SmallTables::classic>("classic one block, small");
  ok &= tables_come_from_one_allocation<SmallTables::rt16>("rt16 one block, small");
  ok &= tables_come_from_one_allocation<SmallTables::rt32>("rt32 one block, small");
  ok &= tables_come_from_one_allocation<lob::classic_engine<>>("classic one block");
  ok &= tables_come_from_one_allocation<lob::rt_engine<>>("rt16 one block");
  ok &= tables_come_from_one_allocation<lob::rt32_engine<>>("rt32 one block");
  ok &= callbacks_get_the_same_arguments_in_every_build<lob::classic_engine<>>("classic callback args");
  ok &= callbacks_get_the_same_arguments_in_every_build<lob::rt_engine<>>("rt16 callback args");
  ok &= callbacks_get_the_same_arguments_in_every_build<lob::rt32_engine<>>("rt32 callback args");
  ok &= amend_outcomes_are_named<lob::classic_engine<>>("classic amend outcomes");
  ok &= amend_outcomes_are_named<lob::rt_engine<>>("rt16 amend outcomes");
  ok &= amend_outcomes_are_named<lob::rt32_engine<>>("rt32 amend outcomes");
  ok &= amend_without_room_removes_the_order<EnginesOf<128, 1, 8>::rt16>("rt16 amend no room");
  ok &= amend_without_room_removes_the_order<EnginesOf<128, 1, 8>::rt32>("rt32 amend no room");
  const u64 seeds[] = {1, 2, 3, 0xC0FFEE};
  const size_t N = quick ? 10000 : 40000;
  for (u64 seed : seeds) {
    if (quick && seed != 1) continue;
    for (bool blocks : {false, true}) {
      ok &= run_config<P1>({"lpb16 live64 merge", 2, 64, false, 3, 6},
                           seed, N, blocks);
      ok &= run_config<P2>({"lpb64 live300 plain", 1, 300, false, 2, 12},
                           seed, N, blocks);
      ok &= run_config<P3>({"lpb128 3inst", 3, 1500, false, 1, 20}, seed,
                           N, blocks);
      ok &= run_config<P4>({"lpb200 classic-pool=40", 2, 40, true, 4, 30},
                           seed, N, blocks);
      ok &= run_config<P5>(
          {"lpb32 tickets=30", 2, 30, false, 5, 8}, seed, N, blocks);
      ok &= run_config<P6>({"lpb48 live=3 tiny", 1, 3, true, 0, 5}, seed,
                           N, blocks);
      ok &= run_config<P7>({"lpb256 big pool", 4, 100000, false, 2, 60},
                           seed, N, blocks);
      ok &= run_config<P8>({"lpb32 3-bit generations", 2, 2000, false, 2, 8},
                           seed, N, blocks);
      ok &= run_config<P9>({"lpb64 1-bit generations", 1, 40, false, 0, 6},
                           seed, N, blocks);
      ok &= run_config<P1x32>({"rt32 lpb16 live64 merge", 2, 64, false, 3, 6, 2},
                              seed, N, blocks);
      ok &= run_config<P3x32>({"rt32 lpb128 3inst", 3, 1500, false, 1, 20, 1},
                              seed, N, blocks);
      ok &= run_config<P4x32>({"rt32 lpb200 classic-pool=40", 2, 40, true, 4, 30, 2},
                              seed, N, blocks);
      ok &= run_config<P5x32>({"rt32 lpb32 tickets=30", 2, 30, false, 5, 8, 2},
                              seed, N, blocks);
      ok &= run_config<P6x32>({"rt32 lpb48 live=3 tiny", 1, 3, true, 0, 5, 3},
                              seed, N, blocks);
      ok &= run_config<P8x32>({"rt32 lpb32 3-bit generations", 2, 2000, false, 2, 8, 1},
                              seed, N, blocks);
      ok &= run_config<P9x32>({"rt32 lpb64 1-bit generations", 1, 40, false, 0, 6, 2},
                              seed, N, blocks);
      ok &= run_config<P1nw>({"no wide orders lpb16", 2, 64, false, 30, 6, 0, true},
                             seed, N, blocks);
      ok &= run_config<P3nw>({"no wide orders lpb128", 3, 1500, false, 20, 20, 0, true},
                             seed, N, blocks);
      ok &= run_config<P4nw>({"no wide orders pool=40", 2, 40, true, 30, 30, 0, true},
                             seed, N, blocks);
      ok &= run_config<P8nw>({"no wide orders 3-bit gens", 2, 2000, false, 20, 8, 0, true},
                             seed, N, blocks);
      ok &= run_config<P10x32>({"rt32 huge sizes", 1, 300, false, 5, 3, 30},
                               seed, N, blocks);
      ok &= run_config<P11x32>({"rt32 huge sizes, tiny", 2, 40, true, 3, 3, 40},
                               seed, N, blocks);
      ok &= run_config<P12>({"lpb132 staggered", 3, 300, false, 2, 20}, seed,
                            N, blocks);
      ok &= run_config<P12x32>({"rt32 lpb130 staggered", 3, 300, false, 2, 20, 1},
                               seed, N, blocks);
    }
  }
  std::printf(ok && g_failures == 0 ? "ALL OK\n" : "FAILED\n");
  return ok && g_failures == 0 ? 0 : 1;
}
