// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Differential test: lob::classic_engine against lob::rt16_engine, with 16-bit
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
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <span>
#include <cstdlib>
#include <random>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "lob/classic/engine.hpp"
#include "lob/rt16/engine.hpp"

namespace {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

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
  using RT = lob::rt16_engine<typename P::rt>;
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
      r.handle = rnd(2) == 0 ? h + (u64{1} << 32) : h - (u64{1} << 32);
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
    r.tif = static_cast<std::uint8_t>(rnd(100) < 25 ? 1 : 0);
    return r;
  }
  // Update the model from one op's fills and result (uses the generator's).
  void note_fills(const std::vector<Fill>& fs) {
    for (const Fill& f : fs) {
      // The fill names the resting order's ticket: the low half of its handle.
      EXPECT(f.ticket == static_cast<u32>(live.at(f.owner).handle),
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
    return side == 0 ? mid - 1 - rnd(span) : mid + rnd(span);
  }
  // Phases: 2000 ops with few cancels (books grow into the pool limits), then
  // 2000 with many (they drain, tickets and orders recycle).
  u32 cancel_pct() const { return (op_count / 2000) % 2 == 0 ? 4 : 30; }
  u32 amend_pct() const { return (op_count / 2000) % 2 == 0 ? 4 : 20; }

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
      const u64 room = u64{0xFFFFFFFFU} -
          view.level_total(request.instrument, static_cast<typename RT::side>(request.side), request.price);
      if (request.qty > room) {
        if (room == 0) {
          request.tif = 1;
        } else {
          request.qty = static_cast<u32>(room);
        }
      }
    } else if (type == lob::request_type::amend && amend_target_live) {
      const Live& resting = live.at(target_id);
      u64 others =
          view.level_total(resting.inst, static_cast<typename RT::side>(resting.side), request.price);
      if (request.price == resting.price) others -= resting.qty;
      const u64 room = u64{0xFFFFFFFFU} - others;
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
    const bool rests = type == lob::request_type::add && request.tif == 0;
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
      r.price = r.side == 0 ? LPB - 1 - rnd(3) : rnd(3);  // far through the book
    } else {
      r.price = pick_price(r.side);
    }
    r.qty = pick_qty();
    r.owner = static_cast<u32>(next_id++);
    r.tif = static_cast<std::uint8_t>(rnd(100) < 25 ? 1 : 0);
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
    r.handle = (i % 2 == 0) ? 0 : (u64{0xDEAD} << 32) | 0xFFFFFFF0u;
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

// `quick` as the first argument runs one seed with a quarter of the ops (for
// `make quick`); the directed tests run in full either way.
int main(int argc, char** argv) {
  const bool quick = argc > 1 && std::strcmp(argv[1], "quick") == 0;
  bool ok = true;
  ok &= full_table_accepts<lob::classic_engine<FullCl>>("classic full table");
  ok &= full_table_accepts<lob::rt16_engine<FullRt>>("rt16 full table");
  ok &= full_table_accepts<lob::rt32_engine<FullRt32>>("rt32 full table");
  ok &= atomic_reject<lob::classic_engine<AtomicCl>>("classic atomic reject");
  ok &= atomic_reject<lob::rt16_engine<AtomicRt>>("rt16 atomic reject");
  ok &= atomic_reject<lob::rt32_engine<AtomicRt32>>("rt32 atomic reject");
  ok &= bad_price_refused<lob::classic_engine<>>("classic bad prices");
  ok &= bad_price_refused<lob::rt16_engine<>>("rt16 bad prices");
  ok &= bad_price_refused<lob::rt32_engine<>>("rt32 bad prices");
  ok &= garbage_hints_stale<lob::classic_engine<>>("classic garbage hints");
  ok &= garbage_hints_stale<lob::rt16_engine<>>("rt16 garbage hints");
  ok &= garbage_hints_stale<lob::rt32_engine<>>("rt32 garbage hints");
  ok &= high_water_bytes_exact();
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
    }
  }
  std::printf(ok && g_failures == 0 ? "ALL OK\n" : "FAILED\n");
  return ok && g_failures == 0 ? 0 : 1;
}
