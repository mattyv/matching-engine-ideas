// Differential test: lob::classic_engine against lob::rt16_engine.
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
// g++-16 -O2 -march=native -std=c++26 -DNDEBUG -Iinclude
//     bench/classic_engine_check.cpp
// g++-16 -O1 -g -fsanitize=address,undefined -D_GLIBCXX_ASSERTIONS
//     -march=native -std=c++26 -Iinclude bench/classic_engine_check.cpp
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <span>
#include <cstdlib>
#include <random>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "lob/classic_engine.hpp"
#include "lob/rt16_engine.hpp"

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
};

template <class Policy>
struct EngineOf;

// Policies are built from the config's compile-time knobs.
template <u32 LPB, std::size_t LIVE, std::size_t CLASSIC_POOL,
          std::size_t CLASSIC_TICKETS, u32 GenBits, u32 LaT, u32 LaN, bool Tail,
          bool Merge, u32 Delay>
struct Pol {
  struct rt : lob::rt16_default_policy {
    static constexpr u32 generation_bits = GenBits;
    static constexpr u32 levels_per_book = LPB;
    static constexpr bool tail_cache = Tail;
    static constexpr bool merge = Merge;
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
  // coverage counters
  u64 n_add = 0, n_ioc = 0, n_cancel = 0, n_amend_in = 0, n_amend_re = 0,
      n_amend_same = 0, n_cross = 0, n_partial_rest = 0, n_fills = 0,
      n_reject = 0, n_amend_reject = 0, n_big = 0, n_stale = 0;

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

  // One generated op, as a request (handles/ids valid right now).
  lob::request gen_op() {
    lob::request r{};
    const u32 k = rnd(100);
    ++op_count;
    if (rnd(100) < 8) {
      return stale_op();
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
        r.qty = l.qty + 1 + rnd(8);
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
        for (int s = 0; s < 2; ++s)
          EXPECT(rt.level_total(i, static_cast<typename RT::side>(s), p) ==
                     cl.level_total(i, static_cast<typename CL::side>(s), p),
                 "%s: level total inst %u side %d price %u", where, i, s, p);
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
    std::printf(
        "%-26s %-7s seed %llu OK  (adds %llu ioc %llu cancels %llu amend: "
        "in-place %llu re-add %llu same %llu; crossing %llu, part-fill+rest "
        "%llu, fills %llu, rejects %llu (amend %llu), big %llu, stale %llu)\n",
        cfg.name, blocks ? "process" : "direct", (unsigned long long)seed,
        (unsigned long long)r.n_add, (unsigned long long)r.n_ioc,
        (unsigned long long)r.n_cancel, (unsigned long long)r.n_amend_in,
        (unsigned long long)r.n_amend_re, (unsigned long long)r.n_amend_same,
        (unsigned long long)r.n_cross, (unsigned long long)r.n_partial_rest,
        (unsigned long long)r.n_fills, (unsigned long long)r.n_reject,
        (unsigned long long)r.n_amend_reject, (unsigned long long)r.n_big,
        (unsigned long long)r.n_stale);
    return true;
  } catch (int) {
    std::printf("%-26s %-7s seed %llu FAILED\n", cfg.name,
                blocks ? "process" : "direct", (unsigned long long)seed);
    return false;
  }
}

//          LPB LIVE  CPOOL CTICK  gen LaT LaN Tail  Merge Delay
using P1 = Pol<16, 64, 64, 4096, 32, 8, 4, true, true, 8>;
using P2 = Pol<64, 300, 300, 300, 32, 6, 2, false, false, 0>;
using P3 = Pol<128, 1500, 1500, 5000, 32, 8, 4, true, true, 0>;
// pool-limited classic: pool 40, tickets plenty; rt16 live == 40
using P4 = Pol<200, 40, 40, 5000, 32, 12, 3, true, false, 0>;
// ticket-limited classic: pool plenty, tickets 30
using P5 = Pol<32, 30, 5000, 30, 32, 8, 4, true, true, 4>;
using P6 = Pol<48, 3, 3, 3, 32, 5, 4, true, true, 8>;  // tiny
using P7 = Pol<256, 100000, 100000, 100000, 32, 8, 4, true, true, 8>;
// 3-bit generations: tickets wrap, retire, and the table runs dry
using P8 = Pol<32, 2000, 5000, 2000, 3, 8, 4, true, true, 4>;
using P9 = Pol<64, 40, 40, 40, 1, 6, 2, true, false, 0>;  // 1 bit: fast exhaustion

}  // namespace

// memory_bytes() from the layout: fresh orders x 32 bytes + ticket table x 8.
struct Small : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 4;
  static constexpr std::size_t max_live_orders = 5;
};
bool memory_bytes_exact() {
  lob::classic_engine<Small> e(1);
  auto nf = [](u32, u32, u32, u32, u32) {};
  using E = lob::classic_engine<Small>;
  bool ok = e.memory_bytes() == 5u * 8u;
  const auto a = e.add(0, E::side::sell, 1, 1, 1, nf).resting;
  e.add(0, E::side::sell, 2, 1, 2, nf);
  e.add(0, E::side::sell, 3, 1, 3, nf);
  ok &= e.memory_bytes() == 3u * 32u + 5u * 8u;
  e.cancel(a);
  ok &= e.memory_bytes() == 3u * 32u + 5u * 8u;  // high-water mark
  std::printf("%-26s %s\n", "classic memory_bytes", ok ? "OK" : "FAILED");
  return ok;
}

int main() {
  bool ok = true;
  ok &= memory_bytes_exact();
  const u64 seeds[] = {1, 2, 3, 0xC0FFEE};
  const size_t N = 40000;
  for (u64 seed : seeds) {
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
    }
  }
  std::printf(ok && g_failures == 0 ? "ALL OK\n" : "FAILED\n");
  return ok && g_failures == 0 ? 0 : 1;
}
