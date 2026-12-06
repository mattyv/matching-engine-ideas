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
#include <cstring>
#include <deque>
#include <iterator>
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
enum class request_kind { add, cancel, amend };
using sub_op = std::variant<add_op, cancel_op, amend_op>;
// A block handed to process(). Cancel and amend targets are orders resting
// before the block that no earlier request in it changed.
struct block_op {
  std::vector<sub_op> reqs;
  std::uint8_t reps = 0;  // the requests run reps+1 times, each time varied
};
using op = std::variant<add_op, cancel_op, amend_op, block_op>;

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
                            amend_op_domain())))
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
    // Block path: a handle not yet known (process() has not run the request).
    std::uint64_t serial = 0;
    bool pending = false;
  };
  std::vector<Live> live;
  std::uint64_t serial_counter = 0;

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


  // Resting total at one model level.
  const auto model_level_total = [&](std::uint32_t inst, std::uint8_t side,
                                     std::uint32_t price) {
    std::uint64_t t = 0;
    for (const model_order& mo : model[inst][side][price]) {
      t += mo.qty;
    }
    return t;
  };

  // What the model says request i of a block must do.
  struct expected {
    request_kind kind;
    std::vector<fill_t> fills;
    std::uint32_t filled = 0;
    std::uint32_t remaining = 0;
    bool resting = false;
    bool in_place = false;
    std::uint64_t serial = 0;       // live entry whose handle this fixes up
    typename Book::handle h;        // amend: the handle the order had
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
    const std::size_t room_nodes = book.free_nodes();
    const bool safe =
        room_nodes >= subs.size() &&
        (!Book::has_id_table ||
         live.size() + subs.size() <= Book::max_live_orders);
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
        auto [fills, filled, remaining, resting] =
            ref_add(inst, side_u8, price, o->qty, static_cast<Id>(id32),
                    o->ioc);
        e.kind = request_kind::add;
        e.fills = fills;
        e.filled = filled;
        e.remaining = remaining;
        e.resting = resting;
        if (resting) {
          e.serial = ++serial_counter;
          live.push_back({static_cast<Id>(id32), inst, side_u8, price, {},
                          e.serial, true});
        } else {
          free_ids.push_back(id32);
        }
        reqs.push_back({.handle = 0,
                        .order_id = id32,
                        .instrument = inst,
                        .price = price,
                        .qty = o->qty,
                        .type = static_cast<std::uint8_t>(lob::request_type::add),
                        .side = side_u8,
                        .tif = static_cast<std::uint8_t>(
                            o->ioc ? tif_t::immediate_or_cancel
                                   : tif_t::rest),
                        .flags = 0});
      } else {
        std::vector<std::size_t> known;
        for (std::size_t i = 0; i < live.size(); ++i) {
          if (!live[i].pending) {
            known.push_back(i);
          }
        }
        if (known.empty()) {
          continue;
        }
        if (const auto* c = std::get_if<cancel_op>(&sub)) {
          const std::size_t idx =
              known[pick_live_index(c->ref_sel, known.size())];
          const Live entry = live[idx];
          auto& dq = model[entry.instrument][entry.side][entry.price];
          const auto it = std::find_if(
              dq.begin(), dq.end(),
              [&](const model_order& mo) { return mo.id == entry.id; });
          model_total -= it->qty;
          dq.erase(it);
          live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
          free_ids.push_back(static_cast<std::uint32_t>(entry.id));
          e.kind = request_kind::cancel;
          reqs.push_back(
              {.handle = entry.h.value(),
               .order_id = 0,
               .instrument = entry.instrument,
               // A cancel's price and side are unused; give them junk (mostly
               // out of range) so process()'s look-ahead clamp is exercised.
               .price = static_cast<std::uint32_t>(entry.id * 2654435761U),
               .qty = 0,
               .type = static_cast<std::uint8_t>(lob::request_type::cancel),
               .side = static_cast<std::uint8_t>(entry.id >> 3),
               .tif = 0,
               .flags = 0});
        } else {
          const auto* o = std::get_if<amend_op>(&sub);
          if (!safe) {
            continue;
          }
          const std::size_t idx =
              known[pick_live_index(o->ref_sel, known.size())];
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
          e.h = entry.h;
          e.filled = 0;
          e.remaining = new_qty;
          e.resting = true;
          if (want_in_place) {
            model_total -= qty_cur - new_qty;
            it->qty = new_qty;
          } else {
            model_total -= it->qty;
            dq.erase(it);
            auto [fills2, filled2, remaining2, resting2] =
                ref_add(entry.instrument, entry.side, new_price, new_qty,
                        entry.id, false);
            e.fills = fills2;
            e.filled = filled2;
            e.remaining = remaining2;
            e.resting = resting2;
            // consume_level may have removed other orders from live, so
            // find this one again by id.
            for (std::size_t i = 0; i < live.size(); ++i) {
              if (live[i].id != entry.id) {
                continue;
              }
              if (resting2) {
                live[i].price = new_price;
                if (!Book::has_id_table) {
                  live[i].pending = true;
                  live[i].serial = ++serial_counter;
                  e.serial = live[i].serial;
                }
              } else {
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
              }
              break;
            }
            if (!resting2) {
              free_ids.push_back(static_cast<std::uint32_t>(entry.id));
            }
          }
          reqs.push_back(
              {.handle = entry.h.value(),
               .order_id = 0,
               .instrument = entry.instrument,
               .price = new_price,
               .qty = new_qty,
               .type = static_cast<std::uint8_t>(lob::request_type::amend),
               .side = 0,
               .tif = 0,
               .flags = 0});
        }
      }
      e.total_after = model_total;
      exps.push_back(std::move(e));
    }

    std::vector<fill_t> cur;
    std::size_t calls = 0;
    const auto fill_cb = [&](Id rid, std::uint32_t rqty, std::uint32_t rprice,
                             std::uint32_t rleaves) {
      cur.push_back({rid, rqty, rprice, rleaves});
    };
    const auto done_cb = [&](std::size_t i,
                             const typename Book::result& res) {
      ASSERT_EQ(i, calls) << "op " << r << " done() out of order";
      ASSERT_LT(i, exps.size());
      ++calls;
      const expected& e = exps[i];
      ASSERT_FALSE(res.rejected) << "op " << r << " req " << i << " rejected";
      ASSERT_EQ(res.filled, e.filled) << "op " << r << " req " << i;
      ASSERT_EQ(res.remaining, e.remaining) << "op " << r << " req " << i;
      ASSERT_EQ(cur, e.fills) << "op " << r << " req " << i << " fills";
      ASSERT_EQ(book.resting_lots(), e.total_after)
          << "op " << r << " req " << i << " resting lots at done()";
      cur.clear();
      if (e.kind == request_kind::cancel) {
        ASSERT_EQ(res.resting, typename Book::handle{});
      } else if (e.kind == request_kind::amend && e.in_place) {
        ASSERT_EQ(res.resting, e.h);
      } else if (e.resting && e.kind == request_kind::amend &&
                 Book::has_id_table) {
        ASSERT_EQ(res.resting, e.h);
      }
      if (e.resting && e.serial != 0) {
        if constexpr (Book::has_id_table) {
          ASSERT_LT(res.resting.value(), Book::max_live_orders);
        }
        for (Live& lv : live) {
          if (lv.serial == e.serial) {
            lv.h = res.resting;
            lv.pending = false;
            break;
          }
        }
      }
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
    for (const Live& lv : live) {
      ASSERT_FALSE(lv.pending) << "op " << r << " handle never delivered";
    }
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
    run_no_tail_cache(0, false, ops);
    run_no_merge(0, true, ops);
    run_no_table(0, false, ops);
    run_merge_delay0(0, true, ops);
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
                            std::uint32_t) {};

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
    book.cancel(0, a.resting);
    book.cancel(0, b.resting);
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
    book.cancel(0, a.resting);
    book.cancel(0, b.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // A lone order at exactly the u16 limit must not be classified wide: once
  // amended down, a later add at the same price should still join its node.
  {
    engine_t book(1);
    const auto a = book.add(0, engine_t::side::sell, 0, 65535, 1, noop_fill);
    ASSERT_FALSE(a.rejected);
    const auto amended = book.amend(0, a.resting, 0, 1000, noop_fill);
    ASSERT_FALSE(amended.rejected);
    EXPECT_EQ(book.node_high_water(), 1U);
    const auto b = book.add(0, engine_t::side::sell, 0, 10, 2, noop_fill);
    ASSERT_FALSE(b.rejected);
    EXPECT_EQ(book.node_high_water(), 1U)
        << "65535 must not be classified wide, or the cache goes stale and "
           "the next add needlessly allocates a fresh node";
    book.cancel(0, amended.resting);
    book.cancel(0, b.resting);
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
                            std::uint32_t) {};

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
      book.cancel(0, a_handles[i]);
    }
    const std::size_t free_before = book.free_nodes();

    // Only cancels advance the merge ring. Four more, none touching node A:
    // a wide cancel and a count==1 cancel (each drops its own node), then two
    // ordinary cancels. An amend that changes nothing must not advance it.
    book.cancel(0, wide.resting);
    EXPECT_EQ(book.free_nodes(), free_before + 1) << "1 of 4: wide drop only";
    book.cancel(0, lone.resting);
    EXPECT_EQ(book.free_nodes(), free_before + 2) << "2 of 4: lone drop only";
    const auto noop = book.amend(0, b.resting, 10, 1, noop_fill);
    ASSERT_FALSE(noop.rejected);
    book.cancel(0, c_handles[0]);
    EXPECT_EQ(book.free_nodes(), free_before + 2) << "3 of 4: not due yet";
    book.cancel(0, c_handles[1]);
    EXPECT_EQ(book.free_nodes(), free_before + 3)
        << "due on the 4th cancel: node A merges into node B";

    for (std::uint32_t i = 2; i < 16; ++i) {
      book.cancel(0, c_handles[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, a_handles[i]);
    }
    book.cancel(0, b.resting);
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

    book.cancel(0, handles[0]);  // 16 -> 15: not half, quarter or eighth
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < cfg_merge_delay4::merge_delay; ++i) {
      book.cancel(0, others[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before)
        << "15 is not a merge trigger; nothing should have been scheduled";

    for (std::uint32_t i = 1; i < 16; ++i) {
      book.cancel(0, handles[i]);
    }
    for (std::uint32_t i = cfg_merge_delay4::merge_delay; i < 16; ++i) {
      book.cancel(0, others[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// Immediate merging (no ring) for directed boundary tests.
struct cfg_merge_immediate : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 0;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 256;
};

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
                            std::uint32_t) {};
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

// T7: merge_node()'s count and total boundaries, into prev (838, 839 x3)
// and into next (861, 862, 863 x3), including a refusal when the sums
// exceed either cap and a prev that is full so the merge goes to next.
TEST(RT16EngineFuzz, MergeBoundaries) {
  using engine_t = lob::rt16_engine<cfg_merge_immediate>;
  constexpr std::uint32_t k_price = 10;

  // Merge into prev at the exact boundary: counts 8 + 8 == 16, totals
  // 5535 + 60000 == 65535.
  {
    engine_t book(1);
    // 16 orders fill node A, 16 more start node B.
    auto a = fill_node(book, k_price, 16, 5528, 0);
    auto b = fill_node(book, k_price, 16, 59993, 100);
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(0, a[i]);
    }
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(0, b[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before + 1)
        << "node B (8 orders, total 60000) should merge into node A (8 "
           "orders, total 5535): 16 <= 16 and 65535 <= 65535";
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, a[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, b[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // Totals exceed the cap even though counts fit: must not merge.
  {
    engine_t book(1);
    auto a = fill_node(book, k_price, 16, 59993, 0);   // 8 remain, total 60000
    auto b = fill_node(book, k_price, 16, 9993, 100);  // 8 remain, total 10000
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(0, a[i]);
    }
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(0, b[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before)
        << "60000 + 10000 > 65535; node B must stay separate";
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, a[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, b[i]);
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
      book.cancel(0, trig[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before + 1)
        << "node 'full' (16) cannot take the merge; 'trig' (8, total 5535) "
           "should merge into 'nxt' (8, total 60000) instead";
    for (std::uint32_t i = 0; i < 16; ++i) {
      book.cancel(0, full[i]);
    }
    for (std::uint32_t i = 8; i < 16; ++i) {
      book.cancel(0, trig[i]);
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
      book.cancel(0, nxt[i]);
    }
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}

// T8: merging a node into next refreshes the level's tail cache when next
// is itself the tail (rt16_engine.hpp:884, 885); otherwise a later add uses
// a stale cache and corrupts the merged node's tags.
TEST(RT16EngineFuzz, MergeIntoTailNextRefreshesCache) {
  using engine_t = lob::rt16_engine<cfg_merge_immediate>;
  constexpr std::uint32_t k_price = 10;
  engine_t book(1);
  auto trig = fill_node(book, k_price, 16, 1, 0);   // triggers at count 8
  auto tail = fill_node(book, k_price, 4, 1, 100);  // the level's tail node

  const std::size_t free_before = book.free_nodes();
  for (std::uint32_t i = 0; i < 8; ++i) {
    book.cancel(0, trig[i]);
  }
  EXPECT_EQ(book.free_nodes(), free_before + 1)
      << "trig (8 remaining) should merge into tail (4), which is the "
         "level's tail node";

  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
  const auto added =
      book.add(0, engine_t::side::sell, k_price, 3, 999, noop_fill);
  ASSERT_FALSE(added.rejected);

  for (std::uint32_t i = 8; i < 16; ++i) {
    book.cancel(0, trig[i]);
  }
  for (std::uint32_t i = 0; i < 4; ++i) {
    book.cancel(0, tail[i]);
  }
  book.cancel(0, added.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// T9: own_level_index()'s instrument-to-book multiply (rt16_engine.hpp:425).
// An order on instrument 1 must not show up on instrument 0's book.
TEST(RT16EngineFuzz, LevelTotalIsolatesInstrument) {
  using engine_t = lob::rt16_engine<cfg_default>;
  engine_t book(2);
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
  const auto res = book.add(1, engine_t::side::sell, 0, 7, 1, noop_fill);
  ASSERT_FALSE(res.rejected);
  EXPECT_EQ(book.level_total(1, engine_t::side::sell, 0), 7U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 0), 0U);
  book.cancel(1, res.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

}  // namespace

// Tail-cache and merge mistakes that cost only an extra node, or a merge
// that should not happen: invisible to fills, visible in node counts.
TEST(RT16EngineFuzz, TailCacheAndMergeKeepNodeCounts) {
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) {};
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
    ASSERT_FALSE(book.amend(0, h[0], k_price, k_qty - 1, noop_fill).rejected);
    h.push_back(
        book.add(0, engine_t::side::sell, k_price, k_qty, k_orders, noop_fill)
            .resting);
    EXPECT_EQ(book.node_high_water(), 2U) << "the add fits the tail";
    // Likewise a cancel in the non-tail node (16 -> 15, no merge trigger).
    book.cancel(0, h[1]);
    h.erase(h.begin() + 1);
    h.push_back(book.add(0, engine_t::side::sell, k_price, k_qty, k_orders + 1,
                         noop_fill)
                    .resting);
    EXPECT_EQ(book.node_high_water(), 2U) << "the add still fits the tail";
    for (const auto x : h) {
      book.cancel(0, x);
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
    book.cancel(0, a.resting);
    const auto c =
        book.add(0, engine_t::side::sell, k_price, k_next, 2, noop_fill);
    EXPECT_EQ(book.node_high_water(), 1U) << "30000 + 20000 fits one node";
    book.cancel(0, b.resting);
    book.cancel(0, c.resting);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }

  // A merge into next must respect the total cap: node A (8 orders, total
  // 10000 after cancels) must not merge into node B (one order of 60000).
  {
    using engine_t = lob::rt16_engine<cfg_merge_immediate>;
    engine_t book(1);
    constexpr std::uint32_t k_full = 16;
    constexpr std::uint32_t k_cancelled = 8;
    constexpr std::uint32_t k_a_last = 9993;  // 7 ones + 9993 = 10000
    constexpr std::uint32_t k_b_qty = 60000;
    auto a = fill_node(book, k_price, k_full, k_a_last, 0);
    auto b = fill_node(book, k_price, 1, k_b_qty, 100);
    const std::size_t free_before = book.free_nodes();
    for (std::uint32_t i = 0; i < k_cancelled; ++i) {
      book.cancel(0, a[i]);
    }
    EXPECT_EQ(book.free_nodes(), free_before)
        << "10000 + 60000 exceeds a node's 65535 cap: no merge";
    for (std::uint32_t i = k_cancelled; i < k_full; ++i) {
      book.cancel(0, a[i]);
    }
    book.cancel(0, b[0]);
    ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
  }
}
