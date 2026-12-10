// tests/rt16_engine_fuzz.cpp - Google FuzzTest property test for
// include/lob/rt16_engine.hpp: drives lob::rt16_engine<Policy> and a trivially
// correct reference model (instruments, two sides, price-time priority) with
// the same add()/cancel()/amend() calls, generated from typed FuzzTest
// domains (not a hand-decoded byte stream), and requires identical
// observable behaviour (fill sequences including leaves, filled/remaining,
// rejection, resting lots). Header + stdlib + FuzzTest/GoogleTest only.
//
// There is no structural invariant walker over the book's nodes: the
// end-of-input drain (cancel everything, then an immediate_or_cancel probe at
// the most aggressive price on each side) is what surfaces latent
// corruption.
// One fixed op mix (adds four times as likely as each other op) stands in
// for the old per-input mix. Uniform kinds never built a queue long
// enough to merge: coverage showed merge_node unexecuted.
//
// Build & run: see CMakeLists.txt and scripts/test_header.sh. In short:
//   cmake -S . -B build -G Ninja -DFUZZTEST_FUZZING_MODE=on
//   cmake --build build --target rt16_engine_fuzz_test
//   build/rt16_engine_fuzz_test --fuzz_for=30s   # all 9 FUZZ_TESTs below
//   build/rt16_engine_fuzz_test                  # unit-test mode: brief, no
//                                                 # sanitizer/coverage instr.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory_resource>
#include <ranges>
#include <span>
#include <tuple>
#include <variant>
#include <vector>

#include "fuzztest/fuzztest.h"
#include "gtest/gtest.h"
#include "lob/rt16_engine.hpp"

namespace {

// -------------------------------------------------------------------- configs
// node_capacity and max_live_orders are compile-time now (Policy, not a
// constructor argument), so each fuzzed config fixes its own small pool
// instead of a runtime node_cap_sel -- spread across a few sizes so pool
// exhaustion (both kinds: nodes and tickets) is still
// exercised, the way varying node_cap_sel used to exercise it. cfg_default's
// max_live_orders (96) is deliberately close to what a long op sequence can
// reach, so plain fuzzing drives add()/amend() into result::rejected and
// ticket reuse near the limit, not just the dedicated tests below.
struct cfg_default : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 96;
};
// A merge runs on the very next cancel or amend after it is scheduled.
struct cfg_merge_delay1 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 512;
};
// A long ring: merges wait 64 cancels, so many are pending at once and most
// find their node changed (or dropped) by the time they are due.
struct cfg_merge_delay64 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 64;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
};
// 1-bit generations and a tiny ticket table: every ticket serves one order and
// is then retired, so a sweep whose first order has a retired ticket (the
// marketable-add reject) is common.
struct cfg_gen1 : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 4;
  static constexpr std::size_t max_live_orders = 12;
  static constexpr std::uint32_t generation_bits = 1;
};
// A small ticket table with 2-bit generations (a ticket is handed out 3
// times) and a node pool much larger than the table. Tickets run out while
// freed ones can still be reused, so a marketable add meets both states: no
// ticket usable at all, and every ticket issued once but a reusable one on the
// free list. cfg_gen1 never reaches the second state (nothing is reusable) and
// the larger configs never run out of fresh tickets.
struct cfg_gen2_small : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 12;
  static constexpr std::uint32_t generation_bits = 2;
};
// 3-bit generations: a ticket is handed out 7 times and then retired, so a
// long run wraps every ticket, retires them one by one, and finally runs the
// table dry (add() then rejects), which the model tracks exactly.
struct cfg_gen3 : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr std::uint32_t generation_bits = 3;
};
// Shortest look-ahead the policy allows: process() prefetches one request
// ahead for the node and two for the table entry.
struct cfg_tiny_lookahead : lob::rt16_default_policy {
  static constexpr std::uint32_t lookahead_table = 2;
  static constexpr std::uint32_t lookahead_node = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 128;
};
struct cfg_small_levels : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 3;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_big_levels : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 512;
};
// cfg_default with the counters on, so their updates run under the fuzzer's
// sanitizers and assertions (the counters must never change what the engine does).
struct cfg_stats : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 96;
  static constexpr bool collect_stats = true;
};

// A handle is generation << 32 | ticket.
template <class H>
std::uint32_t ticket_of(H h) {
  return static_cast<std::uint32_t>(h.value());
}
template <class H>
std::uint32_t gen_of(H h) {
  return static_cast<std::uint32_t>(h.value() >> 32U);
}

constexpr std::size_t k_id_capacity = 4096;
constexpr std::size_t k_max_ops = 2000;

constexpr std::uint32_t k_qty_max = 3000000000U;
constexpr std::uint32_t k_qty_small_max = 100;
// pick_live_index's third mode: an index spread over the whole queue.
constexpr std::uint32_t k_pick_spread = 2U << 16U;
constexpr std::uint32_t k_cancel_stride =
    7;  // spreads the seed test's cancels over the queue
constexpr std::uint32_t k_instrument_sel_max = 7;
constexpr std::uint32_t k_price_sel_max = 4095;

// 65536+ are oversize (wide-node) quantities; the rest are the pre-existing
// edge values around the u16 running-total boundary.
constexpr std::uint32_t k_qty_edges[] = {
    1,     2,     3,     100,   4095,  4096,   21845,   32767,
    32768, 65534, 65535, 65536, 65537, 100000, 1000000, k_qty_max};

// Price generation: most of the time cluster near each book's middle tick
// (so a buy and a sell land on overlapping prices often enough that roughly a
// third of adds cross), the rest of the time pick fully at random.
constexpr std::uint32_t k_cluster_cap = 8;
constexpr std::uint32_t k_cluster_denominator = 16;
constexpr std::uint32_t k_cluster_numerator = 14;
constexpr std::uint32_t k_qty_up_jitter = 1000;
constexpr std::size_t k_cancel_pick_window = 4;
constexpr std::uint32_t k_drain_probe_qty = 1000000;
constexpr std::uint64_t k_u32_max = 0xFFFFFFFFULL;

// --------------------------------------------------------------- op domain
// A single op's fields double up across op kinds, as a deliberately dumb
// fixed-width record: which value is read depends on which op this is,
// mirroring the original byte-stream version's reuse of a/b/c -- just typed
// and named at the site that reads it instead of decoded once up front.
struct add_op {
  std::uint32_t instrument_sel;
  std::uint8_t side_sel;  // 0 == buy, 1 == sell
  std::uint32_t price_sel;
  std::uint32_t qty;
  bool ioc;
};
struct cancel_op {
  std::uint32_t ref_sel;
};
struct amend_op {
  std::uint32_t ref_sel;
  std::uint8_t kind_sel;  // 0 unchanged, 1 qty down, 2 qty up, 3 price+qty
  std::uint32_t qty_sel;
  std::uint32_t price_sel;
};
// A cancel or amend whose handle names no live order: kind_sel picks where the
// handle comes from (run_ops' forge_handle), ref_sel which one.
struct stale_op {
  std::uint32_t ref_sel;
  std::uint8_t kind_sel;
  bool amend;
  std::uint32_t qty_sel;
  std::uint32_t price_sel;
};
enum class request_kind { add, cancel, amend };
using sub_op = std::variant<add_op, cancel_op, amend_op, stale_op>;
// A block handed to process(). Its requests are built in order against the
// model, so a cancel or amend may name an order added earlier in the block and
// a stale one may name an order that died earlier in it.
struct block_op {
  std::vector<sub_op> reqs;
  std::uint8_t reps = 0;  // the requests run reps+1 times, each time varied
};
using op = std::variant<add_op, cancel_op, amend_op, stale_op, block_op>;

auto qty_domain() {
  // Mostly small: an order above 65,535 lots takes a wide node to itself, and
  // nodes of ordinary orders are what merging and multi-order fills need.
  auto small = fuzztest::InRange<std::uint32_t>(1, k_qty_small_max);
  return fuzztest::OneOf(
      small, small,
      fuzztest::ElementOf<std::uint32_t>(std::vector<std::uint32_t>(
          std::begin(k_qty_edges), std::end(k_qty_edges))),
      fuzztest::InRange<std::uint32_t>(1, k_qty_max));
}
// ~1/8 true, mirroring the old test's immediate_or_cancel bias.
auto ioc_domain() {
  return fuzztest::OneOf(fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(true));
}
auto ref_domain() { return fuzztest::Arbitrary<std::uint32_t>(); }
auto add_op_domain() {
  return fuzztest::StructOf<add_op>(
      fuzztest::InRange<std::uint32_t>(0, k_instrument_sel_max),
      fuzztest::InRange<std::uint8_t>(0, 1),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max), qty_domain(),
      ioc_domain());
}
auto cancel_op_domain() { return fuzztest::StructOf<cancel_op>(ref_domain()); }
auto stale_op_domain() {
  return fuzztest::StructOf<stale_op>(
      ref_domain(), fuzztest::InRange<std::uint8_t>(0, 7),
      fuzztest::Arbitrary<bool>(), qty_domain(),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max));
}
auto amend_op_domain() {
  return fuzztest::StructOf<amend_op>(
      ref_domain(), fuzztest::InRange<std::uint8_t>(0, 3), qty_domain(),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max));
}
constexpr std::size_t k_max_block = 24;
auto block_op_domain() {
  auto sub_add = fuzztest::Map([](const add_op& o) { return sub_op{o}; },
                               add_op_domain());
  return fuzztest::StructOf<block_op>(
      fuzztest::VectorOf(
          fuzztest::OneOf(
              sub_add, sub_add,
              fuzztest::Map([](const cancel_op& o) { return sub_op{o}; },
                            cancel_op_domain()),
              fuzztest::Map([](const cancel_op& o) { return sub_op{o}; },
                            cancel_op_domain()),
              fuzztest::Map([](const amend_op& o) { return sub_op{o}; },
                            amend_op_domain()),
              fuzztest::Map([](const stale_op& o) { return sub_op{o}; },
                            stale_op_domain()),
              fuzztest::Map([](const stale_op& o) { return sub_op{o}; },
                            stale_op_domain())))
          .WithMaxSize(k_max_block),
      fuzztest::InRange<std::uint8_t>(0, 3));
}
auto ops_domain() {
  auto add =
      fuzztest::Map([](const add_op& o) { return op{o}; }, add_op_domain());
  return fuzztest::VectorOf(
             fuzztest::OneOf(
                 add, add, add, add,
                 fuzztest::Map([](const cancel_op& o) { return op{o}; },
                               cancel_op_domain()),
                 fuzztest::Map([](const amend_op& o) { return op{o}; },
                               amend_op_domain()),
                 fuzztest::Map([](const stale_op& o) { return op{o}; },
                               stale_op_domain()),
                 fuzztest::Map([](const stale_op& o) { return op{o}; },
                               stale_op_domain()),
                 fuzztest::Map([](const block_op& o) { return op{o}; },
                               block_op_domain())))
      .WithMaxSize(k_max_ops);
}

// Exercises huge_page_memory_resource::do_is_equal, which no book operation
// below reaches.
TEST(RT16EngineFuzz, HugePageResourceIsSelfEqual) {
  EXPECT_TRUE(lob::huge_page_resource().is_equal(lob::huge_page_resource()));
}

// Runs `ops` against lob::rt16_engine<Policy> and a reference model built from
// per-instrument, per-side, per-price FIFO deques, requiring identical
// observable behaviour at every step. The model also mirrors the ticket table
// (free list, generations, retirement), so it predicts every handle value the
// engine returns, and keeps a graveyard of dead handles from which stale
// cancels and amends are sent.
template <class Policy>
void run_ops(std::uint32_t instrument_count_sel, bool reverse_drain,
             const std::vector<op>& ops) {
  // NOLINTNEXTLINE(readability-identifier-naming): "book" is taken
  using Book = lob::rt16_engine<Policy>;
  using handle_t = typename Book::handle;
  using side_t = typename Book::side;
  using tif_t = typename Book::time_in_force;
  constexpr std::uint8_t k_buy = 0;
  constexpr std::uint8_t k_sell = 1;
  constexpr std::uint32_t k_gen_max = static_cast<std::uint32_t>(
      (std::uint64_t{1} << Policy::generation_bits) - 1U);
  constexpr std::uint64_t k_gen_one = std::uint64_t{1} << 32U;
  constexpr std::size_t k_graveyard_max = 256;

  const std::uint32_t instrument_count = 1U + (instrument_count_sel % 3U);
  Book book(instrument_count);
  const std::uint32_t levels = Book::levels_per_book;

  struct model_order {
    std::uint32_t id;  // the owner
    std::uint32_t qty;
    std::uint64_t h;  // the handle the engine must have given it
  };
  // model[instrument][side][price] -> FIFO deque of resting orders.
  std::vector<std::array<std::vector<std::deque<model_order>>, 2>> model(
      instrument_count);
  for (std::uint32_t i = 0; i < instrument_count; ++i) {
    model[i][k_buy].resize(levels);
    model[i][k_sell].resize(levels);
  }
  std::uint64_t model_total = 0;

  struct Live {  // NOLINT(readability-identifier-naming): "live" is taken
    std::uint32_t id;
    std::uint32_t instrument;
    std::uint8_t side;
    std::uint32_t price;
    std::uint64_t h;
  };
  std::vector<Live> live;

  // The ticket table, as the engine must keep it: a LIFO free list, a count
  // of tickets ever issued, each ticket's last generation. A ticket whose
  // generation is at the policy's limit is retired (never handed out again).
  std::vector<std::uint32_t> t_free;
  std::uint32_t t_fresh = 0;
  std::vector<std::uint32_t> t_gen(Book::max_live_orders, 0);
  std::vector<std::uint64_t> graveyard;
  std::size_t grave_cursor = 0;
  // Tickets add() could still hand out.
  const auto t_capacity = [&]() {
    std::size_t n = Book::max_live_orders - t_fresh;
    for (const std::uint32_t t : t_free) {
      n += t_gen[t] < k_gen_max ? 1 : 0;
    }
    return n;
  };
  const auto t_alloc = [&](std::uint64_t& h) {
    while (!t_free.empty()) {
      const std::uint32_t t = t_free.back();
      t_free.pop_back();
      if (t_gen[t] < k_gen_max) {
        h = (static_cast<std::uint64_t>(++t_gen[t]) << 32U) | t;
        return true;
      }
    }
    if (t_fresh < Book::max_live_orders) {
      const std::uint32_t t = t_fresh++;
      t_gen[t] = 1;
      h = k_gen_one | t;
      return true;
    }
    return false;
  };
  // The order named by h is gone: its ticket is free and h is dead for good.
  const auto t_release = [&](std::uint64_t h) {
    t_free.push_back(static_cast<std::uint32_t>(h));
    if (graveyard.size() < k_graveyard_max) {
      graveyard.push_back(h);
    } else {
      graveyard[grave_cursor++ % k_graveyard_max] = h;
    }
  };

  std::vector<std::uint32_t> free_ids;
  std::uint32_t fresh_id = 0;
  const auto alloc_id = [&](std::uint32_t& out) {
    if (!free_ids.empty()) {
      out = free_ids.back();
      free_ids.pop_back();
      return true;
    }
    if (fresh_id < k_id_capacity) {
      out = fresh_id++;
      return true;
    }
    return false;
  };

  // (ticket, owner, qty, price, leaves): leaves is the resting order's
  // quantity left after this one fill (0 means it is gone). The ticket is the
  // low half of that order's handle.
  using fill_t = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t>;

  // Consumes resting orders at model[instrument][side][price], FIFO, up to
  // `remaining`; removes fully-consumed orders from `live` as it goes and
  // releases their tickets.
  const auto consume_level = [&](std::uint32_t instrument, std::uint8_t side,
                                 std::uint32_t price, std::uint32_t& remaining,
                                 std::vector<fill_t>& fills) {
    auto& dq = model[instrument][side][price];
    while (!dq.empty() && remaining != 0) {
      model_order& front = dq.front();
      const std::uint32_t take = front.qty < remaining ? front.qty : remaining;
      const std::uint32_t leaves = front.qty - take;
      fills.push_back({static_cast<std::uint32_t>(front.h), front.id, take,
                       price, leaves});
      remaining -= take;
      model_total -= take;
      if (take == front.qty) {
        const std::uint32_t finished = front.id;
        const std::uint64_t finished_h = front.h;
        dq.pop_front();
        for (std::size_t i = 0; i < live.size(); ++i) {
          if (live[i].id == finished) {
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
            break;
          }
        }
        t_release(finished_h);
        free_ids.push_back(finished);
      } else {
        front.qty -= take;
      }
    }
  };

  // The first resting order an add of this side at this price would fill (the
  // front of the best crossing opposite level), or null if it trades with
  // nothing.
  const auto model_first = [&](std::uint32_t instrument, std::uint8_t side,
                               std::uint32_t price) -> const model_order* {
    if (side == k_buy) {
      for (std::uint32_t pp = 0; pp <= price && pp < levels; ++pp) {
        const auto& dq = model[instrument][k_sell][pp];
        if (!dq.empty()) {
          return &dq.front();
        }
      }
    } else {
      for (std::uint32_t pp = levels; pp-- > price;) {
        const auto& dq = model[instrument][k_buy][pp];
        if (!dq.empty()) {
          return &dq.front();
        }
      }
    }
    return nullptr;
  };

  // Reference add(): crosses the opposite side first (buy consumes sell
  // prices 0..price ascending; sell consumes buy prices levels-1..price
  // descending -- the best opposite price first either way), then rests any
  // remainder unless `no_rest` (true for an immediate_or_cancel order, or
  // when the caller already knows -- from the real engine's result -- that
  // the remainder was rejected for lack of a free node or ticket). A resting
  // order takes the next ticket, or keeps `reuse_h` (amend's re-add); an
  // amend's re-add that does not rest releases its ticket. Returns (fills,
  // filled, remaining, resting, handle the order must have).
  const auto ref_add = [&](std::uint32_t instrument, std::uint8_t side,
                           std::uint32_t price, std::uint32_t qty,
                           std::uint32_t id, bool no_rest,
                           std::uint64_t reuse_h) {
    std::vector<fill_t> fills;
    std::uint32_t remaining = qty;
    const std::uint8_t opp = side == k_buy ? k_sell : k_buy;
    if (side == k_buy) {
      for (std::uint32_t pp = 0; pp < levels && remaining != 0; ++pp) {
        if (pp > price) {
          break;
        }
        consume_level(instrument, opp, pp, remaining, fills);
      }
    } else {
      for (std::uint32_t pp = levels; pp-- > 0 && remaining != 0;) {
        if (pp < price) {
          break;
        }
        consume_level(instrument, opp, pp, remaining, fills);
      }
    }
    const std::uint32_t filled = qty - remaining;
    bool resting = false;
    std::uint64_t h = 0;
    if (remaining != 0 && !no_rest) {
      h = reuse_h;
      if (h != 0 || t_alloc(h)) {
        model[instrument][side][price].push_back({id, remaining, h});
        model_total += remaining;
        resting = true;
      } else {
        ADD_FAILURE() << "the engine rested an order the model has no ticket for";
      }
    }
    if (!resting && reuse_h != 0) {
      t_release(reuse_h);
    }
    return std::tuple{fills, filled, remaining, resting, resting ? h : 0};
  };

  const auto pick_live_index = [](std::uint32_t ref_sel, std::size_t n) {
    const std::uint32_t a = ref_sel & 0xFFFFU;
    const std::uint32_t b = ref_sel >> 16U;
    const std::size_t window =
        n < k_cancel_pick_window ? n : k_cancel_pick_window;
    std::size_t idx;
    if (b % 3 == 0) {
      idx = a % window;
    } else if (b % 3 == 1) {
      idx = n - 1 - (a % window);
    } else {
      idx = ((n / 2) + a) % n;
    }
    return idx % n;
  };

  const auto cluster_price = [&](std::uint32_t sel) {
    const std::uint32_t first_few =
        levels < k_cluster_cap ? levels : k_cluster_cap;
    const std::uint32_t half = levels / 2;
    const std::uint32_t mid_base =
        half >= first_few / 2 ? half - (first_few / 2) : 0;
    const std::uint32_t price =
        (sel % k_cluster_denominator < k_cluster_numerator)
            ? mid_base + (sel % first_few)
            : (sel % levels);
    return price >= levels ? levels - 1 : price;
  };

  // Resting total at one model level.
  const auto model_level_total = [&](std::uint32_t inst, std::uint8_t side,
                                     std::uint32_t price) {
    std::uint64_t t = 0;
    for (const model_order& mo : model[inst][side][price]) {
      t += mo.qty;
    }
    return t;
  };

  // A handle that names no live order, from a stale_op's selectors: a dead
  // handle from the graveyard, 0, all ones, a live ticket with its generation
  // off by one either way, a ticket never issued (including the first one
  // beyond those issued), a ticket beyond max_live_orders, or noise.
  const auto forge_handle = [&](const stale_op& o) {
    std::uint64_t h = ~std::uint64_t{0};
    switch (o.kind_sel % 8U) {
      case 0:
        if (!graveyard.empty()) {
          h = graveyard[o.ref_sel % graveyard.size()];
        }
        break;
      case 1:
        h = 0;
        break;
      case 2:
        break;
      case 3:
        if (!live.empty()) {
          h = live[pick_live_index(o.ref_sel, live.size())].h + k_gen_one;
        }
        break;
      case 4:
        if (!live.empty()) {
          h = live[pick_live_index(o.ref_sel, live.size())].h - k_gen_one;
        }
        break;
      case 5:
        // Generation 0 included: a ticket not yet issued has a zeroed entry.
        h = (static_cast<std::uint64_t>((o.ref_sel >> 8U) % 5U) << 32U) |
            (t_fresh + (o.ref_sel % 3U));
        break;
      case 6: {
        static constexpr std::uint32_t k_far[] = {0x7FFFFFFFU, 0x80000000U,
                                                  0xFFFFFFFFU, 0x80000001U};
        const std::uint32_t ticket =
            (o.ref_sel & 1U) != 0
                ? static_cast<std::uint32_t>(Book::max_live_orders) +
                      ((o.ref_sel >> 1U) % 1000U)
                : k_far[(o.ref_sel >> 1U) % std::size(k_far)];
        h = (static_cast<std::uint64_t>((o.ref_sel >> 8U) % 5U) << 32U) |
            ticket;
        break;
      }
      default:
        h = (static_cast<std::uint64_t>(o.ref_sel) * 0x9E3779B97F4A7C15ULL) ^
            (static_cast<std::uint64_t>(o.price_sel) << 29U);
        break;
    }
    // Never forge a handle that happens to be live.
    for (const Live& lv : live) {
      if (lv.h == h) {
        return ~std::uint64_t{0};
      }
    }
    return h;
  };

  // Everything a refused request must leave alone.
  const auto snapshot = [&]() {
    std::vector<std::uint64_t> s{book.resting_lots(), book.free_nodes(),
                                 book.node_high_water(), book.high_water_bytes()};
    for (std::uint32_t i = 0; i < instrument_count; ++i) {
      for (const std::uint8_t sd : {k_buy, k_sell}) {
        for (std::uint32_t p = 0; p < levels; ++p) {
          s.push_back(book.level_total(i, static_cast<side_t>(sd), p));
        }
      }
    }
    return s;
  };

  // The instrument a cancel or amend carries as its look-ahead hint. The
  // engine never trusts it, so it may be anything: `valid` (what a careful
  // client sends) one time in six; otherwise just past the end (exactly the
  // instrument count, then count + 1), or a huge value. With 3 instruments,
  // 3 is the first value out of range, and a clamp that lets it through
  // would read a level that does not exist.
  const auto hint_instrument = [&](std::uint32_t salt, std::uint32_t valid) {
    switch (salt % 6U) {
      case 1:
        return static_cast<std::uint32_t>(instrument_count);
      case 2:
        return static_cast<std::uint32_t>(instrument_count) + 1U;
      case 3:
        return 0xFFFFFFFFU;
      case 4:
        return 0x80000000U;
      case 5:
        return static_cast<std::uint32_t>(instrument_count) + salt;
      default:
        return valid;
    }
  };

  // What the model says request i of a block must do.
  struct expected {
    request_kind kind;
    std::vector<fill_t> fills;
    std::uint32_t filled = 0;
    std::uint32_t remaining = 0;
    bool in_place = false;
    bool stale = false;
    std::uint64_t resting_h = 0;    // the handle in the result, 0 for none
    std::uint64_t total_after = 0;  // resting lots once this request is done
  };

  // Builds a block against the model, runs engine.process() on it, and
  // checks every request's result, fills and resting lots as it completes.
  // Requests are built one after another against the model, so they hold
  // whatever the engine will do, as long as it never rejects: a block only
  // adds or amends with a free node and ticket to spare for each request.
  const auto run_block = [&](const block_op& b, std::size_t r,
                             bool as_strided) {
    // Short vectors are what the fuzzer finds first; repeating them reaches
    // blocks longer than the look-ahead.
    std::vector<sub_op> subs;
    for (std::uint32_t rep = 0; rep <= b.reps; ++rep) {
      for (sub_op sub : b.reqs) {
        std::visit(
            [&](auto& o) {
              if constexpr (requires { o.ref_sel; }) {
                o.ref_sel += rep * 0x9E3779B1U;
              }
              if constexpr (requires { o.price_sel; }) {
                o.price_sel += rep;
              }
            },
            sub);
        subs.push_back(sub);
      }
    }
    const bool safe =
        book.free_nodes() >= subs.size() && t_capacity() >= subs.size();
    std::vector<lob::request> reqs;
    std::vector<expected> exps;
    for (const sub_op& sub : subs) {
      expected e;
      if (const auto* o = std::get_if<add_op>(&sub)) {
        std::uint32_t id32;
        if (!safe || !alloc_id(id32)) {
          continue;
        }
        const std::uint32_t inst = o->instrument_sel % instrument_count;
        const std::uint8_t side_u8 = o->side_sel & 1U;
        const std::uint32_t price = cluster_price(o->price_sel);
        if (!o->ioc &&
            o->qty > k_u32_max - model_level_total(inst, side_u8, price)) {
          free_ids.push_back(id32);
          continue;
        }
        auto [fills, filled, remaining, resting, h] =
            ref_add(inst, side_u8, price, o->qty, id32, o->ioc, 0);
        e.kind = request_kind::add;
        e.fills = fills;
        e.filled = filled;
        e.remaining = remaining;
        e.resting_h = h;
        if (resting) {
          live.push_back({id32, inst, side_u8, price, h});
        } else {
          free_ids.push_back(id32);
        }
        reqs.push_back({.handle = 0,
                        .owner = id32,
                        .reserved0 = 0,
                        .instrument = inst,
                        .price = price,
                        .qty = o->qty,
                        .type = static_cast<std::uint8_t>(lob::request_type::add),
                        .side = side_u8,
                        .tif = static_cast<std::uint8_t>(
                            o->ioc ? tif_t::immediate_or_cancel
                                   : tif_t::rest),
                        .flags = 0});
      } else if (const auto* st = std::get_if<stale_op>(&sub)) {
        const std::uint64_t h = forge_handle(*st);
        e.kind = st->amend ? request_kind::amend : request_kind::cancel;
        e.stale = true;
        // Instrument, side and price are look-ahead hints, never trusted
        // (the instrument is often out of range). The handle is forged.
        reqs.push_back(
            {.handle = h,
             .owner = 0,
             .reserved0 = 0,
             .instrument = hint_instrument(st->ref_sel >> 5U,
                                           st->ref_sel % instrument_count),
             .price = st->amend ? cluster_price(st->price_sel)
                                : static_cast<std::uint32_t>(st->price_sel),
             .qty = st->amend ? 1U + (st->qty_sel % k_qty_up_jitter) : 0U,
             .type = static_cast<std::uint8_t>(
                 st->amend ? lob::request_type::amend
                           : lob::request_type::cancel),
             .side = static_cast<std::uint8_t>(st->ref_sel >> 3U),
             .tif = 0,
             .flags = 0});
      } else {
        if (live.empty()) {
          continue;
        }
        if (const auto* c = std::get_if<cancel_op>(&sub)) {
          const std::size_t idx = pick_live_index(c->ref_sel, live.size());
          const Live entry = live[idx];
          auto& dq = model[entry.instrument][entry.side][entry.price];
          const auto it = std::find_if(
              dq.begin(), dq.end(),
              [&](const model_order& mo) { return mo.id == entry.id; });
          model_total -= it->qty;
          dq.erase(it);
          live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
          t_release(entry.h);
          free_ids.push_back(entry.id);
          e.kind = request_kind::cancel;
          reqs.push_back(
              {.handle = entry.h,
               .owner = 0,
               .reserved0 = 0,
               .instrument = hint_instrument(entry.id, entry.instrument),
               // A cancel's price and side are unused; give them junk (mostly
               // out of range) so process()'s look-ahead clamp is exercised.
               .price = entry.id * 2654435761U,
               .qty = 0,
               .type = static_cast<std::uint8_t>(lob::request_type::cancel),
               .side = static_cast<std::uint8_t>(entry.id >> 3U),
               .tif = 0,
               .flags = 0});
        } else {
          const auto* o = std::get_if<amend_op>(&sub);
          if (!safe) {
            continue;
          }
          const std::size_t idx = pick_live_index(o->ref_sel, live.size());
          const Live entry = live[idx];
          auto& dq = model[entry.instrument][entry.side][entry.price];
          const auto it = std::find_if(
              dq.begin(), dq.end(),
              [&](const model_order& mo) { return mo.id == entry.id; });
          const std::uint32_t qty_cur = it->qty;
          std::uint32_t new_price = entry.price;
          std::uint32_t new_qty = qty_cur;
          if (o->kind_sel == 1 && qty_cur > 1) {
            new_qty = 1U + (o->qty_sel % (qty_cur - 1));
          } else if (o->kind_sel == 2) {
            new_qty = qty_cur + 1U + (o->qty_sel % k_qty_up_jitter);
          } else if (o->kind_sel == 3) {
            new_price = cluster_price(o->price_sel);
            new_qty = o->qty_sel;
          }
          bool want_in_place = new_price == entry.price && new_qty <= qty_cur;
          if (!want_in_place &&
              new_qty > k_u32_max - model_level_total(entry.instrument,
                                                      entry.side, new_price)) {
            new_price = entry.price;
            new_qty = qty_cur;
            want_in_place = true;
          }
          e.kind = request_kind::amend;
          e.in_place = want_in_place;
          e.filled = 0;
          e.remaining = new_qty;
          e.resting_h = entry.h;
          if (want_in_place) {
            model_total -= qty_cur - new_qty;
            it->qty = new_qty;
          } else {
            model_total -= it->qty;
            dq.erase(it);
            auto [fills2, filled2, remaining2, resting2, h2] =
                ref_add(entry.instrument, entry.side, new_price, new_qty,
                        entry.id, false, entry.h);
            e.fills = fills2;
            e.filled = filled2;
            e.remaining = remaining2;
            e.resting_h = h2;  // the same handle, or 0 if filled in full
            // consume_level may have removed other orders from live, so
            // find this one again by id.
            for (std::size_t i = 0; i < live.size(); ++i) {
              if (live[i].id != entry.id) {
                continue;
              }
              if (resting2) {
                live[i].price = new_price;
              } else {
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
              }
              break;
            }
            if (!resting2) {
              free_ids.push_back(entry.id);
            }
          }
          // The request's instrument and side are look-ahead hints, never
          // trusted: send the wrong ones.
          reqs.push_back(
              {.handle = entry.h,
               .owner = 0,
               .reserved0 = 0,
               .instrument = hint_instrument(
                   entry.id >> 2U, (entry.instrument + 1U) % instrument_count),
               .price = new_price,
               .qty = new_qty,
               .type = static_cast<std::uint8_t>(lob::request_type::amend),
               .side = static_cast<std::uint8_t>(entry.side ^ 1U),
               .tif = 0,
               .flags = 0});
        }
      }
      e.total_after = model_total;
      exps.push_back(std::move(e));
    }

    std::vector<fill_t> cur;
    std::size_t calls = 0;
    const auto fill_cb = [&](std::uint32_t rticket, std::uint32_t rowner,
                             std::uint32_t rqty, std::uint32_t rprice,
                             std::uint32_t rleaves) {
      cur.push_back({rticket, rowner, rqty, rprice, rleaves});
    };
    const auto done_cb = [&](std::size_t i,
                             const typename Book::result& res) {
      ASSERT_EQ(i, calls) << "op " << r << " done() out of order";
      ASSERT_LT(i, exps.size());
      ++calls;
      const expected& e = exps[i];
      ASSERT_FALSE(res.rejected) << "op " << r << " req " << i << " rejected";
      ASSERT_EQ(res.stale, e.stale) << "op " << r << " req " << i << " stale";
      ASSERT_EQ(res.filled, e.filled) << "op " << r << " req " << i;
      ASSERT_EQ(res.remaining, e.remaining) << "op " << r << " req " << i;
      ASSERT_EQ(cur, e.fills) << "op " << r << " req " << i << " fills";
      ASSERT_EQ(book.resting_lots(), e.total_after)
          << "op " << r << " req " << i << " resting lots at done()";
      cur.clear();
      ASSERT_EQ(res.resting.value(), e.resting_h)
          << "op " << r << " req " << i << " handle";
    };
    if (as_strided) {
      // 64-byte frames, request 32 bytes in, as behind an Aeron header.
      constexpr std::size_t k_frame = 64;
      constexpr std::size_t k_header = 32;
      std::vector<std::uint64_t> raw((reqs.size() * k_frame / 8) + 8, 0);
      auto* bytes = reinterpret_cast<std::byte*>(raw.data());
      for (std::size_t i = 0; i < reqs.size(); ++i) {
        std::memcpy(bytes + (i * k_frame) + k_header, &reqs[i],
                    sizeof(lob::request));
      }
      book.process(lob::strided_requests(bytes + k_header, k_frame, reqs.size()),
                   fill_cb, done_cb);
    } else {
      book.process(std::span<const lob::request>(reqs), fill_cb, done_cb);
    }
    ASSERT_EQ(calls, reqs.size()) << "op " << r << " done() call count";
  };

  for (std::size_t r = 0; r < ops.size(); ++r) {
    if (const auto* o = std::get_if<add_op>(&ops[r])) {
      std::uint32_t id32;
      if (alloc_id(id32)) {
        const std::uint32_t inst = o->instrument_sel % instrument_count;
        const std::uint8_t side_u8 = o->side_sel & 1U;
        const std::uint32_t price = cluster_price(o->price_sel);
        const std::uint32_t qty = o->qty;
        const bool ioc = o->ioc;
        // add()'s precondition (when it may rest): the level's total after
        // the add must not exceed 0xFFFFFFFF -- checked against the engine's
        // own live total via the level_total() observer, not a shadow copy.
        // Pool exhaustion (nodes or tickets) is no longer a precondition to
        // dodge here: add() reports it via result::rejected.
        if (ioc ||
            qty <= k_u32_max - book.level_total(
                                   inst, static_cast<side_t>(side_u8), price)) {
          std::vector<fill_t> actual_fills;
          const model_order* first = model_first(inst, side_u8, price);
          const bool crosses = first != nullptr;
          const bool no_ticket = t_capacity() == 0;
          // The rule: a resting order that trades is refused iff no ticket is
          // usable now, it is larger than the first order it meets (an equal
          // order fills it exactly and rests nothing), and that first
          // order's ticket is at its last generation (a full table alone is
          // not enough).
          const bool must_reject =
              !ioc && crosses && no_ticket && qty > first->qty &&
              t_gen[static_cast<std::uint32_t>(first->h)] >= k_gen_max;
          // A reject changes nothing, whatever the engine did on the way.
          std::vector<std::uint64_t> before;
          if (no_ticket || book.free_nodes() == 0) {
            before = snapshot();
          }
          const auto res = book.add(
              inst, static_cast<side_t>(side_u8), price, qty, id32,
              [&](std::uint32_t rticket, std::uint32_t rowner,
                  std::uint32_t rqty, std::uint32_t rprice,
                  std::uint32_t rleaves) {
                actual_fills.push_back(
                    {rticket, rowner, rqty, rprice, rleaves});
              },
              ioc ? tif_t::immediate_or_cancel : tif_t::rest);
          ASSERT_TRUE(!res.rejected || !ioc)
              << "op " << r
              << " add() rejected an immediate_or_cancel order, which never "
                 "rests";
          ASSERT_FALSE(res.stale) << "op " << r << " add() reported stale";
          if (crosses) {
            ASSERT_EQ(res.rejected, must_reject)
                << "op " << r << " add() marketable order: reject rule";
          }
          if (res.rejected) {
            // Atomic: no fills, the whole quantity left, nothing changed. The
            // model is not touched (ref_add would trade).
            ASSERT_EQ(res.filled, 0U) << "op " << r << " rejected add filled";
            ASSERT_EQ(res.remaining, qty) << "op " << r << " rejected add";
            ASSERT_EQ(res.resting, handle_t{});
            ASSERT_TRUE(actual_fills.empty())
                << "op " << r << " rejected add called fill";
            ASSERT_EQ(snapshot(), before)
                << "op " << r << " a rejected add changed the engine";
            // A passive order is rejected only for want of a ticket or node
            // (a marketable one is covered by the rule above).
            ASSERT_TRUE(crosses || no_ticket || book.free_nodes() == 0)
                << "op " << r << " add() rejected with room left";
            free_ids.push_back(id32);
          } else {
            auto [ref_fills, ref_filled, ref_remaining, ref_resting, ref_h] =
                ref_add(inst, side_u8, price, qty, id32, ioc, 0);
            ASSERT_EQ(res.filled, ref_filled) << "op " << r << " add() filled";
            ASSERT_EQ(res.remaining, ref_remaining)
                << "op " << r << " add() remaining";
            ASSERT_EQ(actual_fills, ref_fills)
                << "op " << r << " add() fill sequence";
            ASSERT_EQ(res.resting.value(), ref_h)
                << "op " << r << " add() handle (ticket and generation)";
            if (ref_resting) {
              live.push_back({id32, inst, side_u8, price, ref_h});
            } else {
              free_ids.push_back(id32);
            }
          }
        } else {
          free_ids.push_back(id32);
        }
      }
    } else if (const auto* o = std::get_if<cancel_op>(&ops[r])) {
      if (!live.empty()) {
        const std::size_t idx = pick_live_index(o->ref_sel, live.size());
        const Live entry = live[idx];
        ASSERT_TRUE(book.cancel(handle_t{entry.h}))
            << "op " << r << " cancel() of a live handle was refused";
        auto& dq = model[entry.instrument][entry.side][entry.price];
        const auto it = std::find_if(
            dq.begin(), dq.end(),
            [&](const model_order& mo) { return mo.id == entry.id; });
        model_total -= it->qty;
        dq.erase(it);
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
        t_release(entry.h);
        free_ids.push_back(entry.id);
      }
    } else if (const auto* st = std::get_if<stale_op>(&ops[r])) {
      const std::uint64_t h = forge_handle(*st);
      const std::vector<std::uint64_t> before = snapshot();
      if (st->amend) {
        const auto res = book.amend(
            handle_t{h}, cluster_price(st->price_sel),
            1U + (st->qty_sel % k_qty_up_jitter),
            [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                std::uint32_t) { ADD_FAILURE() << "a stale amend filled"; });
        ASSERT_TRUE(res.stale) << "op " << r << " stale amend not refused";
        ASSERT_FALSE(res.rejected);
        ASSERT_EQ(res.resting, handle_t{});
        ASSERT_EQ(res.filled, 0U);
        ASSERT_EQ(res.remaining, 0U);
      } else {
        ASSERT_FALSE(book.cancel(handle_t{h}))
            << "op " << r << " stale cancel not refused";
      }
      ASSERT_EQ(snapshot(), before)
          << "op " << r << " a refused request changed the engine";
    } else if (const auto* o = std::get_if<amend_op>(&ops[r])) {
      if (!live.empty()) {
        const std::size_t idx = pick_live_index(o->ref_sel, live.size());
        const Live entry = live[idx];
        auto& dq = model[entry.instrument][entry.side][entry.price];
        const auto it = std::find_if(
            dq.begin(), dq.end(),
            [&](const model_order& mo) { return mo.id == entry.id; });
        const std::uint32_t qty_cur = it->qty;
        std::uint32_t new_price = entry.price;
        std::uint32_t new_qty = qty_cur;
        if (o->kind_sel == 1 && qty_cur > 1) {
          new_qty = 1U + (o->qty_sel % (qty_cur - 1));
        } else if (o->kind_sel == 2) {
          new_qty = qty_cur + 1U + (o->qty_sel % k_qty_up_jitter);
        } else if (o->kind_sel == 3) {
          new_price = cluster_price(o->price_sel);
          new_qty = o->qty_sel;
        }
        bool want_in_place = new_price == entry.price && new_qty <= qty_cur;
        // Mirrors add()'s own overflow precondition at the destination
        // level (checked against the engine's own live total, not a shadow
        // copy); avoid tripping it rather than risk UB. Pool exhaustion,
        // unlike this, is not a precondition any more -- amend() reports it
        // via result::rejected, exercised below instead of dodged.
        if (!want_in_place) {
          const std::uint64_t dest_total = book.level_total(
              entry.instrument, static_cast<side_t>(entry.side), new_price);
          if (new_qty > k_u32_max - dest_total) {
            new_price = entry.price;
            new_qty = qty_cur;
            want_in_place = true;
          }
        }
        std::vector<fill_t> actual_fills;
        const auto res = book.amend(
            handle_t{entry.h}, new_price, new_qty,
            [&](std::uint32_t rticket, std::uint32_t rowner, std::uint32_t rqty,
                std::uint32_t rprice, std::uint32_t rleaves) {
              actual_fills.push_back({rticket, rowner, rqty, rprice, rleaves});
            });
        ASSERT_FALSE(res.stale)
            << "op " << r << " amend() of a live handle was refused";
        // A reject never follows a fill: after one, the amend's own ticket
        // and a node the match freed guarantee the rest.
        ASSERT_TRUE(!res.rejected || (res.filled == 0 && actual_fills.empty()))
            << "op " << r << " amend() rejected after a fill";
        std::vector<fill_t> ref_fills;
        std::uint32_t ref_filled = 0;
        std::uint32_t ref_remaining = new_qty;
        bool ref_resting = true;
        if (want_in_place) {
          ASSERT_FALSE(res.rejected)
              << "op " << r << " amend() in-place reduce was rejected";
          const std::uint32_t diff = qty_cur - new_qty;
          if (diff != 0) {
            it->qty = new_qty;
            model_total -= diff;
          }
        } else {
          const std::uint32_t removed = it->qty;
          dq.erase(it);
          model_total -= removed;
          auto [fills2, filled2, remaining2, resting2, h2] =
              ref_add(entry.instrument, entry.side, new_price, new_qty,
                      entry.id, res.rejected, entry.h);
          (void)h2;
          // amend() reuses its ticket, so only a full node pool justifies a
          // reject.
          ASSERT_TRUE(!res.rejected || book.free_nodes() == 0)
              << "op " << r << " amend() rejected with free nodes left";
          ref_fills = fills2;
          ref_filled = filled2;
          ref_remaining = remaining2;
          ref_resting = resting2;
        }
        ASSERT_EQ(res.filled, ref_filled) << "op " << r << " amend() filled";
        ASSERT_EQ(res.remaining, ref_remaining)
            << "op " << r << " amend() remaining";
        ASSERT_EQ(actual_fills, ref_fills)
            << "op " << r << " amend() fill sequence";
        if (want_in_place) {
          ASSERT_EQ(res.resting.value(), entry.h)
              << "op " << r << " amend() in-place reduce changed the handle";
        } else if (ref_resting) {
          // A successful cancel-and-readd keeps the handle: same ticket, same
          // generation. The cases where it does not hold, a rejected or
          // fully-filled re-add, are excluded by ref_resting.
          ASSERT_EQ(res.resting.value(), entry.h)
              << "op " << r << " amend() cancel-and-readd changed the handle";
          for (auto& lv : live) {
            if (lv.id == entry.id) {
              lv.price = new_price;
              break;
            }
          }
        } else {
          ASSERT_EQ(res.resting, handle_t{});
          for (std::size_t i = 0; i < live.size(); ++i) {
            if (live[i].id == entry.id) {
              live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
              break;
            }
          }
          free_ids.push_back(entry.id);
        }
      }
    } else {
      ASSERT_NO_FATAL_FAILURE(
          run_block(std::get<block_op>(ops[r]), r, (r % 2U) == 1U));
    }
    ASSERT_EQ(book.resting_lots(), model_total) << "after op " << r;
  }

  // Drain: cancel every remaining live order in a fixed order, then require
  // empty books on both sides of every instrument.
  while (!live.empty()) {
    const std::size_t idx = reverse_drain ? 0 : live.size() - 1;
    const Live entry = live[idx];
    ASSERT_TRUE(book.cancel(handle_t{entry.h}));
    auto& dq = model[entry.instrument][entry.side][entry.price];
    const auto it =
        std::find_if(dq.begin(), dq.end(),
                     [&](const model_order& mo) { return mo.id == entry.id; });
    model_total -= it->qty;
    dq.erase(it);
    live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
    t_release(entry.h);
  }
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0})
      << "resting_lots() after draining every order";
  // Every handle that ever died is still dead, now with nothing live at all.
  for (const std::uint64_t h : graveyard) {
    ASSERT_FALSE(book.cancel(handle_t{h})) << "a dead handle cancelled";
  }
  for (std::uint32_t inst = 0; inst < instrument_count; ++inst) {
    for (const std::uint8_t side_u8 : {k_buy, k_sell}) {
      const std::uint32_t aggressive_price = side_u8 == k_buy ? levels - 1 : 0;
      bool filled_anything = false;
      book.add(
          inst, static_cast<side_t>(side_u8), aggressive_price,
          k_drain_probe_qty, 0U,
          [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
              std::uint32_t) { filled_anything = true; },
          tif_t::immediate_or_cancel);
      ASSERT_FALSE(filled_anything)
          << "add() filled something after draining every order";
    }
  }
}

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): wires run_ops<Policy> (the
// template helper) to its own free function and FUZZ_TEST, once per config;
// the alternative is ten near-identical copy-pasted blocks.
#define RT16_ENGINE_FUZZ_TEST(ConfigType, Name)                     \
  void Name(std::uint32_t instrument_count_sel, bool reverse_drain, \
            const std::vector<op>& ops) {                           \
    run_ops<ConfigType>(instrument_count_sel, reverse_drain, ops);  \
  }                                                                 \
  FUZZ_TEST(RT16EngineFuzz, Name)                                   \
      .WithDomains(fuzztest::InRange<std::uint32_t>(0, 2),          \
                   fuzztest::Arbitrary<bool>(), ops_domain())

RT16_ENGINE_FUZZ_TEST(cfg_default, run_default);
RT16_ENGINE_FUZZ_TEST(cfg_merge_delay1, run_merge_delay1);
RT16_ENGINE_FUZZ_TEST(cfg_merge_delay64, run_merge_delay64);
RT16_ENGINE_FUZZ_TEST(cfg_gen3, run_gen3);
RT16_ENGINE_FUZZ_TEST(cfg_gen1, run_gen1);
RT16_ENGINE_FUZZ_TEST(cfg_gen2_small, run_gen2_small);
RT16_ENGINE_FUZZ_TEST(cfg_tiny_lookahead, run_tiny_lookahead);
RT16_ENGINE_FUZZ_TEST(cfg_small_levels, run_small_levels);
RT16_ENGINE_FUZZ_TEST(cfg_big_levels, run_big_levels);
RT16_ENGINE_FUZZ_TEST(cfg_stats, run_stats);

#undef RT16_ENGINE_FUZZ_TEST

// A queue of ordinary orders several nodes long at one price, then cancels:
// the shape that makes nodes merge. Coverage showed 20 seconds of fuzzing per
// config does not reliably reach a successful merge on its own. cfg_default's
// node_capacity (8) and max_live_orders (96) both comfortably cover this
// queue's peak of 64 live orders in 4 nodes.
TEST(RT16EngineFuzz, QueueThenCancelsMergesNodes) {
  constexpr std::uint32_t k_queue_orders = 64;
  constexpr std::uint32_t k_cancels = 56;
  std::vector<op> ops(k_queue_orders, add_op{.instrument_sel = 0,
                                             .side_sel = 1,
                                             .price_sel = 0,
                                             .qty = 1,
                                             .ioc = false});
  for (std::uint32_t i = 0; i < k_cancels; ++i) {
    ops.emplace_back(cancel_op{k_pick_spread | (i * k_cancel_stride)});
  }
  for (const bool reverse_drain : {false, true}) {
    run_default(0, reverse_drain, ops);
    run_merge_delay1(0, reverse_drain, ops);
    run_merge_delay64(0, reverse_drain, ops);
    run_gen3(0, reverse_drain, ops);
    run_gen2_small(0, reverse_drain, ops);
    run_tiny_lookahead(0, reverse_drain, ops);
    run_small_levels(0, reverse_drain, ops);
    run_big_levels(0, reverse_drain, ops);
  }
}

// Fills every ticket of cfg_gen1 (each at its last generation), then sweeps
// the queue with a marketable resting buy: the model's rule says refuse, and
// the same buy as a smaller order that fits inside the first order is not.
TEST(RT16EngineFuzz, Gen1MarketableSweepWithRetiredTicketsRefused) {
  std::vector<op> ops(12, add_op{.instrument_sel = 0,
                                 .side_sel = 1,
                                 .price_sel = 0,
                                 .qty = 2,
                                 .ioc = false});
  ops.emplace_back(add_op{0, 0, 0, 100, false});  // refused: no ticket
  ops.emplace_back(add_op{0, 0, 0, 1, false});    // inside the first order
  ops.emplace_back(add_op{0, 0, 0, 100, true});   // IOC: fills
  for (const bool reverse_drain : {false, true}) {
    run_gen1(0, reverse_drain, ops);
  }
}

// ------------------------------------------------- directed capacity tests
// Tiny pools, hand-driven rather than fuzzed, so a pool-exhaustion rejection
// (and recovery once something frees up) is exact and repeatable rather than
// left to chance.
struct cfg_one_node : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 1;
  static constexpr std::size_t max_live_orders = 64;
};
// max_live_orders == 3 is exact: the ticket-release check below only bites
// when the three adds spend every ticket.
struct cfg_two_nodes : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 2;
  static constexpr std::size_t max_live_orders = 3;
};
struct cfg_one_ticket : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 64;
  static constexpr std::size_t max_live_orders = 1;
};

TEST(RT16EngineFuzz, RejectsWhenNodePoolIsFull) {
  using engine_t = lob::rt16_engine<cfg_one_node>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto res1 = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(res1.rejected);
  const std::uint64_t lots_before = book.resting_lots();
  const std::uint32_t level1_before =
      book.level_total(0, engine_t::side::sell, 1);
  // A second price level needs a second node; the pool has only one.
  const auto res2 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_TRUE(res2.rejected);
  EXPECT_EQ(res2.filled, 0U);
  EXPECT_EQ(res2.remaining, 1U);
  EXPECT_EQ(res2.resting, engine_t::handle{});
  // A rejected add must leave every bit of state exactly as it was.
  EXPECT_EQ(book.resting_lots(), lots_before);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 1), level1_before);
  // Freeing the one node lets a different level use it.
  book.cancel(res1.resting);
  const auto res3 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(res3.rejected);
  book.cancel(res3.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

TEST(RT16EngineFuzz, RejectsWhenTicketPoolIsFull) {
  using engine_t = lob::rt16_engine<cfg_one_ticket>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto res1 = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(res1.rejected);
  const std::uint64_t lots_before = book.resting_lots();
  // Plenty of node room, but the ticket pool (max_live_orders == 1) is spent.
  const auto res2 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_TRUE(res2.rejected);
  EXPECT_EQ(res2.remaining, 1U);
  EXPECT_EQ(res2.resting, engine_t::handle{});
  EXPECT_EQ(book.resting_lots(), lots_before);
  book.cancel(res1.resting);
  const auto res3 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(res3.rejected);
  EXPECT_EQ(ticket_of(res3.resting), ticket_of(res1.resting))
      << "the only ticket should have been reused";
  EXPECT_EQ(gen_of(res3.resting), gen_of(res1.resting) + 1)
      << "and its generation bumped";
  book.cancel(res3.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// With 1-bit generations a ticket serves one order. After two cancels the
// free list holds only retired tickets and no fresh one is left, so a
// marketable resting order has no usable ticket. It must be refused before it
// matches (the tickets its match frees are retired too); the same order as
// immediate_or_cancel fills.
struct cfg_one_bit_gen : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 4;
  static constexpr std::uint32_t generation_bits = 1;
};

TEST(RT16EngineFuzz, MarketableRestingOrderWithNoTicketRejectedBeforeMatching) {
  using engine_t = lob::rt16_engine<cfg_one_bit_gen>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto a = book.add(0, engine_t::side::sell, 50, 3, 1, noop_fill).resting;
  const auto b = book.add(0, engine_t::side::sell, 51, 2, 2, noop_fill).resting;
  const auto c = book.add(0, engine_t::side::sell, 52, 1, 3, noop_fill).resting;
  const auto d = book.add(0, engine_t::side::sell, 53, 1, 4, noop_fill).resting;
  ASSERT_TRUE(book.cancel(c));
  ASSERT_TRUE(book.cancel(d));
  std::uint32_t fills = 0;
  const auto count = [&](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) { ++fills; };
  const auto res = book.add(0, engine_t::side::buy, 60, 100, 5, count);
  EXPECT_TRUE(res.rejected);
  EXPECT_EQ(res.filled, 0U);
  EXPECT_EQ(res.remaining, 100U);
  EXPECT_EQ(res.resting, engine_t::handle{});
  EXPECT_EQ(fills, 0U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{5});
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 3U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 51), 2U);
  EXPECT_EQ(book.level_total(0, engine_t::side::buy, 60), 0U);
  // An order of exactly the first order's 3 lots fills it whole and has
  // nothing left to rest, so it needs no ticket: it is not refused, and
  // nothing is left resting at 60.
  const auto exact = book.add(0, engine_t::side::buy, 60, 3, 6, count);
  EXPECT_FALSE(exact.rejected);
  EXPECT_FALSE(exact.stale);
  EXPECT_EQ(exact.filled, 3U);
  EXPECT_EQ(exact.remaining, 0U);
  EXPECT_EQ(exact.resting, engine_t::handle{});
  EXPECT_EQ(fills, 1U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 0U);
  EXPECT_EQ(book.level_total(0, engine_t::side::buy, 60), 0U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{2});
  EXPECT_FALSE(book.cancel(a)) << "a was filled in full";
  const auto ioc = book.add(0, engine_t::side::buy, 60, 100, 5, count,
                            engine_t::time_in_force::immediate_or_cancel);
  EXPECT_FALSE(ioc.rejected);
  EXPECT_EQ(ioc.filled, 2U) << "b survived the reject and the exact fill";
  EXPECT_EQ(fills, 2U);
  EXPECT_FALSE(book.cancel(b)) << "b was filled in full";
}

// The same refusal when the first order a marketable add meets is wide (above
// 65,535 lots, held outside the 16-bit running totals). With no usable ticket,
// an add larger than it is refused with nothing changed, one smaller fits
// inside it, and one of exactly its size fills it and rests nothing. Example:
// against a 100,000-lot head, 200,000 is refused, 99,999 fills (1 lot left),
// 2 is refused (more than the 1 left) and 1 fills it.
TEST(RT16EngineFuzz, MarketableAddAgainstWideHeadWithNoTicket) {
  using engine_t = lob::rt16_engine<cfg_one_bit_gen>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto a =
      book.add(0, engine_t::side::sell, 50, 100000, 1, noop_fill).resting;
  const auto b = book.add(0, engine_t::side::sell, 51, 2, 2, noop_fill).resting;
  const auto c = book.add(0, engine_t::side::sell, 52, 1, 3, noop_fill).resting;
  const auto d = book.add(0, engine_t::side::sell, 53, 1, 4, noop_fill).resting;
  ASSERT_TRUE(book.cancel(c));
  ASSERT_TRUE(book.cancel(d));
  std::uint32_t fills = 0;
  const auto count = [&](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) { ++fills; };
  const auto refused_untouched = [&](std::uint32_t qty, std::uint32_t id,
                                     std::uint32_t head_lots) {
    const auto res = book.add(0, engine_t::side::buy, 60, qty, id, count);
    EXPECT_TRUE(res.rejected);
    EXPECT_EQ(res.filled, 0U);
    EXPECT_EQ(res.remaining, qty);
    EXPECT_EQ(res.resting, engine_t::handle{});
    EXPECT_EQ(fills, 0U);
    EXPECT_EQ(book.resting_lots(), std::uint64_t{head_lots} + 2U);
    EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), head_lots);
    EXPECT_EQ(book.level_total(0, engine_t::side::sell, 51), 2U);
    EXPECT_EQ(book.level_total(0, engine_t::side::buy, 60), 0U);
  };
  refused_untouched(200000, 5, 100000);
  const auto inside = book.add(0, engine_t::side::buy, 60, 99999, 6, count);
  EXPECT_FALSE(inside.rejected);
  EXPECT_EQ(inside.filled, 99999U);
  EXPECT_EQ(inside.remaining, 0U);
  EXPECT_EQ(inside.resting, engine_t::handle{});
  EXPECT_EQ(fills, 1U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 1U);
  fills = 0;
  refused_untouched(2, 7, 1);
  const auto exact = book.add(0, engine_t::side::buy, 60, 1, 8, count);
  EXPECT_FALSE(exact.rejected);
  EXPECT_EQ(exact.filled, 1U);
  EXPECT_EQ(exact.remaining, 0U);
  EXPECT_EQ(exact.resting, engine_t::handle{});
  EXPECT_EQ(fills, 1U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 0U);
  EXPECT_FALSE(book.cancel(a)) << "a was filled in full";
  EXPECT_TRUE(book.cancel(b)) << "b survived every refusal";
}

// Every ticket has been handed out, but a cancel left a reusable one on the
// free list (2-bit generations: each ticket serves 3 orders). A marketable
// resting add must be accepted without looking at the first order it meets,
// even though that order holds a ticket on its last generation: the remainder
// takes the ticket on the free list.
struct cfg_reusable_ticket : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 3;
  static constexpr std::uint32_t generation_bits = 2;
};

TEST(RT16EngineFuzz, MarketableAddWithReusableTicketOnFreeListAccepted) {
  using engine_t = lob::rt16_engine<cfg_reusable_ticket>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  // Ticket 0 serves two short-lived orders, so the order that rests at 50
  // holds its last generation (3): once it is freed, ticket 0 is retired.
  const auto x = book.add(0, engine_t::side::sell, 60, 1, 9, noop_fill).resting;
  ASSERT_TRUE(book.cancel(x));
  const auto y = book.add(0, engine_t::side::sell, 60, 1, 9, noop_fill).resting;
  ASSERT_TRUE(book.cancel(y));
  const auto a = book.add(0, engine_t::side::sell, 50, 3, 1, noop_fill).resting;
  ASSERT_EQ(ticket_of(a), 0U);
  ASSERT_EQ(gen_of(a), 3U);
  const auto b = book.add(0, engine_t::side::sell, 51, 2, 2, noop_fill).resting;
  const auto c = book.add(0, engine_t::side::sell, 52, 1, 3, noop_fill).resting;
  ASSERT_TRUE(book.add(0, engine_t::side::sell, 53, 1, 4, noop_fill).rejected)
      << "all three tickets are live";
  ASSERT_TRUE(book.cancel(c));
  std::uint32_t fills = 0;
  const auto count = [&](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) { ++fills; };
  const auto res = book.add(0, engine_t::side::buy, 55, 7, 5, count);
  EXPECT_FALSE(res.rejected);
  EXPECT_EQ(res.filled, 5U);
  EXPECT_EQ(res.remaining, 2U);
  EXPECT_NE(res.resting, engine_t::handle{});
  EXPECT_EQ(fills, 2U);
  EXPECT_FALSE(book.cancel(a)) << "a was filled in full";
  EXPECT_FALSE(book.cancel(b)) << "b was filled in full";
  EXPECT_EQ(book.level_total(0, engine_t::side::buy, 55), 2U);
  EXPECT_TRUE(book.cancel(res.resting));
}

// The same state through the fuzz model with cfg_gen2_small: every ticket
// issued once, then two cancels leave reusable tickets on the free list, and
// a marketable add arrives (the model's rule says accept).
TEST(RT16EngineFuzz, Gen2SmallMarketableAddWithReusableTickets) {
  std::vector<op> ops(12, add_op{.instrument_sel = 0,
                                 .side_sel = 1,
                                 .price_sel = 0,
                                 .qty = 2,
                                 .ioc = false});
  ops.emplace_back(cancel_op{k_pick_spread | 3U});
  ops.emplace_back(cancel_op{k_pick_spread | 10U});
  ops.emplace_back(add_op{0, 0, 0, 100, false});  // sweeps and rests
  ops.emplace_back(add_op{0, 1, 0, 5, false});
  ops.emplace_back(add_op{0, 0, 0, 1, false});
  for (const bool reverse_drain : {false, true}) {
    run_gen2_small(0, reverse_drain, ops);
  }
}

// The level's last node is traded into part way, and then another order
// joins the level. The new order must rest behind the lots that are left, not
// behind what the node held before the trade. Example: one level holds 10,
// 20 and 30. A buy of 15 fills the 10 and takes 5 of the 20, leaving 15 and
// 30 (45 lots). A new 7 then rests behind them and the level holds 52. A
// sweep must report 15, 30 and 7. If the level's note of its last total were
// wrong (say 75 instead of 45), the new order would be reported with the wrong
// size (37 lots instead of 7).
TEST(RT16EngineFuzz, AddAfterPartialFillOfTailNodeRestsBehindWhatIsLeft) {
  using engine_t = lob::rt16_engine<cfg_default>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto h10 = book.add(0, engine_t::side::sell, 50, 10, 1, noop_fill);
  const auto h20 = book.add(0, engine_t::side::sell, 50, 20, 2, noop_fill);
  const auto h30 = book.add(0, engine_t::side::sell, 50, 30, 3, noop_fill);
  ASSERT_FALSE(h10.rejected || h20.rejected || h30.rejected);
  struct fill_rec {
    std::uint32_t owner, qty, leaves;
  };
  std::vector<fill_rec> got;
  const auto record = [&](std::uint32_t, std::uint32_t owner,
                          std::uint32_t qty, std::uint32_t, std::uint32_t leaves) {
    got.push_back({owner, qty, leaves});
  };
  const auto part = book.add(0, engine_t::side::buy, 50, 15, 9, record,
                             engine_t::time_in_force::immediate_or_cancel);
  ASSERT_EQ(part.filled, 15U);
  ASSERT_EQ(got.size(), 2U);
  EXPECT_EQ(got[0].owner, 1U);
  EXPECT_EQ(got[0].qty, 10U);
  EXPECT_EQ(got[0].leaves, 0U);
  EXPECT_EQ(got[1].owner, 2U);
  EXPECT_EQ(got[1].qty, 5U);
  EXPECT_EQ(got[1].leaves, 15U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 45U);
  const auto added = book.add(0, engine_t::side::sell, 50, 7, 4, noop_fill);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 50), 52U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{52});
  got.clear();
  const auto sweep = book.add(0, engine_t::side::buy, 50, 1000, 10, record,
                              engine_t::time_in_force::immediate_or_cancel);
  EXPECT_EQ(sweep.filled, 52U);
  ASSERT_EQ(got.size(), 3U);
  EXPECT_EQ(got[0].owner, 2U);
  EXPECT_EQ(got[0].qty, 15U);
  EXPECT_EQ(got[1].owner, 3U);
  EXPECT_EQ(got[1].qty, 30U);
  EXPECT_EQ(got[2].owner, 4U);
  EXPECT_EQ(got[2].qty, 7U);
  EXPECT_EQ(got[2].leaves, 0U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

// free_nodes() on a cold pool, after both nodes are touched, and after one
// empties back onto the free list.
TEST(RT16EngineFuzz, FreeNodesTracksPoolAndFreeList) {
  using engine_t = lob::rt16_engine<cfg_two_nodes>;
  engine_t book(1);
  EXPECT_EQ(book.free_nodes(), engine_t::node_capacity)
      << "cold pool: nothing allocated yet";
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto a = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(a.rejected);
  EXPECT_EQ(book.free_nodes(), engine_t::node_capacity - 1);
  const auto b = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(b.rejected);
  EXPECT_EQ(book.free_nodes(), 0U) << "both nodes touched, free list empty";

  // A third level needs a node that neither touched node has spare capacity
  // for: rejected, matching free_nodes() == 0.
  const auto c = book.add(0, engine_t::side::sell, 2, 1, 3, noop_fill);
  ASSERT_TRUE(c.rejected);
  EXPECT_EQ(book.free_nodes(), 0U);

  // a's node holds only a's order; cancelling it empties the node back onto
  // the free list.
  book.cancel(a.resting);
  EXPECT_EQ(book.free_nodes(), 1U)
      << "a's emptied node is back on the free list";

  const auto d = book.add(0, engine_t::side::sell, 2, 1, 3, noop_fill);
  ASSERT_FALSE(d.rejected)
      << "the freed node should let a new level's add succeed";
  EXPECT_EQ(book.free_nodes(), 0U);

  book.cancel(b.resting);
  book.cancel(d.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  EXPECT_EQ(book.free_nodes(), engine_t::node_capacity);
}

// amend()'s cancel-and-readd follows the same rule as add(): node 0 starts
// with two orders (so cancelling one leaves it allocated, not freed) and
// node 1 holds a third, spending the whole 2-node pool. Amending one of
// node 0's orders to a third price needs a fresh node there is none of.
TEST(RT16EngineFuzz, AmendRejectsAndReleasesTicketWhenPoolIsFull) {
  using engine_t = lob::rt16_engine<cfg_two_nodes>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto a = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(a.rejected);
  const auto b = book.add(0, engine_t::side::sell, 0, 1, 2, noop_fill);
  ASSERT_FALSE(b.rejected);
  const auto c = book.add(0, engine_t::side::sell, 1, 1, 3, noop_fill);
  ASSERT_FALSE(c.rejected);
  const std::uint64_t lots_before = book.resting_lots();

  const auto amended = book.amend(a.resting, 2, 1, noop_fill);
  ASSERT_TRUE(amended.rejected);
  EXPECT_EQ(amended.resting, engine_t::handle{});
  EXPECT_EQ(book.resting_lots(), lots_before - 1)
      << "a's lot is gone: cancelled by the amend, not re-rested anywhere";
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 2), 0U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 0), 1U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 1), 1U);

  // The rejected amend must have released a's ticket, not leaked it: with
  // max_live_orders == 3 and b and c still live, this add (which fits node
  // 0's tail, needing no fresh node) succeeds only on that ticket.
  const auto d = book.add(0, engine_t::side::sell, 0, 1, 4, noop_fill);
  ASSERT_FALSE(d.rejected) << "the rejected amend leaked its ticket";
  EXPECT_EQ(ticket_of(d.resting), ticket_of(a.resting))
      << "a's released ticket should be the one reused";
  EXPECT_EQ(gen_of(d.resting), gen_of(a.resting) + 1);
  book.cancel(d.resting);

  book.cancel(b.resting);
  book.cancel(c.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// process() prefetches ahead for every request type, including adds (handle
// 0) and cancels of tickets freed earlier in the same block. Blocks of
// 0, 1, 2, 5, 9 and 33 requests walk every look-ahead tail under ASan.
TEST(RT16EngineFuzz, ProcessBlockSizes) {
  const add_op make_add{.instrument_sel = 0,
                        .side_sel = 1,
                        .price_sel = 0,
                        .qty = 1,
                        .ioc = false};
  for (const std::size_t n : {0U, 1U, 2U, 5U, 9U, 33U}) {
    std::vector<op> ops(40, make_add);
    block_op adds;
    for (std::size_t i = 0; i < n; ++i) {
      adds.reqs.emplace_back(make_add);
    }
    block_op cancels;
    for (std::size_t i = 0; i < n; ++i) {
      cancels.reqs.emplace_back(cancel_op{static_cast<std::uint32_t>(
          k_pick_spread | (i * k_cancel_stride))});
    }
    block_op mixed;
    for (std::size_t i = 0; i < n; ++i) {
      mixed.reqs.emplace_back(
          i % 3 == 0 ? sub_op{make_add}
                     : (i % 3 == 1 ? sub_op{cancel_op{static_cast<std::uint32_t>(
                                         k_pick_spread | (i * 5))}}
                                   : sub_op{amend_op{.ref_sel = 3,
                                                     .kind_sel = 3,
                                                     .qty_sel = 4,
                                                     .price_sel = 9}}));
    }
    ops.emplace_back(adds);
    ops.emplace_back(cancels);
    ops.emplace_back(mixed);
    ops.emplace_back(cancels);
    run_default(0, false, ops);
    run_default(1, true, ops);
    run_merge_delay1(0, false, ops);
    run_merge_delay64(0, true, ops);
    run_gen3(0, false, ops);
    run_gen1(0, true, ops);
    run_tiny_lookahead(0, true, ops);
    run_small_levels(0, false, ops);
    run_big_levels(0, true, ops);
  }
}

// The two block views agree with the layout the matcher relies on.
static_assert(std::ranges::random_access_range<lob::strided_requests>);
static_assert(std::ranges::sized_range<lob::strided_requests>);
static_assert(std::same_as<std::ranges::range_reference_t<lob::strided_requests>,
                           const lob::request&>);
static_assert(std::ranges::random_access_range<std::span<const lob::request>>);

TEST(RT16EngineFuzz, StridedRequestsWalksFrames) {
  constexpr std::size_t k_frame = 64;
  std::vector<std::uint64_t> raw(8 * k_frame / 8, 0);
  auto* bytes = reinterpret_cast<std::byte*>(raw.data());
  for (std::uint32_t i = 0; i < 8; ++i) {
    lob::request q{};
    q.qty = 100 + i;
    std::memcpy(bytes + (i * k_frame) + 32, &q, sizeof(q));
  }
  const lob::strided_requests v(bytes + 32, k_frame, 8);
  ASSERT_EQ(v.size(), std::size_t{8});
  std::uint32_t expect = 100;
  for (const lob::request& q : v) {
    EXPECT_EQ(q.qty, expect++);
  }
  EXPECT_EQ(v[3].qty, 103U);
  EXPECT_EQ(v.end() - v.begin(), 8);
  auto it = v.begin();
  EXPECT_EQ((it++)->qty, 100U);
  EXPECT_EQ((it--)->qty, 101U);
  EXPECT_EQ((--(it += 5))->qty, 104U);
  EXPECT_EQ((2 + it)->qty, 106U);
  EXPECT_EQ((it - 4)->qty, 100U);
  EXPECT_EQ((it -= 1)->qty, 103U);
  EXPECT_TRUE(v.begin() < it);
  EXPECT_FALSE(it < v.begin());
  EXPECT_TRUE(it != v.end());
}

// T1: amend()'s in-place reduce refreshes the tail cache with a branch-free
// select (rt16_engine.hpp:299); both operators there only matter when the
// amended node is the level's tail. Phase 1: the node is the level's only
// node, so it is the tail. Phase 2: two nodes; the amended order is in the
// non-tail one, so the cache must be left alone.
TEST(RT16EngineFuzz, AmendDownAtTailRefreshesTailCache) {
  constexpr std::uint32_t k_price = 0;  // cluster_price(0) is deterministic
  std::vector<op> ops1 = {
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 5,
             .ioc = false},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 7,
             .ioc = false},
      // pick_live_index(1, 2): b=0, a=1 -> idx = 1 % 2 == 1, the tail order.
      amend_op{.ref_sel = 1, .kind_sel = 1, .qty_sel = 0, .price_sel = 0},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 10,
             .ioc = false},
  };
  run_default(0, false, ops1);
  run_default(0, true, ops1);

  std::vector<op> ops2;
  for (std::uint32_t i = 0; i < 17; ++i) {
    ops2.push_back(add_op{.instrument_sel = 0,
                          .side_sel = 1,
                          .price_sel = k_price,
                          .qty = 2,
                          .ioc = false});
  }
  // pick_live_index(65537, 17): b=1, a=1 -> idx = 17-1-(1%4) = 15, the last
  // slot of the first (non-tail) node.
  ops2.push_back(
      amend_op{.ref_sel = 65537, .kind_sel = 1, .qty_sel = 0, .price_sel = 0});
  ops2.push_back(add_op{.instrument_sel = 0,
                        .side_sel = 1,
                        .price_sel = k_price,
                        .qty = 3,
                        .ioc = false});
  run_default(0, false, ops2);
  run_default(0, true, ops2);
}

// T2: dropping a level's tail node must refresh the cache from the new
// tail's own last slot, not an off-by-one neighbour (rt16_engine.hpp:649).
// 17 orders fill node A (16) and start node B (1, the tail). Cancelling an
// early order in A leaves it short of full; cancelling B's lone order drops
// B and must re-derive the cache from A's current last slot.
TEST(RT16EngineFuzz, DropOfTailNodeRefreshesCache) {
  constexpr std::uint32_t k_price = 0;
  std::vector<op> ops;
  for (std::uint32_t i = 0; i < 17; ++i) {
    ops.push_back(add_op{.instrument_sel = 0,
                         .side_sel = 1,
                         .price_sel = k_price,
                         .qty = 1,
                         .ioc = false});
  }
  // pick_live_index(0, 17): b=0, a=0 -> idx = 0, node A's first slot.
  ops.push_back(cancel_op{0});
  // pick_live_index(65536, 16): b=1, a=0 -> idx = 16-1-0 = 15, the last live
  // order, which is node B's lone one.
  ops.push_back(cancel_op{65536});
  ops.push_back(add_op{.instrument_sel = 0,
                       .side_sel = 1,
                       .price_sel = k_price,
                       .qty = 1,
                       .ioc = false});
  run_default(0, false, ops);
  run_default(0, true, ops);
}

// T3: cancel_located()'s branch-free tail-cache update after a node survives
// a cancel (rt16_engine.hpp:788). Two orders, one node (the level's tail);
// cancelling the first leaves the node alive with one order, so the cache
// must be refreshed from it, not left stale.
TEST(RT16EngineFuzz, CancelAtTailRefreshesCache) {
  constexpr std::uint32_t k_price = 0;
  std::vector<op> ops = {
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 4,
             .ioc = false},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 6,
             .ioc = false},
      // pick_live_index(0, 2): b=0, a=0 -> idx = 0, the first order.
      cancel_op{0},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 9,
             .ioc = false},
  };
  run_default(0, false, ops);
  run_default(0, true, ops);
}

// T4: match()'s multi-order sweep loop and its per-slot fill quantity
// (rt16_engine.hpp:978, 980). Three resting sells (5, 3, 10) at one price,
// then a crossing IOC buy for 9: must fill 5, then 3, then 1 of the 10,
// leaving 9 resting. run_ops()'s reference model checks the exact fill
// sequence.
TEST(RT16EngineFuzz, PartialSweepFillsInOrder) {
  constexpr std::uint32_t k_price = 0;  // same cluster_price() for both sides
  std::vector<op> ops = {
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 5,
             .ioc = false},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 3,
             .ioc = false},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 10,
             .ioc = false},
      add_op{.instrument_sel = 0,
             .side_sel = 0,
             .price_sel = k_price,
             .qty = 9,
             .ioc = true},
  };
  run_default(0, false, ops);
  run_default(0, true, ops);
}

// T5: the u16 running-total boundary in rest_order() (max_node_total ==
// 65535) -- whether a second add joins the tail node or needs a fresh one
// (rt16_engine.hpp:677, 691), and whether a lone order right at the limit is
// wrongly classified wide (726).
TEST(RT16EngineFuzz, QuantityBoundaryAtTailLimit) {
  using engine_t = lob::rt16_engine<cfg_default>;
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};

  // 65535 then 1: the pair overflows the u16 total, so the second add must
  // start a fresh node.
  {
    engine_t book(1);
    const auto a = book.add(0, engine_t::side::sell, 0, 65535, 1, noop_fill);
    ASSERT_FALSE(a.rejected);
    EXPECT_EQ(book.node_high_water(), 1U);
    const auto b = book.add(0, engine_t::side::sell, 0, 1, 2, noop_fill);
    ASSERT_FALSE(b.rejected);
    EXPECT_EQ(book.node_high_water(), 2U)
        << "65535 + 1 exceeds the u16 total; needs a fresh node";
    book.cancel(a.resting);
    book.cancel(b.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // 65000 then 535: the pair lands exactly on the limit, so the second add
  // joins the same node.
  {
    engine_t book(1);
    const auto a = book.add(0, engine_t::side::sell, 0, 65000, 1, noop_fill);
    ASSERT_FALSE(a.rejected);
    EXPECT_EQ(book.node_high_water(), 1U);
    const auto b = book.add(0, engine_t::side::sell, 0, 535, 2, noop_fill);
    ASSERT_FALSE(b.rejected);
    EXPECT_EQ(book.node_high_water(), 1U)
        << "65000 + 535 == 65535 exactly; fits the tail node";
    book.cancel(a.resting);
    book.cancel(b.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // A lone order at exactly the u16 limit must not be classified wide: once
  // amended down, a later add at the same price should still join its node.
  {
    engine_t book(1);
    const auto a = book.add(0, engine_t::side::sell, 0, 65535, 1, noop_fill);
    ASSERT_FALSE(a.rejected);
    const auto amended = book.amend(a.resting, 0, 1000, noop_fill);
    ASSERT_FALSE(amended.rejected);
    EXPECT_EQ(book.node_high_water(), 1U);
    const auto b = book.add(0, engine_t::side::sell, 0, 10, 2, noop_fill);
    ASSERT_FALSE(b.rejected);
    EXPECT_EQ(book.node_high_water(), 1U)
        << "65535 must not be classified wide, or the cache goes stale and "
           "the next add needlessly allocates a fresh node";
    book.cancel(amended.resting);
    book.cancel(b.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// Small merge_delay so a directed test can walk through every tick.
struct cfg_merge_delay4 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 4;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 64;
};

// T6: the deferred-merge ring's due check (rt16_engine.hpp:591, both
// operators), its scheduling trigger (800, 801, 802), and that every
// cancel_located() exit path advances the ring exactly once (766, 794, 822).
TEST(RT16EngineFuzz, MergeFiresExactlyAtDelay) {
  using engine_t = lob::rt16_engine<cfg_merge_delay4>;
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};

  // Positive arm: 16 orders at one price (node A), 1 more starts node B.
  // Cancelling 8 of A's orders brings its count to 8 (merge_trigger_half),
  // scheduling a merge due merge_delay cancels/amends later.
  {
    engine_t book(1);
    std::vector<engine_t::handle> a_handles;
    for (std::uint32_t i = 0; i < 16; ++i) {
      const auto res = book.add(0, engine_t::side::sell, 10, 1, i, noop_fill);
      ASSERT_FALSE(res.rejected);
      a_handles.push_back(res.resting);
    }
    const auto b = book.add(0, engine_t::side::sell, 10, 1, 100, noop_fill);
    ASSERT_FALSE(b.rejected);
    // A wide order and a lone small order, each alone at its own price, so
    // cancelling them later exercises the wide-drop and count==1-drop exit
    // paths without disturbing node A or B.
    const auto wide =
        book.add(0, engine_t::side::sell, 20, 100000, 101, noop_fill);
    ASSERT_FALSE(wide.rejected);
    const auto lone = book.add(0, engine_t::side::sell, 30, 1, 102, noop_fill);
    ASSERT_FALSE(lone.rejected);
    // Node C: a full node at another price, so cancelling two of its orders
    // (16 -> 14) triggers nothing and drops nothing.
    std::vector<engine_t::handle> c_handles;
    for (std::uint32_t i = 0; i < 16; ++i) {
      const auto res =
          book.add(0, engine_t::side::sell, 40, 1, 200 + i, noop_fill);
      ASSERT_FALSE(res.rejected);
      c_handles.push_back(res.resting);
    }

    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(a_handles[i]);
    }
    const std::size_t free_before = book.free_nodes();

    // Only cancels advance the merge ring. Four more, none touching node A:
    // a wide cancel and a count==1 cancel (each drops its own node), then two
    // ordinary cancels. An amend that changes nothing must not advance it.
    book.cancel(wide.resting);
    EXPECT_EQ(book.free_nodes(), free_before + 1) << "1 of 4: wide drop only";
    book.cancel(lone.resting);
    EXPECT_EQ(book.free_nodes(), free_before + 2) << "2 of 4: lone drop only";
    const auto noop = book.amend(b.resting, 10, 1, noop_fill);
    ASSERT_FALSE(noop.rejected);
    book.cancel(c_handles[0]);
    EXPECT_EQ(book.free_nodes(), free_before + 2) << "3 of 4: not due yet";
    book.cancel(c_handles[1]);
    EXPECT_EQ(book.free_nodes(), free_before + 3)
        << "due on the 4th cancel: node A merges into node B";

    for (std::uint32_t i = 2; i < 16; ++i) {
      book.cancel(c_handles[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(a_handles[i]);
    }
    book.cancel(b.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // Negative arm: cancelling one order from a full node (16 -> 15) is not a
  // merge trigger, so merge_delay further cancels must not free a node. The
  // further cancels come from a second full node (16 -> 12, no trigger).
  {
    engine_t book(1);
    std::vector<engine_t::handle> handles;
    std::vector<engine_t::handle> others;
    for (std::uint32_t i = 0; i < 16; ++i) {
      const auto res = book.add(0, engine_t::side::sell, 10, 1, i, noop_fill);
      ASSERT_FALSE(res.rejected);
      handles.push_back(res.resting);
      const auto other =
          book.add(0, engine_t::side::sell, 20, 1, 200 + i, noop_fill);
      ASSERT_FALSE(other.rejected);
      others.push_back(other.resting);
    }

    book.cancel(handles[0]);  // 16 -> 15: not half
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < cfg_merge_delay4::merge_delay; ++i) {
      book.cancel(others[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before)
        << "15 is not a merge trigger; nothing should have been scheduled";

    for (std::uint32_t i = 1; i < 16; ++i) {
      book.cancel(handles[i]);
    }
    for (std::uint32_t i = cfg_merge_delay4::merge_delay; i < 16; ++i) {
      book.cancel(others[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// Adds `count` orders at `price`: the first count-1 are qty 1 (cancelled by
// the caller to reach a trigger count), the last is qty `last_qty`, so the
// node's post-cancel total is exactly (count - 1) + last_qty.
template <class Book>
static std::vector<typename Book::handle> fill_node(Book& book,
                                                    std::uint32_t price,
                                                    std::uint32_t count,
                                                    std::uint32_t last_qty,
                                                    std::uint32_t id_base) {
  std::vector<typename Book::handle> h;
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  for (std::uint32_t i = 0; i + 1 < count; ++i) {
    const auto res =
        book.add(0, Book::side::sell, price, 1, id_base + i, noop_fill);
    EXPECT_FALSE(res.rejected);
    h.push_back(res.resting);
  }
  const auto last = book.add(0, Book::side::sell, price, last_qty,
                             id_base + count, noop_fill);
  EXPECT_FALSE(last.rejected);
  h.push_back(last.resting);
  return h;
}

// With cfg_merge_delay1 a merge scheduled by one cancel runs at the start of
// the next cancel or amend. A same-price, same-quantity amend of a live order
// changes nothing and does not advance the ring, so it runs the due merge and
// no more. `h` must name a live order of quantity `qty` at `price`.
template <class Book>
static void run_due_merge(Book& book, typename Book::handle h,
                          std::uint32_t price, std::uint32_t qty) {
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto res = book.amend(h, price, qty, noop_fill);
  EXPECT_FALSE(res.rejected);
  EXPECT_FALSE(res.stale);
}

// T7: merge_node()'s count and total boundaries, into prev (838, 839 x3)
// and into next (861, 862, 863 x3), including a refusal when the sums
// exceed either cap and a prev that is full so the merge goes to next.
TEST(RT16EngineFuzz, MergeBoundaries) {
  using engine_t = lob::rt16_engine<cfg_merge_delay1>;
  constexpr std::uint32_t k_price = 10;

  // Merge into prev at the exact boundary: counts 8 + 8 == 16, totals
  // 5535 + 60000 == 65535.
  {
    engine_t book(1);
    // 16 orders fill node A, 16 more start node B.
    auto a = fill_node(book, k_price, 16, 5528, 0);
    auto b = fill_node(book, k_price, 16, 59993, 100);
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(a[i]);
    }
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(b[i]);
    }
    run_due_merge(book, a[8], k_price, 1);
    EXPECT_EQ(book.free_nodes(), free_before + 1)
        << "node B (8 orders, total 60000) should merge into node A (8 "
           "orders, total 5535): 16 <= 16 and 65535 <= 65535";
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(a[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(b[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // Totals exceed the cap even though counts fit: must not merge.
  {
    engine_t book(1);
    auto a = fill_node(book, k_price, 16, 59993, 0);   // 8 remain, total 60000
    auto b = fill_node(book, k_price, 16, 9993, 100);  // 8 remain, total 10000
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(a[i]);
    }
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(b[i]);
    }
    run_due_merge(book, a[8], k_price, 1);
    EXPECT_EQ(book.free_nodes(), free_before)
        << "60000 + 10000 > 65535; node B must stay separate";
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(a[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(b[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // Prev is full (can never take the merge), so it goes to next instead, at
  // next's exact boundary: counts 8 + 8 == 16, totals 5535 + 60000 == 65535.
  {
    engine_t book(1);
    auto full = fill_node(book, k_price, 16, 1, 0);       // stays full
    auto trig = fill_node(book, k_price, 16, 5528, 100);  // triggers at 8
    auto nxt = fill_node(book, k_price, 8, 59993, 200);   // 8, total 60000
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(trig[i]);
    }
    run_due_merge(book, full[0], k_price, 1);
    EXPECT_EQ(book.free_nodes(), free_before + 1)
        << "node 'full' (16) cannot take the merge; 'trig' (8, total 5535) "
           "should merge into 'nxt' (8, total 60000) instead";
    for (std::uint32_t i = 0; i < 16; ++i) {
      book.cancel(full[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(trig[i]);
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(nxt[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// T8: merging a node into next refreshes the level's tail cache when next
// is itself the tail (rt16_engine.hpp:884, 885); otherwise a later add uses
// a stale cache and corrupts the merged node's tags.
TEST(RT16EngineFuzz, MergeIntoTailNextRefreshesCache) {
  using engine_t = lob::rt16_engine<cfg_merge_delay1>;
  constexpr std::uint32_t k_price = 10;
  engine_t book(1);
  auto trig = fill_node(book, k_price, 16, 1, 0);   // triggers at count 8
  auto tail = fill_node(book, k_price, 4, 1, 100);  // the level's tail node

  const std::size_t free_before = book.free_nodes();
  for (std::uint32_t i = 0; i < 8; ++i) {
    book.cancel(trig[i]);
  }
  run_due_merge(book, tail[0], k_price, 1);
  EXPECT_EQ(book.free_nodes(), free_before + 1)
      << "trig (8 remaining) should merge into tail (4), which is the "
         "level's tail node";

  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto added =
      book.add(0, engine_t::side::sell, k_price, 3, 999, noop_fill);
  ASSERT_FALSE(added.rejected);

  for (std::uint32_t i = 8; i < 16; ++i) {
    book.cancel(trig[i]);
  }
  for (std::uint32_t i = 0; i < 4; ++i) {
    book.cancel(tail[i]);
  }
  book.cancel(added.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// T9: own_level_index()'s instrument-to-book multiply (rt16_engine.hpp:425).
// An order on instrument 1 must not show up on instrument 0's book.
TEST(RT16EngineFuzz, LevelTotalIsolatesInstrument) {
  using engine_t = lob::rt16_engine<cfg_default>;
  engine_t book(2);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto res = book.add(1, engine_t::side::sell, 0, 7, 1, noop_fill);
  ASSERT_FALSE(res.rejected);
  EXPECT_EQ(book.level_total(1, engine_t::side::sell, 0), 7U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 0), 0U);
  book.cancel(res.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

}  // namespace

// Tail-cache and merge mistakes that cost only an extra node, or a merge
// that should not happen: invisible to fills, visible in node counts.
TEST(RT16EngineFuzz, TailCacheAndMergeKeepNodeCounts) {
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  constexpr std::uint32_t k_price = 10;

  // Reducing or cancelling an order in a non-tail node must leave the tail's
  // cache alone, so the next add still fits the tail.
  {
    using engine_t = lob::rt16_engine<cfg_default>;
    engine_t book(1);
    constexpr std::uint32_t k_orders = 17;  // a full node, then the tail
    constexpr std::uint32_t k_qty = 2;
    std::vector<engine_t::handle> h;
    for (std::uint32_t i = 0; i < k_orders; ++i) {
      h.push_back(
          book.add(0, engine_t::side::sell, k_price, k_qty, i, noop_fill)
              .resting);
    }
    ASSERT_EQ(book.node_high_water(), 2U);
    ASSERT_FALSE(book.amend(h[0], k_price, k_qty - 1, noop_fill).rejected);
    h.push_back(
        book.add(0, engine_t::side::sell, k_price, k_qty, k_orders, noop_fill)
            .resting);
    EXPECT_EQ(book.node_high_water(), 2U) << "the add fits the tail";
    // Likewise a cancel in the non-tail node (16 -> 15, no merge trigger).
    book.cancel(h[1]);
    h.erase(h.begin() + 1);
    h.push_back(book.add(0, engine_t::side::sell, k_price, k_qty, k_orders + 1,
                         noop_fill)
                    .resting);
    EXPECT_EQ(book.node_high_water(), 2U) << "the add still fits the tail";
    for (const auto x : h) {
      book.cancel(x);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // Cancelling from the tail lowers its cached total: 10000 + 30000, cancel
  // the 10000, and a 20000 add fits (50000), where a raised total (70000)
  // would not.
  {
    using engine_t = lob::rt16_engine<cfg_default>;
    engine_t book(1);
    constexpr std::uint32_t k_small = 10000;
    constexpr std::uint32_t k_big = 30000;
    constexpr std::uint32_t k_next = 20000;
    const auto a =
        book.add(0, engine_t::side::sell, k_price, k_small, 0, noop_fill);
    const auto b =
        book.add(0, engine_t::side::sell, k_price, k_big, 1, noop_fill);
    book.cancel(a.resting);
    const auto c =
        book.add(0, engine_t::side::sell, k_price, k_next, 2, noop_fill);
    EXPECT_EQ(book.node_high_water(), 1U) << "30000 + 20000 fits one node";
    book.cancel(b.resting);
    book.cancel(c.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // A merge into next must respect the total cap: node A (8 orders, total
  // 10000 after cancels) must not merge into node B (one order of 60000).
  {
    using engine_t = lob::rt16_engine<cfg_merge_delay1>;
    engine_t book(1);
    constexpr std::uint32_t k_full = 16;
    constexpr std::uint32_t k_cancelled = 8;
    constexpr std::uint32_t k_a_last = 9993;  // 7 ones + 9993 = 10000
    constexpr std::uint32_t k_b_qty = 60000;
    auto a = fill_node(book, k_price, k_full, k_a_last, 0);
    auto b = fill_node(book, k_price, 1, k_b_qty, 100);
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < k_cancelled; ++i) {
      book.cancel(a[i]);
    }
    run_due_merge(book, a[8], k_price, 1);
    EXPECT_EQ(book.free_nodes(), free_before)
        << "10000 + 60000 exceeds a node's 65535 cap: no merge";
    for (std::uint32_t i = k_cancelled; i < k_full; ++i) {
      book.cancel(a[i]);
    }
    book.cancel(b[0]);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// --------------------------------------------- directed generation tests
// Stale handles, one case at a time. A refused request must change nothing:
// no fills, same resting lots, level totals, free nodes and node high-water
// mark -- and the next add must get the ticket it would have got anyway.
namespace {

struct cfg_gen_default : cfg_default {};  // node_capacity 8, 96 tickets, 32 bits
// Three tickets, three generations each (1 bit would be 1): wrap and retire.
struct cfg_gen3_tiny : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 4;
  static constexpr std::size_t max_live_orders = 3;
  static constexpr std::uint32_t generation_bits = 3;
};

template <class E>
struct engine_state {
  std::uint64_t lots;
  std::size_t free_nodes;
  std::size_t high_water;
  std::uint64_t level_sell_10;
  std::uint64_t level_sell_11;
  bool operator==(const engine_state&) const = default;
};
template <class E>
engine_state<E> state_of(const E& e) {
  return {e.resting_lots(), e.free_nodes(), e.node_high_water(),
          e.level_total(0, E::side::sell, 10),
          e.level_total(0, E::side::sell, 11)};
}

const auto k_no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {
  ADD_FAILURE() << "unexpected fill";
};

// h names no live order: cancel and amend refuse it, with no fill and no
// change to the engine, through direct calls and through process().
template <class E>
void expect_stale(E& e, std::uint64_t value, const char* what) {
  SCOPED_TRACE(what);
  const typename E::handle h{value};
  const auto before = state_of(e);
  EXPECT_FALSE(e.cancel(h));
  EXPECT_EQ(state_of(e), before);
  const auto am = e.amend(h, 10, 3, k_no_fills);
  EXPECT_TRUE(am.stale);
  EXPECT_FALSE(am.rejected);
  EXPECT_EQ(am.resting, typename E::handle{});
  EXPECT_EQ(am.filled, 0U);
  EXPECT_EQ(am.remaining, 0U);
  EXPECT_EQ(state_of(e), before);
  // The same two requests in a block, with junk-free hints.
  lob::request reqs[2] = {};
  reqs[0].type = static_cast<std::uint8_t>(lob::request_type::cancel);
  reqs[0].handle = value;
  reqs[1].type = static_cast<std::uint8_t>(lob::request_type::amend);
  reqs[1].handle = value;
  reqs[1].price = 10;
  reqs[1].qty = 3;
  int dones = 0;
  e.process(std::span<const lob::request>(reqs), k_no_fills,
            [&](std::size_t, const typename E::result& r) {
              ++dones;
              EXPECT_TRUE(r.stale);
              EXPECT_FALSE(r.rejected);
              EXPECT_EQ(r.resting, typename E::handle{});
              EXPECT_EQ(r.filled, 0U);
              EXPECT_EQ(r.remaining, 0U);
            });
  EXPECT_EQ(dones, 2);
  EXPECT_EQ(state_of(e), before);
}

template <class E>
std::uint64_t make_handle(std::uint32_t ticket, std::uint32_t gen) {
  return (static_cast<std::uint64_t>(gen) << 32U) | ticket;
}

TEST(RT16EngineGenerations, StaleAfterFullFill) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills);
  ASSERT_FALSE(a.rejected);
  std::vector<std::array<std::uint32_t, 5>> fills;
  const auto rec = [&](std::uint32_t t, std::uint32_t o, std::uint32_t q,
                       std::uint32_t p, std::uint32_t l) {
    fills.push_back({t, o, q, p, l});
  };
  // A partial fill leaves the order live...
  book.add(0, E::side::buy, 10, 2, 9, rec, E::time_in_force::immediate_or_cancel);
  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0], (std::array<std::uint32_t, 5>{ticket_of(a.resting), 1, 2, 10, 3}));
  EXPECT_FALSE(book.amend(a.resting, 10, 2, k_no_fills).stale);
  // ...a full one kills the handle.
  book.add(0, E::side::buy, 10, 2, 9, rec, E::time_in_force::immediate_or_cancel);
  ASSERT_EQ(fills.size(), 2U);
  EXPECT_EQ(fills[1], (std::array<std::uint32_t, 5>{ticket_of(a.resting), 1, 2, 10, 0}));
  expect_stale(book, a.resting.value(), "after a full fill");
}

TEST(RT16EngineGenerations, StaleAfterCancelAndDoubleCancel) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills);
  const auto b = book.add(0, E::side::sell, 11, 4, 2, k_no_fills);
  EXPECT_TRUE(book.cancel(a.resting));
  expect_stale(book, a.resting.value(), "after cancel");
  EXPECT_FALSE(book.cancel(a.resting)) << "double cancel";
  EXPECT_EQ(book.resting_lots(), 4U);
  EXPECT_EQ(book.level_total(0, E::side::sell, 11), 4U);
  EXPECT_TRUE(book.cancel(b.resting));
}

TEST(RT16EngineGenerations, StaleAfterAmendReaddFillsInFull) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto buy = book.add(0, E::side::buy, 10, 5, 1, k_no_fills);
  const auto sell = book.add(0, E::side::sell, 11, 5, 2, k_no_fills);
  ASSERT_FALSE(buy.rejected || sell.rejected);
  std::uint32_t filled_qty = 0;
  // Moving the sell down to 10 crosses the buy and fills it completely.
  const auto am = book.amend(sell.resting, 10, 5,
                             [&](std::uint32_t t, std::uint32_t o,
                                 std::uint32_t q, std::uint32_t, std::uint32_t l) {
                               EXPECT_EQ(t, ticket_of(buy.resting));
                               EXPECT_EQ(o, 1U);
                               EXPECT_EQ(l, 0U);
                               filled_qty += q;
                             });
  EXPECT_FALSE(am.stale);
  EXPECT_EQ(am.filled, 5U);
  EXPECT_EQ(am.remaining, 0U);
  EXPECT_EQ(am.resting, E::handle{});
  EXPECT_EQ(filled_qty, 5U);
  expect_stale(book, sell.resting.value(), "amended order, filled in full");
  expect_stale(book, buy.resting.value(), "the order it filled");
  EXPECT_EQ(book.resting_lots(), 0U);
}

TEST(RT16EngineGenerations, StaleAfterAmendReaddRejected) {
  using E = lob::rt16_engine<cfg_two_nodes>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 0, 1, 1, k_no_fills);
  const auto b = book.add(0, E::side::sell, 0, 1, 2, k_no_fills);
  const auto c = book.add(0, E::side::sell, 1, 1, 3, k_no_fills);
  ASSERT_FALSE(a.rejected || b.rejected || c.rejected);
  const auto am = book.amend(a.resting, 2, 1, k_no_fills);  // no node for price 2
  ASSERT_TRUE(am.rejected);
  EXPECT_FALSE(am.stale);
  EXPECT_EQ(am.resting, E::handle{});
  EXPECT_FALSE(book.cancel(a.resting)) << "a rejected amend makes the handle stale";
  EXPECT_TRUE(book.amend(a.resting, 0, 1, k_no_fills).stale);
  // The ticket went back to the free list: the next add gets it, one
  // generation on.
  const auto d = book.add(0, E::side::sell, 0, 1, 4, k_no_fills);
  ASSERT_FALSE(d.rejected);
  EXPECT_EQ(ticket_of(d.resting), ticket_of(a.resting));
  EXPECT_EQ(gen_of(d.resting), gen_of(a.resting) + 1);
  EXPECT_TRUE(book.cancel(d.resting));
  EXPECT_TRUE(book.cancel(b.resting));
  EXPECT_TRUE(book.cancel(c.resting));
}

TEST(RT16EngineGenerations, StaleAfterTicketReuseAndNewOrderSurvives) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills);
  ASSERT_TRUE(book.cancel(a.resting));
  const auto b = book.add(0, E::side::sell, 11, 4, 2, k_no_fills);
  EXPECT_EQ(ticket_of(b.resting), ticket_of(a.resting)) << "LIFO reuse";
  EXPECT_EQ(gen_of(b.resting), gen_of(a.resting) + 1);
  expect_stale(book, a.resting.value(), "old handle, ticket now in use");
  EXPECT_EQ(book.resting_lots(), 4U) << "the new order is untouched";
  EXPECT_EQ(book.level_total(0, E::side::sell, 11), 4U);
  // The new order answers to its own handle: amend in place, then cancel.
  const auto am = book.amend(b.resting, 11, 3, k_no_fills);
  EXPECT_FALSE(am.stale);
  EXPECT_EQ(am.resting, b.resting);
  EXPECT_TRUE(book.cancel(b.resting));
  EXPECT_EQ(book.resting_lots(), 0U);
}

TEST(RT16EngineGenerations, StaleNeverIssuedAndBoundary) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  // Cold engine: nothing issued, so even ticket 0 is stale (its zeroed entry
  // would otherwise look live to generation 0).
  for (const std::uint32_t gen : {0U, 1U, 2U, 0xFFFFFFFFU}) {
    expect_stale(book, make_handle<E>(0, gen), "cold engine, ticket 0");
  }
  const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills);
  const auto b = book.add(0, E::side::sell, 11, 4, 2, k_no_fills);
  ASSERT_EQ(ticket_of(a.resting), 0U);
  ASSERT_EQ(ticket_of(b.resting), 1U);
  // Two issued: ticket 2 is the first never issued (== fresh_tickets_). Its
  // entry is zeroed, so generation 0 is the value a `<=` range check lets by.
  for (const std::uint32_t t : {2U, 3U, 50U, 95U}) {
    for (const std::uint32_t gen : {0U, 1U, 2U, 0xFFFFFFFFU}) {
      expect_stale(book, make_handle<E>(t, gen), "never issued");
    }
  }
  // Having been refused, those did not use up ticket 2.
  const auto c = book.add(0, E::side::sell, 10, 1, 3, k_no_fills);
  EXPECT_EQ(c.resting.value(), make_handle<E>(2, 1));
  EXPECT_TRUE(book.cancel(a.resting));
  EXPECT_TRUE(book.cancel(b.resting));
  EXPECT_TRUE(book.cancel(c.resting));
}

TEST(RT16EngineGenerations, StaleBeyondMaxLiveOrdersAndExtremeValues) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills);
  const std::uint32_t max = static_cast<std::uint32_t>(E::max_live_orders);
  for (const std::uint32_t t :
       {max - 1U, max, max + 1U, 0x7FFFFFFFU, 0x80000000U, 0x80000001U,
        0xFFFFFFFEU, 0xFFFFFFFFU}) {
    for (const std::uint32_t gen : {0U, 1U, 0xFFFFFFFFU}) {
      expect_stale(book, make_handle<E>(t, gen), "ticket out of range");
    }
  }
  expect_stale(book, 0, "handle 0");
  expect_stale(book, ~std::uint64_t{0}, "handle all ones");
  expect_stale(book, std::uint64_t{0xFFFFFFFF}, "ticket all ones, generation 0");
  expect_stale(book, std::uint64_t{0xFFFFFFFF} << 32, "ticket 0, generation all ones");
  EXPECT_TRUE(book.cancel(a.resting));
}

TEST(RT16EngineGenerations, LiveTicketWithGenerationOffByOne) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  // Give ticket 0 generation 3.
  E::handle h;
  for (int i = 0; i < 3; ++i) {
    h = book.add(0, E::side::sell, 10, 5, 1, k_no_fills).resting;
    if (i < 2) {
      ASSERT_TRUE(book.cancel(h));
    }
  }
  ASSERT_EQ(h.value(), make_handle<E>(0, 3));
  expect_stale(book, make_handle<E>(0, 2), "generation one low");
  expect_stale(book, make_handle<E>(0, 4), "generation one high");
  expect_stale(book, make_handle<E>(0, 0), "generation zero");
  EXPECT_EQ(book.resting_lots(), 5U);
  EXPECT_TRUE(book.cancel(h));
}

// A block that cancels h, adds (which must take h's ticket, a generation on)
// and cancels h again: the second cancel is stale and the new order lives.
TEST(RT16EngineGenerations, BlockCancelAddCancelSameHandle) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto h = book.add(0, E::side::sell, 10, 5, 1, k_no_fills).resting;
  const auto other = book.add(0, E::side::sell, 11, 4, 2, k_no_fills).resting;
  lob::request reqs[3] = {};
  reqs[0].type = static_cast<std::uint8_t>(lob::request_type::cancel);
  reqs[0].handle = h.value();
  reqs[1].type = static_cast<std::uint8_t>(lob::request_type::add);
  reqs[1].owner = 7;
  reqs[1].price = 10;
  reqs[1].qty = 6;
  reqs[1].side = static_cast<std::uint8_t>(E::side::sell);
  reqs[2] = reqs[0];
  std::vector<E::result> results;
  book.process(std::span<const lob::request>(reqs), k_no_fills,
               [&](std::size_t i, const E::result& r) {
                 EXPECT_EQ(i, results.size());
                 results.push_back(r);
               });
  ASSERT_EQ(results.size(), 3U);
  EXPECT_FALSE(results[0].stale);
  EXPECT_FALSE(results[1].rejected);
  EXPECT_EQ(results[1].resting.value(), make_handle<E>(ticket_of(h), gen_of(h) + 1));
  EXPECT_TRUE(results[2].stale);
  EXPECT_EQ(book.level_total(0, E::side::sell, 10), 6U) << "the new order stays";
  EXPECT_EQ(book.resting_lots(), 10U);
  EXPECT_TRUE(book.cancel(results[1].resting));
  EXPECT_TRUE(book.cancel(other));
}

// A block whose first request fills h and whose second cancels it.
TEST(RT16EngineGenerations, BlockAddFillsThenCancelsFilledHandle) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto h = book.add(0, E::side::sell, 10, 5, 1, k_no_fills).resting;
  const auto keep = book.add(0, E::side::sell, 12, 3, 2, k_no_fills).resting;
  lob::request reqs[2] = {};
  reqs[0].type = static_cast<std::uint8_t>(lob::request_type::add);
  reqs[0].owner = 8;
  reqs[0].price = 10;
  reqs[0].qty = 5;
  reqs[0].side = static_cast<std::uint8_t>(E::side::buy);
  reqs[0].tif = static_cast<std::uint8_t>(E::time_in_force::immediate_or_cancel);
  reqs[1].type = static_cast<std::uint8_t>(lob::request_type::cancel);
  reqs[1].handle = h.value();
  std::vector<E::result> results;
  std::vector<std::array<std::uint32_t, 5>> fills;
  book.process(std::span<const lob::request>(reqs),
               [&](std::uint32_t t, std::uint32_t o, std::uint32_t q,
                   std::uint32_t p, std::uint32_t l) {
                 fills.push_back({t, o, q, p, l});
               },
               [&](std::size_t, const E::result& r) { results.push_back(r); });
  ASSERT_EQ(results.size(), 2U);
  EXPECT_EQ(results[0].filled, 5U);
  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0], (std::array<std::uint32_t, 5>{ticket_of(h), 1, 5, 10, 0}));
  EXPECT_TRUE(results[1].stale);
  EXPECT_EQ(book.resting_lots(), 3U);
  EXPECT_TRUE(book.cancel(keep));
}

TEST(RT16EngineGenerations, BlockDuplicateCancel) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto h = book.add(0, E::side::sell, 10, 5, 1, k_no_fills).resting;
  const auto keep = book.add(0, E::side::sell, 11, 3, 2, k_no_fills).resting;
  lob::request reqs[3] = {};
  for (auto& q : reqs) {
    q.type = static_cast<std::uint8_t>(lob::request_type::cancel);
    q.handle = h.value();
  }
  std::vector<E::result> results;
  book.process(std::span<const lob::request>(reqs), k_no_fills,
               [&](std::size_t, const E::result& r) { results.push_back(r); });
  ASSERT_EQ(results.size(), 3U);
  EXPECT_FALSE(results[0].stale);
  EXPECT_TRUE(results[1].stale);
  EXPECT_TRUE(results[2].stale);
  EXPECT_EQ(book.resting_lots(), 3U);
  EXPECT_EQ(book.level_total(0, E::side::sell, 11), 3U);
  EXPECT_TRUE(book.cancel(keep));
}

// A refused request must not touch the deferred-merge ring: stale cancels and
// amends, direct and in a process() block, must leave the merge schedule as it
// was. free_nodes() is sampled after every refusal as well as after every real
// cancel, so a merge run early by a refusal shows.
TEST(RT16EngineGenerations, RefusalDoesNotAdvanceMergeRing) {
  using E = lob::rt16_engine<cfg_default>;
  enum mode { none, stale_cancel, stale_amend, block_cancel, block_amend,
              block_both };
  const auto run = [](mode m) {
    E book(1);
    std::vector<E::handle> h;
    // A full node and a second node with room: cancelling 8 from the first
    // schedules a merge into the second, due 8 cancels later.
    for (std::uint32_t i = 0; i < 17; ++i) {
      h.push_back(book.add(0, E::side::sell, 10, 1, i, k_no_fills).resting);
    }
    const auto stale = E::handle{make_handle<E>(5000, 1)};
    const auto block = [&](bool cancel, bool amend) {
      lob::request reqs[2] = {};
      std::size_t n = 0;
      if (cancel) {
        reqs[n].type = static_cast<std::uint8_t>(lob::request_type::cancel);
        reqs[n++].handle = stale.value();
      }
      if (amend) {
        reqs[n].type = static_cast<std::uint8_t>(lob::request_type::amend);
        reqs[n].handle = stale.value();
        reqs[n].price = 10;
        reqs[n++].qty = 2;
      }
      book.process(std::span<const lob::request>(reqs, n), k_no_fills,
                   [](std::size_t, const E::result& r) {
                     EXPECT_TRUE(r.stale);
                   });
    };
    std::vector<std::size_t> free_seen;
    for (std::uint32_t i = 0; i < 16; ++i) {
      switch (m) {
        case stale_cancel: EXPECT_FALSE(book.cancel(stale)); break;
        case stale_amend:
          EXPECT_TRUE(book.amend(stale, 10, 2, k_no_fills).stale);
          break;
        case block_cancel: block(true, false); break;
        case block_amend: block(false, true); break;
        case block_both: block(true, true); break;
        case none: break;
      }
      free_seen.push_back(book.free_nodes());
      EXPECT_TRUE(book.cancel(h[i]));
      free_seen.push_back(book.free_nodes());
    }
    return free_seen;
  };
  const auto base = run(none);
  for (const mode m : {stale_cancel, stale_amend, block_cancel, block_amend,
                       block_both}) {
    EXPECT_EQ(run(m), base) << "mode " << m;
  }
}

// Forged handles deep in a block, where process()'s look-ahead (table entry 8
// ahead, node 4 ahead) reads loc_ on them. The engine runs on new/delete, not
// the huge-page resource, so ASan sees the bounds of loc_: the clamp to a
// valid ticket must keep every load inside it.
TEST(RT16EngineGenerations, BlockLookAheadStaysInRangeForForgedHandles) {
  using E = lob::rt16_engine<cfg_default>;
  const std::uint32_t max = static_cast<std::uint32_t>(E::max_live_orders);
  for (const bool strided : {false, true}) {
    E book(1, *std::pmr::new_delete_resource());
    const auto a = book.add(0, E::side::sell, 10, 5, 1, k_no_fills).resting;
    const auto b = book.add(0, E::side::sell, 11, 4, 2, k_no_fills).resting;
    const std::uint64_t forged[] = {
        make_handle<E>(2, 0),            // ticket == fresh_tickets_
        make_handle<E>(2, 1),
        make_handle<E>(max, 1),          // first beyond max_live_orders
        make_handle<E>(max - 1, 1),      // in range, never issued
        make_handle<E>(0x7FFFFFFFU, 1),
        make_handle<E>(0x80000000U, 1),
        ~std::uint64_t{0},
        a.value() + (std::uint64_t{1} << 32),  // live ticket, generation high
        b.value() - (std::uint64_t{1} << 32),  // live ticket, generation low
        make_handle<E>(0xFFFFFFFFU, 0),
    };
    std::vector<lob::request> reqs(4);  // four harmless refusals first
    for (auto& q : reqs) {
      q.type = static_cast<std::uint8_t>(lob::request_type::cancel);
    }
    for (std::size_t i = 0; i < std::size(forged); ++i) {
      lob::request q{};
      q.type = static_cast<std::uint8_t>(i % 2 == 0 ? lob::request_type::cancel
                                                    : lob::request_type::amend);
      q.handle = forged[i];
      q.price = 10;
      q.qty = 3;
      reqs.push_back(q);
    }
    ASSERT_GE(reqs.size(), 9U);
    std::size_t dones = 0;
    const auto done = [&](std::size_t, const E::result& r) {
      ++dones;
      EXPECT_TRUE(r.stale);
    };
    if (strided) {
      constexpr std::size_t k_frame = 64;
      constexpr std::size_t k_header = 32;
      std::vector<std::uint64_t> raw((reqs.size() * k_frame / 8) + 8, 0);
      auto* bytes = reinterpret_cast<std::byte*>(raw.data());
      for (std::size_t i = 0; i < reqs.size(); ++i) {
        std::memcpy(bytes + (i * k_frame) + k_header, &reqs[i],
                    sizeof(lob::request));
      }
      book.process(lob::strided_requests(bytes + k_header, k_frame, reqs.size()),
                   k_no_fills, done);
    } else {
      book.process(std::span<const lob::request>(reqs), k_no_fills, done);
    }
    EXPECT_EQ(dones, reqs.size());
    EXPECT_EQ(book.resting_lots(), 9U);
    EXPECT_TRUE(book.cancel(a));
    EXPECT_TRUE(book.cancel(b));
  }
}

// The ticket pool fully issued (fresh_tickets_ == max_live_orders): the clamp
// must send ticket == max_live_orders to 0, because loc_[max_live_orders] is
// one past the end. On new/delete memory ASan sees a `<=` clamp read it.
TEST(RT16EngineGenerations, BlockLookAheadWithTicketPoolFullyIssued) {
  using E = lob::rt16_engine<cfg_two_nodes>;  // 3 tickets, 2 nodes
  E book(1, *std::pmr::new_delete_resource());
  const auto a = book.add(0, E::side::sell, 0, 1, 1, k_no_fills).resting;
  const auto b = book.add(0, E::side::sell, 0, 1, 2, k_no_fills).resting;
  const auto c = book.add(0, E::side::sell, 1, 1, 3, k_no_fills).resting;
  ASSERT_FALSE(c == E::handle{});
  const std::uint32_t max = static_cast<std::uint32_t>(E::max_live_orders);
  std::vector<lob::request> reqs(4);
  for (auto& q : reqs) {
    q.type = static_cast<std::uint8_t>(lob::request_type::cancel);
  }
  for (const std::uint64_t h :
       {make_handle<E>(max, 0), make_handle<E>(max, 1),
        make_handle<E>(max + 1, 1), make_handle<E>(max, 0),
        make_handle<E>(max, 1), make_handle<E>(max, 0), make_handle<E>(max, 2),
        make_handle<E>(max, 0)}) {
    lob::request q{};
    q.type = static_cast<std::uint8_t>(lob::request_type::cancel);
    q.handle = h;
    reqs.push_back(q);
  }
  std::size_t dones = 0;
  book.process(std::span<const lob::request>(reqs), k_no_fills,
               [&](std::size_t, const E::result& r) {
                 ++dones;
                 EXPECT_TRUE(r.stale);
               });
  EXPECT_EQ(dones, reqs.size());
  EXPECT_EQ(book.resting_lots(), 3U);
  EXPECT_TRUE(book.cancel(a));
  EXPECT_TRUE(book.cancel(b));
  EXPECT_TRUE(book.cancel(c));
}

// high_water_bytes() for a known state, from the layout: fresh nodes x (64-byte
// node + 16 row entries x 8 bytes) plus the whole ticket table at 8 bytes.
TEST(RT16EngineGenerations, MemoryBytesIsExact) {
  using E = lob::rt16_engine<cfg_two_nodes>;  // 2 nodes, 3 tickets
  E book(1);
  EXPECT_EQ(book.high_water_bytes(), 0U + 3U * 8U);
  const auto a = book.add(0, E::side::sell, 0, 1, 1, k_no_fills).resting;
  EXPECT_EQ(book.high_water_bytes(), 1U * (64U + 16U * 8U) + 3U * 8U);
  const auto c = book.add(0, E::side::sell, 1, 1, 3, k_no_fills).resting;
  EXPECT_EQ(book.high_water_bytes(), 2U * (64U + 16U * 8U) + 3U * 8U);
  EXPECT_TRUE(book.cancel(a));  // high-water mark, not live nodes
  EXPECT_EQ(book.high_water_bytes(), 2U * 192U + 24U);
  EXPECT_TRUE(book.cancel(c));
}

// An amend whose request names the wrong instrument and side still amends the
// order where it is: instrument and side come from the resting order.
TEST(RT16EngineGenerations, ProcessAmendIgnoresRequestInstrument) {
  using E = lob::rt16_engine<cfg_big_levels>;
  E book(2);
  const auto a = book.add(1, E::side::sell, 20, 5, 1, k_no_fills).resting;
  lob::request q{};
  q.type = static_cast<std::uint8_t>(lob::request_type::amend);
  q.handle = a.value();
  q.instrument = 0;  // wrong
  q.side = static_cast<std::uint8_t>(E::side::buy);  // wrong
  q.price = 30;
  q.qty = 7;
  std::vector<E::result> results;
  book.process(std::span<const lob::request>(&q, 1), k_no_fills,
               [&](std::size_t, const E::result& r) { results.push_back(r); });
  ASSERT_EQ(results.size(), 1U);
  EXPECT_FALSE(results[0].stale);
  EXPECT_EQ(results[0].resting, a) << "an amend-move keeps the handle";
  EXPECT_EQ(book.level_total(1, E::side::sell, 30), 7U);
  EXPECT_EQ(book.level_total(1, E::side::sell, 20), 0U);
  EXPECT_EQ(book.level_total(0, E::side::sell, 30), 0U);
  EXPECT_EQ(book.level_total(0, E::side::buy, 30), 0U);
  EXPECT_EQ(book.resting_lots(), 7U);
  EXPECT_TRUE(book.cancel(a));
  EXPECT_EQ(book.resting_lots(), 0U);
}

TEST(RT16EngineGenerations, AmendMoveKeepsHandleAndFillsReportTicketAndOwner) {
  using E = lob::rt16_engine<cfg_gen_default>;
  E book(1);
  const auto a = book.add(0, E::side::sell, 10, 5, 41, k_no_fills).resting;
  const auto am = book.amend(a, 11, 9, k_no_fills);  // move and grow
  EXPECT_FALSE(am.stale);
  EXPECT_EQ(am.resting, a);
  EXPECT_EQ(book.level_total(0, E::side::sell, 10), 0U);
  EXPECT_EQ(book.level_total(0, E::side::sell, 11), 9U);
  const auto next = book.add(0, E::side::sell, 12, 1, 42, k_no_fills).resting;
  EXPECT_EQ(next.value(), make_handle<E>(1, 1)) << "the move used no new ticket";
  std::vector<std::array<std::uint32_t, 5>> fills;
  book.add(0, E::side::buy, 11, 4, 0, [&](std::uint32_t t, std::uint32_t o,
                                          std::uint32_t q, std::uint32_t p,
                                          std::uint32_t l) {
    fills.push_back({t, o, q, p, l});
  }, E::time_in_force::immediate_or_cancel);
  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0], (std::array<std::uint32_t, 5>{0, 41, 4, 11, 5}));
  EXPECT_TRUE(book.cancel(a));
  EXPECT_TRUE(book.cancel(next));
}

// generation_bits = 3: a ticket is issued with generations 1..7 and then
// retired; the table runs dry after 3 tickets x 7 generations.
TEST(RT16EngineGenerations, WrapAndRetireWithThreeBitGenerations) {
  using E = lob::rt16_engine<cfg_gen3_tiny>;
  E book(1);
  std::vector<std::uint64_t> dead;
  // One order at a time: ticket 0 for generations 1..7, then ticket 1...
  for (std::uint32_t ticket = 0; ticket < 3; ++ticket) {
    for (std::uint32_t gen = 1; gen <= 7; ++gen) {
      const auto r = book.add(0, E::side::sell, 5, 1, 1, k_no_fills);
      ASSERT_FALSE(r.rejected) << "ticket " << ticket << " gen " << gen;
      ASSERT_EQ(r.resting.value(), make_handle<E>(ticket, gen));
      ASSERT_TRUE(book.cancel(r.resting));
      dead.push_back(r.resting.value());
    }
  }
  // Every ticket is retired: no handle can be issued again, and the add is
  // rejected without disturbing anything.
  const auto none = book.add(0, E::side::sell, 5, 1, 1, k_no_fills);
  EXPECT_TRUE(none.rejected);
  EXPECT_EQ(none.resting, E::handle{});
  EXPECT_EQ(none.remaining, 1U);
  EXPECT_EQ(book.resting_lots(), 0U);
  EXPECT_TRUE(book.add(0, E::side::sell, 5, 1, 1, k_no_fills).rejected);
  for (const std::uint64_t v : dead) {
    EXPECT_FALSE(book.cancel(E::handle{v}));
  }
  // IOC orders and fills do not need a ticket.
  EXPECT_FALSE(book.add(0, E::side::buy, 5, 1, 1, k_no_fills,
                        E::time_in_force::immediate_or_cancel).rejected);
}

// Retirement mid-flight: two live tickets, LIFO order, the retired one is
// skipped and the next free ticket taken instead.
TEST(RT16EngineGenerations, RetiredTicketIsSkippedByTheFreeList) {
  using E = lob::rt16_engine<cfg_gen3_tiny>;
  E book(1);
  E::handle a;  // ticket 0
  for (std::uint32_t gen = 1; gen <= 7; ++gen) {
    a = book.add(0, E::side::sell, 5, 1, 1, k_no_fills).resting;
    ASSERT_EQ(a.value(), make_handle<E>(0, gen));
    if (gen < 7) {
      ASSERT_TRUE(book.cancel(a));
    }
  }
  // Ticket 0 (generation 7) is live. Take ticket 1 as well, then free 1, then 0.
  const auto b = book.add(0, E::side::sell, 6, 1, 2, k_no_fills).resting;
  ASSERT_EQ(b.value(), make_handle<E>(1, 1));
  ASSERT_TRUE(book.cancel(b));
  ASSERT_TRUE(book.cancel(a));  // free list: 0 (retiring) on top, then 1
  const auto c = book.add(0, E::side::sell, 5, 1, 3, k_no_fills).resting;
  EXPECT_EQ(c.value(), make_handle<E>(1, 2))
      << "ticket 0 is retired; ticket 1 is next, a generation on";
  EXPECT_FALSE(book.cancel(a));
  EXPECT_FALSE(book.cancel(b));
  EXPECT_TRUE(book.cancel(c));
}

// A cancel or amend names its order by handle. Its instrument is only a hint
// for loading memory early, and a client may send anything there. With 2
// instruments, 2 is the first value out of range. Every hint below is out of
// range (2, 3, a huge one) and the block is longer than the look-ahead, so
// each request is looked ahead at. All must complete as if the hint were
// right.
struct cfg_hint_block : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 64;
};
TEST(RT16EngineGenerations, BlockHintsOutOfRangeInstrument) {
  using E = lob::rt16_engine<cfg_hint_block>;
  E book(2);
  constexpr std::uint32_t k_orders = 12;
  E::handle h[k_orders];
  for (std::uint32_t i = 0; i < k_orders; ++i) {
    h[i] = book.add(i % 2, E::side::sell, 10 + i, 5, i + 1, k_no_fills).resting;
  }
  constexpr std::uint32_t k_hints[] = {2U, 3U, 0xFFFFFFFFU, 0x80000000U, 1000U,
                                       2U};
  lob::request reqs[k_orders] = {};
  for (std::uint32_t i = 0; i < k_orders; ++i) {
    const bool amend = (i % 2) != 0;
    reqs[i].type = static_cast<std::uint8_t>(amend ? lob::request_type::amend
                                                   : lob::request_type::cancel);
    reqs[i].handle = h[i].value();
    reqs[i].instrument = k_hints[i % std::size(k_hints)];
    reqs[i].side = static_cast<std::uint8_t>(i);
    if (amend) {
      reqs[i].price = 10 + i;
      reqs[i].qty = 2;
    }
  }
  std::size_t done = 0;
  book.process(std::span<const lob::request>(reqs), k_no_fills,
               [&](std::size_t i, const E::result& r) {
                 EXPECT_EQ(i, done++);
                 EXPECT_FALSE(r.stale) << "request " << i;
                 EXPECT_FALSE(r.rejected) << "request " << i;
               });
  EXPECT_EQ(done, std::size_t{k_orders});
  EXPECT_EQ(book.resting_lots(), std::uint64_t{6 * 2});
  for (std::uint32_t i = 0; i < k_orders; ++i) {
    EXPECT_EQ(book.level_total(i % 2, E::side::sell, 10 + i),
              (i % 2) != 0 ? 2U : 0U);
  }
}

// A cancel's price is also only a hint. The one value most likely to slip
// past the range check is exactly one above the top price. On the last book
// (here instrument 1, sell side) that names the entry just past the end of
// the level table, so a check written as "at most" instead of "below" would
// read outside it. Every cancel below carries that price; the block is
// longer than the look-ahead, so each is looked ahead at.
TEST(RT16EngineGenerations, BlockHintsPriceOneAboveTopOnLastBook) {
  using E = lob::rt16_engine<cfg_hint_block>;
  E book(2);
  constexpr std::uint32_t k_orders = 12;
  E::handle h[k_orders];
  for (std::uint32_t i = 0; i < k_orders; ++i) {
    h[i] = book.add(1, E::side::sell, 10 + i, 5, i + 1, k_no_fills).resting;
  }
  lob::request reqs[k_orders] = {};
  for (std::uint32_t i = 0; i < k_orders; ++i) {
    reqs[i].type = static_cast<std::uint8_t>(lob::request_type::cancel);
    reqs[i].handle = h[i].value();
    reqs[i].instrument = 1;
    reqs[i].side = static_cast<std::uint8_t>(E::side::sell);
    reqs[i].price = E::levels_per_book;
  }
  std::size_t done = 0;
  book.process(std::span<const lob::request>(reqs), k_no_fills,
               [&](std::size_t i, const E::result& r) {
                 EXPECT_EQ(i, done++);
                 EXPECT_FALSE(r.stale) << "request " << i;
               });
  EXPECT_EQ(done, std::size_t{k_orders});
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

// Policy limits are compile-time: the concept refuses what the encodings
// cannot hold.
struct cfg_limit_ok : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = std::size_t{1} << 27;
  static constexpr std::size_t max_live_orders = (std::size_t{1} << 31) - 1;
  static constexpr std::uint32_t generation_bits = 32;
};
struct cfg_too_many_nodes : cfg_limit_ok {
  static constexpr std::size_t node_capacity = (std::size_t{1} << 27) + 1;
};
struct cfg_too_many_tickets : cfg_limit_ok {
  static constexpr std::size_t max_live_orders = std::size_t{1} << 31;
};
struct cfg_zero_generation_bits : cfg_limit_ok {
  static constexpr std::uint32_t generation_bits = 0;
};
struct cfg_wide_generation_bits : cfg_limit_ok {
  static constexpr std::uint32_t generation_bits = 33;
};
static_assert(lob::rt16_policy<cfg_limit_ok>);
static_assert(!lob::rt16_policy<cfg_too_many_nodes>);
static_assert(!lob::rt16_policy<cfg_too_many_tickets>);
static_assert(!lob::rt16_policy<cfg_zero_generation_bits>);
static_assert(!lob::rt16_policy<cfg_wide_generation_bits>);
static_assert(sizeof(lob::request) == 32);
static_assert(std::same_as<lob::owner_id, std::uint32_t>);

}  // namespace
