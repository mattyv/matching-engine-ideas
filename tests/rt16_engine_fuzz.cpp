// tests/rt16_engine_fuzz.cpp - Google FuzzTest property test for
// include/lob/rt16_engine.hpp: drives lob::rt16_engine<Policy> and a trivially
// correct reference model (instruments, two sides, price-time priority) with
// the same add()/cancel()/amend() calls, generated from typed FuzzTest
// domains (not a hand-decoded byte stream), and requires identical
// observable behaviour (fill sequences including leaves, filled/remaining,
// rejection, resting lots). Header + stdlib + FuzzTest/GoogleTest only.
//
// ponytail: no structural invariant walker over the book's nodes -- the
// end-of-input drain (cancel everything, then an immediate_or_cancel probe at
// the most aggressive price on each side) is what surfaces latent
// corruption.
// ponytail: one fixed op mix (adds four times as likely as each other op) in
// place of the old per-input mix. Uniform kinds never built a queue long
// enough to merge: coverage showed merge_node unexecuted.
//
// Build & run: see CMakeLists.txt and scripts/test_header.sh. In short:
//   cmake -S . -B build -G Ninja -DFUZZTEST_FUZZING_MODE=on
//   cmake --build build --target rt16_engine_fuzz_test
//   build/rt16_engine_fuzz_test --fuzz_for=30s   # all 7 FUZZ_TESTs below
//   build/rt16_engine_fuzz_test                  # unit-test mode: brief, no
//                                                 # sanitizer/coverage instr.
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <iterator>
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
// exhaustion (both kinds: nodes and, with the table, tickets) is still
// exercised, the way varying node_cap_sel used to exercise it. cfg_default's
// max_live_orders (96) is deliberately close to what a long op sequence can
// reach, so plain fuzzing drives add()/amend() into result::rejected and
// ticket reuse near the limit, not just the dedicated tests below.
struct cfg_default : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 96;
};
struct cfg_no_tail_cache : lob::rt16_default_policy {
  static constexpr bool tail_cache = false;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_no_merge : lob::rt16_default_policy {
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_no_table : lob::rt16_default_policy {
  static constexpr bool id_table = false;
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = 8;
  // Unused without the table; kept nonzero only because the concept allows
  // (does not require) either value here.
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_merge_delay0 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 0;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_small_levels : lob::rt16_default_policy {
  using order_id = std::uint64_t;
  static constexpr std::uint32_t levels_per_book = 3;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
};
struct cfg_big_levels : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 512;
};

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
struct prefetch_op {
  std::uint32_t ref_sel;
};
using op = std::variant<add_op, cancel_op, amend_op, prefetch_op>;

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
auto amend_op_domain() {
  return fuzztest::StructOf<amend_op>(
      ref_domain(), fuzztest::InRange<std::uint8_t>(0, 3), qty_domain(),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max));
}
auto prefetch_op_domain() {
  return fuzztest::StructOf<prefetch_op>(ref_domain());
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
                 fuzztest::Map([](const prefetch_op& o) { return op{o}; },
                               prefetch_op_domain())))
      .WithMaxSize(k_max_ops);
}

// Exercises huge_page_memory_resource::do_is_equal, which no book operation
// below reaches.
TEST(RT16EngineFuzz, HugePageResourceIsSelfEqual) {
  EXPECT_TRUE(lob::huge_page_resource().is_equal(lob::huge_page_resource()));
}

// Runs `ops` against lob::rt16_engine<Policy> and a reference model built from
// per-instrument, per-side, per-price FIFO deques, requiring identical
// observable behaviour at every step.
template <class Policy>
void run_ops(std::uint32_t instrument_count_sel, bool reverse_drain,
             const std::vector<op>& ops) {
  // NOLINTNEXTLINE(readability-identifier-naming): "book" is taken
  using Book = lob::rt16_engine<Policy>;
  // NOLINTNEXTLINE(readability-identifier-naming): "id" is taken
  using Id = typename Policy::order_id;
  using side_t = typename Book::side;
  using tif_t = typename Book::time_in_force;
  constexpr std::uint8_t k_buy = 0;
  constexpr std::uint8_t k_sell = 1;

  const std::uint32_t instrument_count = 1U + (instrument_count_sel % 3U);
  Book book(instrument_count);
  const std::uint32_t levels = Book::levels_per_book;

  struct model_order {
    Id id;
    std::uint32_t qty;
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
    Id id;
    std::uint32_t instrument;
    std::uint8_t side;
    std::uint32_t price;
    typename Book::handle h;
  };
  std::vector<Live> live;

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

  // (id, qty, price, leaves): leaves is the resting order's quantity left
  // after this one fill (0 means it is gone).
  using fill_t = std::tuple<Id, std::uint32_t, std::uint32_t, std::uint32_t>;

  // Consumes resting orders at model[instrument][side][price], FIFO, up to
  // `remaining`; removes fully-consumed orders from `live` as it goes.
  const auto consume_level = [&](std::uint32_t instrument, std::uint8_t side,
                                 std::uint32_t price, std::uint32_t& remaining,
                                 std::vector<fill_t>& fills) {
    auto& dq = model[instrument][side][price];
    while (!dq.empty() && remaining != 0) {
      model_order& front = dq.front();
      const std::uint32_t take = front.qty < remaining ? front.qty : remaining;
      const std::uint32_t leaves = front.qty - take;
      fills.push_back({front.id, take, price, leaves});
      remaining -= take;
      model_total -= take;
      if (take == front.qty) {
        const Id finished = front.id;
        dq.pop_front();
        for (std::size_t i = 0; i < live.size(); ++i) {
          if (live[i].id == finished) {
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
            break;
          }
        }
        free_ids.push_back(static_cast<std::uint32_t>(finished));
      } else {
        front.qty -= take;
      }
    }
  };

  // Reference add(): crosses the opposite side first (buy consumes sell
  // prices 0..price ascending; sell consumes buy prices levels-1..price
  // descending -- the best opposite price first either way), then rests any
  // remainder unless `no_rest` (true for an immediate_or_cancel order, or
  // when the caller already knows -- from the real engine's result -- that
  // the remainder was rejected for lack of a free node or ticket). Returns
  // (fills, filled, remaining, resting).
  const auto ref_add = [&](std::uint32_t instrument, std::uint8_t side,
                           std::uint32_t price, std::uint32_t qty, Id id,
                           bool no_rest) {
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
    if (remaining != 0 && !no_rest) {
      model[instrument][side][price].push_back({id, remaining});
      model_total += remaining;
      resting = true;
    }
    return std::tuple{fills, filled, remaining, resting};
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
        // Pool exhaustion (nodes, or tickets with the table) is no longer a
        // precondition to dodge here: add() reports it via result::rejected.
        if (ioc ||
            qty <= k_u32_max - book.level_total(
                                   inst, static_cast<side_t>(side_u8), price)) {
          const Id id = static_cast<Id>(id32);
          std::vector<fill_t> actual_fills;
          const auto res = book.add(
              inst, static_cast<side_t>(side_u8), price, qty, id,
              [&](Id rid, std::uint32_t rqty, std::uint32_t rprice,
                  std::uint32_t rleaves) {
                actual_fills.push_back({rid, rqty, rprice, rleaves});
              },
              ioc ? tif_t::immediate_or_cancel : tif_t::rest);
          ASSERT_TRUE(!res.rejected || !ioc)
              << "op " << r
              << " add() rejected an immediate_or_cancel order, which never "
                 "rests";
          auto [ref_fills, ref_filled, ref_remaining, ref_resting] =
              ref_add(inst, side_u8, price, qty, id, ioc || res.rejected);
          // A reject must be justified: every ticket live, or the node pool
          // never had a fresh node left. Catches an engine that rejects
          // while it has room.
          if (res.rejected) {
            const bool tickets_full =
                Book::has_id_table && live.size() == Book::max_live_orders;
            ASSERT_TRUE(tickets_full || book.free_nodes() == 0)
                << "op " << r << " add() rejected with room left";
          }
          ASSERT_EQ(res.filled, ref_filled) << "op " << r << " add() filled";
          ASSERT_EQ(res.remaining, ref_remaining)
              << "op " << r << " add() remaining";
          ASSERT_EQ(actual_fills, ref_fills)
              << "op " << r << " add() fill sequence";
          if (ref_resting) {
            if constexpr (Book::has_id_table) {
              ASSERT_LT(res.resting.value(), Book::max_live_orders)
                  << "op " << r << " add() ticket out of range";
            }
            live.push_back({id, inst, side_u8, price, res.resting});
          } else {
            free_ids.push_back(id32);
          }
        } else {
          free_ids.push_back(id32);
        }
      }
    } else if (const auto* o = std::get_if<cancel_op>(&ops[r])) {
      if (!live.empty()) {
        const std::size_t idx = pick_live_index(o->ref_sel, live.size());
        const Live entry = live[idx];
        book.cancel(entry.instrument, entry.h);
        auto& dq = model[entry.instrument][entry.side][entry.price];
        const auto it = std::find_if(
            dq.begin(), dq.end(),
            [&](const model_order& mo) { return mo.id == entry.id; });
        model_total -= it->qty;
        dq.erase(it);
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
        free_ids.push_back(static_cast<std::uint32_t>(entry.id));
      }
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
        const auto res =
            book.amend(entry.instrument, entry.h, new_price, new_qty,
                       [&](Id rid, std::uint32_t rqty, std::uint32_t rprice,
                           std::uint32_t rleaves) {
                         actual_fills.push_back({rid, rqty, rprice, rleaves});
                       });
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
          auto [fills2, filled2, remaining2, resting2] =
              ref_add(entry.instrument, entry.side, new_price, new_qty,
                      entry.id, res.rejected);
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
          ASSERT_EQ(res.resting, entry.h)
              << "op " << r << " amend() in-place reduce changed the handle";
        } else if (ref_resting) {
          // With the ID table, a successful cancel-and-readd always keeps
          // the same ticket -- the one case this does not hold is a
          // rejected or fully-filled readd, both excluded by ref_resting.
          if constexpr (Book::has_id_table) {
            ASSERT_EQ(res.resting, entry.h)
                << "op " << r << " amend() cancel-and-readd changed the handle";
          }
          for (auto& lv : live) {
            if (lv.id == entry.id) {
              lv.price = new_price;
              lv.h = res.resting;
              break;
            }
          }
        } else {
          for (std::size_t i = 0; i < live.size(); ++i) {
            if (live[i].id == entry.id) {
              live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
              break;
            }
          }
          free_ids.push_back(static_cast<std::uint32_t>(entry.id));
        }
      }
    } else {
      const auto* pf = std::get_if<prefetch_op>(&ops[r]);
      typename Book::handle h{};
      if (!live.empty()) {
        h = live[pf->ref_sel % live.size()].h;
      }
      book.hint_cancel(h);
    }
    ASSERT_EQ(book.resting_lots(), model_total) << "after op " << r;
  }

  // Drain: cancel every remaining live order in a fixed order, then require
  // empty books on both sides of every instrument.
  while (!live.empty()) {
    const std::size_t idx = reverse_drain ? 0 : live.size() - 1;
    const Live entry = live[idx];
    book.cancel(entry.instrument, entry.h);
    auto& dq = model[entry.instrument][entry.side][entry.price];
    const auto it =
        std::find_if(dq.begin(), dq.end(),
                     [&](const model_order& mo) { return mo.id == entry.id; });
    model_total -= it->qty;
    dq.erase(it);
    live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
  }
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0})
      << "resting_lots() after draining every order";
  for (std::uint32_t inst = 0; inst < instrument_count; ++inst) {
    for (const std::uint8_t side_u8 : {k_buy, k_sell}) {
      const std::uint32_t aggressive_price = side_u8 == k_buy ? levels - 1 : 0;
      bool filled_anything = false;
      book.add(
          inst, static_cast<side_t>(side_u8), aggressive_price,
          k_drain_probe_qty, Id{0},
          [&](Id, std::uint32_t, std::uint32_t, std::uint32_t) {
            filled_anything = true;
          },
          tif_t::immediate_or_cancel);
      ASSERT_FALSE(filled_anything)
          << "add() filled something after draining every order";
    }
  }
}

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): wires run_ops<Policy> (the
// template helper) to its own free function and FUZZ_TEST, once per config;
// the alternative is seven near-identical copy-pasted blocks.
#define RT16_ENGINE_FUZZ_TEST(ConfigType, Name)                     \
  void Name(std::uint32_t instrument_count_sel, bool reverse_drain, \
            const std::vector<op>& ops) {                           \
    run_ops<ConfigType>(instrument_count_sel, reverse_drain, ops);  \
  }                                                                 \
  FUZZ_TEST(RT16EngineFuzz, Name)                                   \
      .WithDomains(fuzztest::InRange<std::uint32_t>(0, 2),          \
                   fuzztest::Arbitrary<bool>(), ops_domain())

RT16_ENGINE_FUZZ_TEST(cfg_default, run_default);
RT16_ENGINE_FUZZ_TEST(cfg_no_tail_cache, run_no_tail_cache);
RT16_ENGINE_FUZZ_TEST(cfg_no_merge, run_no_merge);
RT16_ENGINE_FUZZ_TEST(cfg_no_table, run_no_table);
RT16_ENGINE_FUZZ_TEST(cfg_merge_delay0, run_merge_delay0);
RT16_ENGINE_FUZZ_TEST(cfg_small_levels, run_small_levels);
RT16_ENGINE_FUZZ_TEST(cfg_big_levels, run_big_levels);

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
    run_no_tail_cache(0, reverse_drain, ops);
    run_merge_delay0(0, reverse_drain, ops);
    run_small_levels(0, reverse_drain, ops);
    run_big_levels(0, reverse_drain, ops);
  }
}

// ------------------------------------------------- directed capacity tests
// Tiny pools, hand-driven rather than fuzzed, so a pool-exhaustion rejection
// (and recovery once something frees up) is exact and repeatable rather than
// left to chance.
struct cfg_one_node : lob::rt16_default_policy {
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = 1;
  static constexpr std::size_t max_live_orders = 64;
};
// max_live_orders == 3 is exact: the ticket-release check below only bites
// when the three adds spend every ticket.
struct cfg_two_nodes : lob::rt16_default_policy {
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = 2;
  static constexpr std::size_t max_live_orders = 3;
};
struct cfg_one_ticket : lob::rt16_default_policy {
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = 64;
  static constexpr std::size_t max_live_orders = 1;
};

TEST(RT16EngineFuzz, RejectsWhenNodePoolIsFull) {
  using engine_t = lob::rt16_engine<cfg_one_node>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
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
  book.cancel(0, res1.resting);
  const auto res3 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(res3.rejected);
  book.cancel(0, res3.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

TEST(RT16EngineFuzz, RejectsWhenTicketPoolIsFull) {
  using engine_t = lob::rt16_engine<cfg_one_ticket>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
  const auto res1 = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(res1.rejected);
  const std::uint64_t lots_before = book.resting_lots();
  // Plenty of node room, but the ticket pool (max_live_orders == 1) is spent.
  const auto res2 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_TRUE(res2.rejected);
  EXPECT_EQ(res2.remaining, 1U);
  EXPECT_EQ(res2.resting, engine_t::handle{});
  EXPECT_EQ(book.resting_lots(), lots_before);
  book.cancel(0, res1.resting);
  const auto res3 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(res3.rejected);
  EXPECT_EQ(res3.resting.value(), res1.resting.value())
      << "the only ticket should have been reused";
  book.cancel(0, res3.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// free_nodes() on a cold pool, after both nodes are touched, and after one
// empties back onto the free list.
TEST(RT16EngineFuzz, FreeNodesTracksPoolAndFreeList) {
  using engine_t = lob::rt16_engine<cfg_two_nodes>;
  engine_t book(1);
  EXPECT_EQ(book.free_nodes(), engine_t::node_capacity)
      << "cold pool: nothing allocated yet";
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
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
  book.cancel(0, a.resting);
  EXPECT_EQ(book.free_nodes(), 1U)
      << "a's emptied node is back on the free list";

  const auto d = book.add(0, engine_t::side::sell, 2, 1, 3, noop_fill);
  ASSERT_FALSE(d.rejected)
      << "the freed node should let a new level's add succeed";
  EXPECT_EQ(book.free_nodes(), 0U);

  book.cancel(0, b.resting);
  book.cancel(0, d.resting);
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
                            std::uint32_t) {};
  const auto a = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(a.rejected);
  const auto b = book.add(0, engine_t::side::sell, 0, 1, 2, noop_fill);
  ASSERT_FALSE(b.rejected);
  const auto c = book.add(0, engine_t::side::sell, 1, 1, 3, noop_fill);
  ASSERT_FALSE(c.rejected);
  const std::uint64_t lots_before = book.resting_lots();

  const auto amended = book.amend(0, a.resting, 2, 1, noop_fill);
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
  EXPECT_EQ(d.resting.value(), a.resting.value())
      << "a's released ticket should be the one reused";
  book.cancel(0, d.resting);

  book.cancel(0, b.resting);
  book.cancel(0, c.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// hint_cancel()'s ring fires the actual prefetch engine_t::prefetch_delay
// engine operations later; by then the hinted order may already be gone and its
// ticket recycled or sitting on the free list, so loc_[ticket] can hold a
// free-list link rather than a location. Drives that path under ASan: hint,
// then immediately cancel (freeing the ticket, with nothing else claiming
// it), then tick the ring well past due with further hints of that same dead
// ticket (a default handle is ticket 0, the one the cancel just freed).
TEST(RT16EngineFuzz, HintCancelOfStaleTicketIsHarmless) {
  using engine_t = lob::rt16_engine<cfg_default>;
  engine_t book(1);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
  const auto res1 = book.add(0, engine_t::side::sell, 0, 1, 1, noop_fill);
  ASSERT_FALSE(res1.rejected);
  const engine_t::handle h1 = res1.resting;
  book.hint_cancel(h1);  // queues a prefetch of h1's node, due in a few ops
  book.cancel(0, h1);    // h1's ticket is free again before the ring ticks

  for (std::uint32_t i = 0; i < engine_t::prefetch_delay + 2; ++i) {
    book.hint_cancel(engine_t::handle{});
  }

  // The pool is unharmed: a later add still behaves normally.
  const auto res2 = book.add(0, engine_t::side::sell, 1, 1, 2, noop_fill);
  ASSERT_FALSE(res2.rejected);
  book.cancel(0, res2.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

}  // namespace
