// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_common.hpp - what every translation unit of the rt engine
// fuzz test shares: the engine configs, the typed FuzzTest domains for a
// sequence of operations, and run_ops<Policy>, which drives the engine and a
// trivially correct reference model with the same sequence and requires
// identical observable behaviour (fill sequences including leaves,
// filled/remaining, rejection, resting lots). See the other tests/rt_fuzz_*.cpp
// files for the tests; scripts/test_header.sh and CMakeLists.txt build them
// into one binary, one compile per file, in parallel.
//
// Everything here lives in namespace rt_fuzz, with inline functions and
// variables, so every file sees the same single definition (no copies per
// file, no conflicting definitions). Test files say `using namespace
// rt_fuzz;`.
//
// The generated tests' design notes:
//
// There is no structural invariant walker over the book's nodes: the
// end-of-input drain (cancel everything, then an immediate_or_cancel probe at
// the most aggressive price on each side) is what surfaces latent
// corruption.
// One fixed op mix (adds four times as likely as each other op) stands in
// for the old per-input mix. Uniform kinds never built a queue long
// enough to merge: coverage showed merge_node unexecuted.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory_resource>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#include "absl/random/random.h"
#include "fuzztest/fuzztest.h"
#include "gtest/gtest.h"
#include "lob/rt/engine.hpp"
#include "rt_stats_check.hpp"

// The fuzz test exists to run the engine's contracts (lob/common/contract.hpp):
// every request it makes meets the preconditions, and the postconditions are
// the checks the engine makes on itself. With NDEBUG defined they compile to
// nothing and the test would pass without checking them (it did, once:
// RelWithDebInfo defines NDEBUG), so refuse to build that way.
#ifdef NDEBUG
#error "the rt fuzz test files must be built without NDEBUG: their job is to run the contracts"
#endif
static_assert(lob::detail::contracts_enabled,
              "contracts must be enabled in the fuzz test");


namespace rt_fuzz {

// -------------------------------------------------------------------- configs
// Several configs below switch the counters on (collect_stats) so that the
// counter updates on the merge, reject and block paths run under the directed
// tests and the fuzzer's checks, not only under cfg_stats; the counters must
// never change what the engine does.
// The configs from cfg_default to cfg_stats, and every directed test in the
// other files that names an rt16 config, are 16-bit (16 orders to a node, wide
// nodes above 65,535 lots). Their 32-bit counterparts are the cfg32_ configs
// below, fuzzed by rt_fuzz_run_f.cpp, and the directed tests in
// rt_fuzz_rt32.cpp.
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
  static constexpr bool collect_stats = true;
};
// A merge runs on the very next cancel or amend after it is scheduled.
struct cfg_merge_delay1 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 512;
  static constexpr bool collect_stats = true;
};
// A long ring: merges wait 64 cancels, so many are pending at once and most
// find their node changed (or dropped) by the time they are due.
struct cfg_merge_delay64 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 64;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
  static constexpr bool collect_stats = true;
};
// 1-bit generations and a tiny ticket table: every ticket serves one order and
// is then retired, so a sweep whose first order has a retired ticket (the
// marketable-add reject) is common.
struct cfg_gen1 : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 4;
  static constexpr std::size_t max_live_orders = 12;
  static constexpr std::uint32_t generation_bits = 1;
  static constexpr bool collect_stats = true;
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
  static constexpr bool collect_stats = true;
};
// 3-bit generations: a ticket is handed out 7 times and then retired, so a
// long run wraps every ticket, retires them one by one, and finally runs the
// table dry (add() then rejects), which the model tracks exactly.
struct cfg_gen3 : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr std::uint32_t generation_bits = 3;
  static constexpr bool collect_stats = true;
};
// Shortest look-ahead the policy allows: process() prefetches one request
// ahead for the node and two for the table entry.
struct cfg_tiny_lookahead : lob::rt16_default_policy {
  static constexpr std::uint32_t lookahead_table = 2;
  static constexpr std::uint32_t lookahead_node = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 128;
  static constexpr bool collect_stats = true;
};
struct cfg_small_levels : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 3;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 512;
  static constexpr bool collect_stats = true;
};
struct cfg_big_levels : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 512;
  static constexpr bool collect_stats = true;
};
// The counters on, as in cfg_default and several directed configs: their
// updates run under the fuzzer's sanitizers and assertions (the counters must
// never change what the engine does). Kept as its own config so a later
// cfg_default change cannot silently drop the counters from the fuzzer.
struct cfg_stats : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 96;
  static constexpr bool collect_stats = true;
};

// ---------------------------------------------- 32-bit running totals (rt32)
// The same engine with Policy::total_bits = 32: 8 orders to a node, no wide
// nodes, a u64 tail cache. The fuzzed sequences are the same ones (the domain
// already reaches quantities up to 3,000,000,000, and the model keeps every
// level's lots within a u32), so levels here reach totals past 2^31. The
// directed tests of what differs are in rt_fuzz_rt32.cpp.
//
// A pool of 16 nodes holds 128 orders, as cfg_default's 8 nodes of 16 hold 128.
struct cfg32_default : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 96;
  static constexpr bool collect_stats = true;
};
// A small node pool: an add that needs a third node is refused, and a trade or
// a cancel that frees one makes room again.
struct cfg32_small_pool : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 3;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
};
// A tidy-up on the very next cancel or amend, to fold nodes of 4 orders (half
// of 8) into their neighbours all the time.
struct cfg32_merge_delay1 : lob::rt32_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 64;
  static constexpr std::size_t max_live_orders = 512;
  static constexpr bool collect_stats = true;
};
// 3-bit generations: tickets retire after 7 uses, with 8-slot nodes.
struct cfg32_gen3 : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr std::uint32_t generation_bits = 3;
  static constexpr bool collect_stats = true;
};

// 16-bit totals with wide orders switched off (allow_wide_orders = false): no
// wide-node code exists in this engine. run_ops cuts every order that may rest
// (an add that is not immediate-or-cancel, an amend's new quantity) to 65,535
// lots, the engine's precondition; immediate-or-cancel orders keep their size, up
// to 3,000,000,000, and must trade correctly against the smaller resting ones.
struct cfg_no_wide : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 128;
  static constexpr bool collect_stats = true;
  static constexpr bool allow_wide_orders = false;
};
// The same with a tidy-up on every cancel, so that nodes of 65,535-lot orders
// (one to a node) fold, or refuse to, all the time.
struct cfg_no_wide_merge_delay1 : cfg_no_wide {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 32;
  static constexpr std::size_t max_live_orders = 256;
};

// Handle words are packed and unpacked here.
constexpr std::uint64_t make_handle(std::uint32_t ticket, std::uint32_t gen) {
  return (static_cast<std::uint64_t>(gen) << 32U) | ticket;
}

// Identify the ticket in a raw handle.
constexpr std::uint32_t ticket_of(std::uint64_t handle) {
  return static_cast<std::uint32_t>(handle);
}

// Identify the ticket in a typed handle.
template <class H>
std::uint32_t ticket_of(H h) {
  return ticket_of(h.value());
}
template <class H>
std::uint32_t gen_of(H h) {
  return static_cast<std::uint32_t>(h.value() >> 32U);
}

inline constexpr std::size_t k_id_capacity = 4096;
inline constexpr std::size_t k_max_ops = 2000;

inline constexpr std::uint32_t k_qty_max = 3000000000U;
inline constexpr std::uint32_t k_qty_small_max = 100;
// pick_live_index's third mode: an index spread over the whole queue.
inline constexpr std::uint32_t k_pick_spread = 2U << 16U;
inline constexpr std::uint32_t k_cancel_stride =
    7;  // spreads the seed test's cancels over the queue
inline constexpr std::uint32_t k_instrument_sel_max = 7;
inline constexpr std::uint32_t k_price_sel_max = 4095;

// 65536+ are oversize (wide-node) quantities; the rest are the pre-existing
// edge values around the u16 running-total boundary.
inline constexpr std::uint32_t k_qty_edges[] = {
    1,     2,     3,     100,   4095,  4096,   21845,   32767,
    32768, 65534, 65535, 65536, 65537, 100000, 1000000, k_qty_max};

// Price generation: most of the time cluster near each book's middle tick
// (so a buy and a sell land on overlapping prices often enough that roughly a
// third of adds cross), the rest of the time pick fully at random.
inline constexpr std::uint32_t k_cluster_cap = 8;
inline constexpr std::uint32_t k_cluster_denominator = 16;
inline constexpr std::uint32_t k_cluster_numerator = 14;
inline constexpr std::uint32_t k_qty_up_jitter = 1000;
inline constexpr std::size_t k_cancel_pick_window = 4;
inline constexpr std::uint32_t k_drain_probe_qty = 1000000;
inline constexpr std::uint64_t k_u32_max = 0xFFFFFFFFULL;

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
  // 0 for a price inside the book; otherwise the add asks for a price outside
  // it (see outside_book in run_ops) and must be refused.
  std::uint32_t price_over = 0;
};
struct cancel_op {
  std::uint32_t ref_sel;
};
enum class amend_kind : std::uint8_t { unchanged, reduce_qty, increase_qty, change_price };
struct amend_op {
  std::uint32_t ref_sel;
  std::uint8_t kind_sel;
  std::uint32_t qty_sel;
  std::uint32_t price_sel;
  std::uint32_t price_over = 0;  // as add_op's; only a price-changing amend
};
// Decode the fuzzed byte before the model applies the amend.
constexpr amend_kind kind_of(const amend_op& request) {
  return static_cast<amend_kind>(request.kind_sel);
}

// A cancel or amend whose handle names no live order: kind_sel picks where the
// handle comes from (run_ops' forge_handle), ref_sel which one.
enum class stale_kind : std::uint8_t {
  graveyard, null_handle, all_ones, generation_high, generation_low,
  unissued_ticket, out_of_range_ticket, noise, count
};
struct stale_op {
  std::uint32_t ref_sel;
  std::uint8_t kind_sel;
  bool amend;
  std::uint32_t qty_sel;
  std::uint32_t price_sel;
};
// Select how a stale handle should be forged.
constexpr stale_kind kind_of(const stale_op& request) {
  return static_cast<stale_kind>(request.kind_sel % static_cast<unsigned>(stale_kind::count));
}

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

inline auto qty_domain() {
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
inline auto ioc_domain() {
  return fuzztest::OneOf(fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(false),
                         fuzztest::Just(false), fuzztest::Just(true));
}
// Mostly 0 (a price inside the book); now and then a price outside it, just
// past the top or far beyond (including the largest values).
inline auto price_over_domain() {
  return fuzztest::OneOf(
      fuzztest::Just<std::uint32_t>(0), fuzztest::Just<std::uint32_t>(0),
      fuzztest::Just<std::uint32_t>(0), fuzztest::Just<std::uint32_t>(0),
      fuzztest::Just<std::uint32_t>(0), fuzztest::Just<std::uint32_t>(0),
      fuzztest::Just<std::uint32_t>(0), fuzztest::Just<std::uint32_t>(0),
      fuzztest::InRange<std::uint32_t>(1, 300),
      fuzztest::InRange<std::uint32_t>(0xFFFFFF00U, 0xFFFFFFFFU));
}
inline auto ref_domain() { return fuzztest::Arbitrary<std::uint32_t>(); }
inline auto add_op_domain() {
  return fuzztest::StructOf<add_op>(
      fuzztest::InRange<std::uint32_t>(0, k_instrument_sel_max),
      fuzztest::InRange<std::uint8_t>(0, 1),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max), qty_domain(),
      ioc_domain(), price_over_domain());
}
inline auto cancel_op_domain() { return fuzztest::StructOf<cancel_op>(ref_domain()); }
inline auto stale_op_domain() {
  return fuzztest::StructOf<stale_op>(
      ref_domain(), fuzztest::InRange<std::uint8_t>(0, 7),
      fuzztest::Arbitrary<bool>(), qty_domain(),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max));
}
inline auto amend_op_domain() {
  return fuzztest::StructOf<amend_op>(
      ref_domain(), fuzztest::InRange<std::uint8_t>(0, 3), qty_domain(),
      fuzztest::InRange<std::uint32_t>(0, k_price_sel_max), price_over_domain());
}
inline constexpr std::size_t k_max_block = 24;
inline auto block_op_domain() {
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
inline auto ops_domain() {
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


// The same sequence, with every run of single calls turned into one block for
// process(), of varying size (1, 2, 3, 5, 8, 13 or 24 requests): process() must
// give each request the result the model says. Requests whose outcome the model
// cannot foresee when the pools are nearly full are left out of a block by
// run_block, so this is not the very same sequence as the single calls. A block
// op already in the sequence stays as it is.
inline std::vector<op> in_blocks(const std::vector<op>& ops) {
  static constexpr std::size_t k_sizes[] = {1, 2, 3, 5, 8, 13, 24};
  std::vector<op> out;
  block_op pending;
  std::size_t group = 0;
  const auto flush = [&]() {
    if (!pending.reqs.empty()) {
      out.emplace_back(std::move(pending));
      pending = block_op{};
      ++group;
    }
  };
  for (const op& one : ops) {
    if (const auto* block = std::get_if<block_op>(&one)) {
      flush();
      out.emplace_back(*block);
      continue;
    }
    pending.reqs.push_back(std::visit(
        [](const auto& single) -> sub_op {
          if constexpr (std::is_same_v<std::decay_t<decltype(single)>,
                                       block_op>) {
            return sub_op{add_op{}};  // not reached: handled above
          } else {
            return sub_op{single};
          }
        },
        one));
    if (pending.reqs.size() >= k_sizes[group % std::size(k_sizes)]) {
      flush();
    }
  }
  flush();
  return out;
}

// How many requests of each refused kind the engine counted over all the runs
// in this process, so a test can require that every refusal cause happens.
struct refusal_totals {
  std::atomic<std::uint64_t> bad_price{0};
  std::atomic<std::uint64_t> no_node{0};
  std::atomic<std::uint64_t> no_ticket{0};
  std::atomic<std::uint64_t> stale{0};
};
inline refusal_totals g_refusals;
// The same, counted only across process() calls: the engine's no_node and
// no_ticket counters, before and after each block. (A block can hold only the
// refusals run_block can foresee, so this says that blocks do reach them.)
inline refusal_totals g_block_refusals;

// The most lots a 16-bit running total holds, so the largest order an engine
// without wide orders accepts (allow_wide_orders = false).
inline constexpr std::uint32_t k_largest_16_bit_total = 65535;

// For a policy without wide orders: a copy of `ops` in which every order that may
// rest is at most 65,535 lots (an add that is not immediate-or-cancel, and the
// new quantity of an amend that picks one). Quantities that an amend derives
// from the resting order's size are cut where they are derived (in run_ops).
inline std::vector<op> cut_resting_sizes(std::vector<op> ops) {
  const auto cut = [](std::uint32_t qty) {
    return qty > k_largest_16_bit_total ? k_largest_16_bit_total : qty;
  };
  const auto cut_sub = [&](sub_op& sub) {
    if (auto* add = std::get_if<add_op>(&sub)) {
      if (!add->ioc) add->qty = cut(add->qty);
    } else if (auto* amend = std::get_if<amend_op>(&sub)) {
      amend->qty_sel = cut(amend->qty_sel);
    }
  };
  for (op& one : ops) {
    if (auto* block = std::get_if<block_op>(&one)) {
      for (sub_op& sub : block->reqs) cut_sub(sub);
    } else if (auto* add = std::get_if<add_op>(&one)) {
      if (!add->ioc) add->qty = cut(add->qty);
    } else if (auto* amend = std::get_if<amend_op>(&one)) {
      amend->qty_sel = cut(amend->qty_sel);
    }
  }
  return ops;
}

// Runs `ops` against lob::rt_engine<Policy> and a reference model built from
// per-instrument, per-side, per-price FIFO deques, requiring identical
// observable behaviour at every step. The model also mirrors the ticket table
// (free list, generations, retirement), so it predicts every handle value the
// engine returns, and keeps a graveyard of dead handles from which stale
// cancels and amends are sent.
template <class Policy>
void run_ops(std::uint32_t instrument_count_sel, bool reverse_drain,
             bool as_blocks, const std::vector<op>& given_ops) {
  // With as_blocks the requests go through process() in blocks instead of one
  // call each. Not the very same sequence: a block is built against the model
  // before it runs, so run_block leaves out the adds and amends whose outcome
  // under a nearly full pool it cannot foresee (see there). Single calls fuzz
  // those.
  // Without wide orders (16 bits, allow_wide_orders off) an order that may rest
  // must be at most 65,535 lots: cut the generated ones to it. Whatever else the
  // test derives from a resting size is cut where it is derived (fit_resting).
  constexpr bool k_cut_resting =
      Policy::total_bits == 16 && !Policy::allow_wide_orders;
  const auto fit_resting = [](std::uint32_t qty) {
    if constexpr (k_cut_resting) {
      return qty > k_largest_16_bit_total ? k_largest_16_bit_total : qty;
    } else {
      return qty;
    }
  };
  std::vector<op> ops = as_blocks ? in_blocks(given_ops) : given_ops;
  if constexpr (k_cut_resting) ops = cut_resting_sizes(std::move(ops));
  // NOLINTNEXTLINE(readability-identifier-naming): "book" is taken
  using Book = lob::rt_engine<Policy>;
  using handle_t = typename Book::handle;
  using side_t = typename Book::side;
  using tif_t = typename Book::time_in_force;
  constexpr std::uint8_t k_buy = 0;
  constexpr std::uint8_t k_sell = 1;
  constexpr std::uint32_t k_gen_max = static_cast<std::uint32_t>(
      (std::uint64_t{1} << Policy::generation_bits) - 1U);
  constexpr std::uint64_t k_gen_one = make_handle(0, 1);
  constexpr std::size_t k_graveyard_max = 256;

  const std::uint32_t instrument_count = 1U + (instrument_count_sel % 3U);
  Book book(instrument_count);
  const std::uint32_t levels = Book::levels_per_book;

  // What this run saw the engine do, tallied at every call, so the engine's
  // own counters can be held against it at the end (rt_stats_check.hpp).
  rt_check::Observed seen;
  seen.counts_fills = true;
  using result_t = typename Book::result;
  const auto note_add = [&](const result_t& res, bool immediate) {
    rt_check::observe_add<result_t, handle_t>(seen, res, immediate);
  };
  const auto note_cancel = [&](bool cancelled) {
    ++seen.cancel_calls;
    seen.cancel_stale += cancelled ? 0U : 1U;
  };
  const auto note_amend = [&](const result_t& res, std::uint32_t new_price) {
    rt_check::observe_amend<result_t, handle_t>(seen, res,
                                                  new_price >= levels);
  };
  // A price outside the book, from an op's price_over (never 0).
  const auto outside_book = [&](std::uint32_t over) {
    return over >= 0xFFFFFF00U ? over : levels - 1U + over;
  };
  const auto do_add = [&](std::uint32_t instrument, side_t side,
                          std::uint32_t price, std::uint32_t qty,
                          std::uint32_t owner, auto&& fill, tif_t tif) {
    const auto counted_fill = [&](std::uint32_t ticket, std::uint32_t owner_id,
                                  std::uint32_t fill_qty, std::uint32_t fill_price,
                                  std::uint32_t leaves) {
      ++seen.fill_calls;
      fill(ticket, owner_id, fill_qty, fill_price, leaves);
    };
    const result_t res =
        book.add(instrument, side, price, qty, owner, counted_fill, tif);
    note_add(res, tif == tif_t::immediate_or_cancel);
    return res;
  };
  const auto do_cancel = [&](handle_t handle) {
    const bool cancelled = book.cancel(handle);
    note_cancel(cancelled);
    return cancelled;
  };
  const auto do_amend = [&](handle_t handle, std::uint32_t price,
                            std::uint32_t qty, auto&& fill) {
    const auto counted_fill = [&](std::uint32_t ticket, std::uint32_t owner_id,
                                  std::uint32_t fill_qty, std::uint32_t fill_price,
                                  std::uint32_t leaves) {
      ++seen.fill_calls;
      fill(ticket, owner_id, fill_qty, fill_price, leaves);
    };
    const result_t res = book.amend(handle, price, qty, counted_fill);
    note_amend(res, price);
    return res;
  };

  struct model_order {
    std::uint32_t id;  // the owner
    std::uint32_t qty;
    std::uint64_t h;  // the handle the engine must have given it
    // Whether it came to rest too big for a 16-bit total, so in a wide node of
    // its own. It stays there, alone, however small it gets.
    bool wide = false;
  };
  constexpr bool has_wide_nodes =
      Policy::total_bits == 16 && Policy::allow_wide_orders;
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
        h = make_handle(t, ++t_gen[t]);
        return true;
      }
    }
    if (t_fresh < Book::max_live_orders) {
      const std::uint32_t t = t_fresh++;
      t_gen[t] = 1;
      h = make_handle(t, t_gen[t]);
      return true;
    }
    return false;
  };
  // The order named by h is gone: its ticket is free and h is dead for good.
  const auto t_release = [&](std::uint64_t h) {
    t_free.push_back(ticket_of(h));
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
      fills.push_back({ticket_of(front.h), front.id, take,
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
        model[instrument][side][price].push_back(
            {id, remaining, h,
             has_wide_nodes &&
                 remaining > std::numeric_limits<std::uint16_t>::max()});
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
  // The price a stale amend carries: one time in five a price outside the book.
  // The engine looks at the handle before the price, so the answer must be
  // "stale" either way (and never counted as a refused bad price).
  const auto stale_amend_price = [&](const stale_op& stale) {
    return stale.qty_sel % 5U == 0U
               ? outside_book(1U + stale.price_sel % 300U)
               : cluster_price(stale.price_sel);
  };
  const auto forge_handle = [&](const stale_op& o) {
    std::uint64_t h = ~std::uint64_t{0};
    switch (kind_of(o)) {
      case stale_kind::graveyard:
        if (!graveyard.empty()) {
          h = graveyard[o.ref_sel % graveyard.size()];
        }
        break;
      case stale_kind::null_handle:
        h = 0;
        break;
      case stale_kind::all_ones:
        break;
      case stale_kind::generation_high:
        if (!live.empty()) {
          h = live[pick_live_index(o.ref_sel, live.size())].h + k_gen_one;
        }
        break;
      case stale_kind::generation_low:
        if (!live.empty()) {
          h = live[pick_live_index(o.ref_sel, live.size())].h - k_gen_one;
        }
        break;
      case stale_kind::unissued_ticket:
        // Generation 0 included: a ticket not yet issued has a zeroed entry.
        h = make_handle(t_fresh + (o.ref_sel % 3U), (o.ref_sel >> 8U) % 5U);
        break;
      case stale_kind::out_of_range_ticket: {
        static constexpr std::uint32_t k_far[] = {0x7FFFFFFFU, 0x80000000U,
                                                  0xFFFFFFFFU, 0x80000001U};
        const std::uint32_t ticket =
            (o.ref_sel & 1U) != 0
                ? static_cast<std::uint32_t>(Book::max_live_orders) +
                      ((o.ref_sel >> 1U) % 1000U)
                : k_far[(o.ref_sel >> 1U) % std::size(k_far)];
        h = make_handle(ticket, (o.ref_sel >> 8U) % 5U);
        break;
      }
      case stale_kind::count:
      case stale_kind::noise:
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
    bool rejected = false;          // refused: a price outside the book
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
    // True while nothing in this block could have changed the node pool or the
    // ticket table: only refused requests and stale handles so far.
    bool pool_untouched = true;
    for (const sub_op& sub : subs) {
      expected e;
      if (const auto* o = std::get_if<add_op>(&sub)) {
        std::uint32_t id32;
        if (!alloc_id(id32)) {
          continue;
        }
        const std::uint32_t inst = o->instrument_sel % instrument_count;
        const std::uint8_t side_u8 = o->side_sel & 1U;
        // An add the engine must refuse: nothing changes, the model is not
        // told, the whole quantity comes back.
        const auto push_refused_add = [&](std::uint32_t refused_price) {
          e.kind = request_kind::add;
          e.rejected = true;
          e.remaining = o->qty;
          e.total_after = model_total;
          reqs.push_back({.handle = 0,
                          .owner = id32,
                          .reserved0 = 0,
                          .instrument = inst,
                          .price = refused_price,
                          .qty = o->qty,
                          .type = static_cast<std::uint8_t>(
                              lob::request_type::add),
                          .side = side_u8,
                          .tif = static_cast<std::uint8_t>(
                              o->ioc ? tif_t::immediate_or_cancel
                                     : tif_t::rest),
                          .flags = 0});
          exps.push_back(std::move(e));
          free_ids.push_back(id32);
        };
        if (o->price_over != 0) {
          // Outside the book: refused whatever the pools hold.
          push_refused_add(outside_book(o->price_over));
          continue;
        }
        const std::uint32_t price = cluster_price(o->price_sel);
        if (!o->ioc &&
            o->qty > k_u32_max - model_level_total(inst, side_u8, price)) {
          free_ids.push_back(id32);
          continue;
        }
        // The two refusals the model can foresee. An order that rests, meets
        // nothing and finds no ticket left is refused, whatever else holds.
        // One that meets nothing, goes to an empty level and finds no node
        // free needs a new node, so it is refused too, provided nothing
        // earlier in this block could have freed one (a cancel, a fill, a
        // merge): `pool_untouched` says that. Any other request that might
        // run short of nodes or tickets is left out of the block, as below.
        if (!o->ioc && model_first(inst, side_u8, price) == nullptr &&
            (t_capacity() == 0 ||
             (pool_untouched && book.free_nodes() == 0 &&
              model[inst][side_u8][price].empty()))) {
          push_refused_add(price);
          continue;
        }
        if (!safe) {
          free_ids.push_back(id32);
          continue;
        }
        pool_untouched = false;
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
             .price = st->amend ? stale_amend_price(*st)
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
          pool_untouched = false;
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
          if (kind_of(*o) == amend_kind::change_price && o->price_over != 0) {
            // A price outside the book: refused, the order stays as it was
            // and keeps its handle.
            e.kind = request_kind::amend;
            e.rejected = true;
            e.remaining = o->qty_sel;
            e.resting_h = entry.h;
            e.total_after = model_total;
            reqs.push_back(
                {.handle = entry.h,
                 .owner = 0,
                 .reserved0 = 0,
                 .instrument = entry.instrument,
                 .price = outside_book(o->price_over),
                 .qty = o->qty_sel,
                 .type = static_cast<std::uint8_t>(lob::request_type::amend),
                 .side = entry.side,
                 .tif = 0,
                 .flags = 0});
            exps.push_back(std::move(e));
            continue;
          }
          pool_untouched = false;
          auto& dq = model[entry.instrument][entry.side][entry.price];
          const auto it = std::find_if(
              dq.begin(), dq.end(),
              [&](const model_order& mo) { return mo.id == entry.id; });
          const std::uint32_t qty_cur = it->qty;
          std::uint32_t new_price = entry.price;
          std::uint32_t new_qty = qty_cur;
          if (kind_of(*o) == amend_kind::reduce_qty && qty_cur > 1) {
            new_qty = 1U + (o->qty_sel % (qty_cur - 1));
          } else if (kind_of(*o) == amend_kind::increase_qty) {
            new_qty = qty_cur + 1U + (o->qty_sel % k_qty_up_jitter);
          } else if (kind_of(*o) == amend_kind::change_price) {
            new_price = cluster_price(o->price_sel);
            new_qty = o->qty_sel;
          }
          new_qty = fit_resting(new_qty);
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
    const auto fill_cb = [&](std::uint32_t rticket, std::uint32_t rowner,
                             std::uint32_t rqty, std::uint32_t rprice,
                             std::uint32_t rleaves) {
      ++seen.fill_calls;
      cur.push_back({rticket, rowner, rqty, rprice, rleaves});
    };
    const auto done_cb = [&](std::size_t i,
                             const typename Book::result& res) {
      // That done() is called once per request, in order, is process()'s own
      // postcondition (checked by its contract); only the index is used here.
      ASSERT_LT(i, exps.size());
      switch (static_cast<lob::request_type>(reqs[i].type)) {
        case lob::request_type::add:
          note_add(res, static_cast<tif_t>(reqs[i].tif) ==
                            tif_t::immediate_or_cancel);
          break;
        case lob::request_type::cancel:
          note_cancel(!res.stale);
          break;
        case lob::request_type::amend:
          note_amend(res, reqs[i].price);
          break;
      }
      const expected& e = exps[i];
      ASSERT_EQ(res.rejected, e.rejected)
          << "op " << r << " req " << i << " rejected";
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
    // What the engine says about refusals, before this block, to count the ones
    // this block caused.
    std::uint64_t no_node_before = 0;
    std::uint64_t no_ticket_before = 0;
    if constexpr (Policy::collect_stats) {
      no_node_before = book.stats().requests_rejected_no_node;
      no_ticket_before = book.stats().requests_rejected_no_ticket;
    }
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
    if constexpr (Policy::collect_stats) {
      g_block_refusals.no_node +=
          book.stats().requests_rejected_no_node - no_node_before;
      g_block_refusals.no_ticket +=
          book.stats().requests_rejected_no_ticket - no_ticket_before;
    }
    if (!reqs.empty()) {
      ++seen.blocks_by_size[rt_check::block_class(reqs.size())];
    }
  };

  for (std::size_t r = 0; r < ops.size(); ++r) {
    if (const auto* o = std::get_if<add_op>(&ops[r])) {
      std::uint32_t id32;
      if (alloc_id(id32)) {
        const std::uint32_t inst = o->instrument_sel % instrument_count;
        const std::uint8_t side_u8 = o->side_sel & 1U;
        const bool off_book = o->price_over != 0;
        const std::uint32_t price =
            off_book ? outside_book(o->price_over) : cluster_price(o->price_sel);
        const std::uint32_t qty = o->qty;
        const bool ioc = o->ioc;
        // add()'s precondition (when it may rest, inside the book): the
        // level's total after the add must not exceed 0xFFFFFFFF, checked
        // against the model's own total. A price outside the book is not a
        // precondition: it is refused. Pool exhaustion (nodes or tickets) is
        // refused too, via result::rejected.
        if (ioc || off_book ||
            qty <= k_u32_max - model_level_total(inst, side_u8, price)) {
          std::vector<fill_t> actual_fills;
          const model_order* first =
              off_book ? nullptr : model_first(inst, side_u8, price);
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
          if (no_ticket || book.free_nodes() == 0 || off_book) {
            before = snapshot();
          }
          const auto res = do_add(
              inst, static_cast<side_t>(side_u8), price, qty, id32,
              [&](std::uint32_t rticket, std::uint32_t rowner,
                  std::uint32_t rqty, std::uint32_t rprice,
                  std::uint32_t rleaves) {
                actual_fills.push_back(
                    {rticket, rowner, rqty, rprice, rleaves});
              },
              ioc ? tif_t::immediate_or_cancel : tif_t::rest);
          ASSERT_TRUE(!res.rejected || !ioc || off_book)
              << "op " << r
              << " add() rejected an immediate_or_cancel order, which never "
                 "rests";
          ASSERT_EQ(res.rejected && off_book, off_book)
              << "op " << r << " add() at a price outside the book not refused";
          ASSERT_FALSE(res.stale) << "op " << r << " add() reported stale";
          if (crosses) {
            ASSERT_EQ(res.rejected, must_reject)
                << "op " << r << " add() marketable order: reject rule";
          }
          if (res.rejected) {
            // Atomic: no fills, the whole quantity left, nothing changed. The
            // model is not touched (ref_add would trade).
            // (That nothing was filled or rested is the add's own
            // postcondition.)
            ASSERT_EQ(res.remaining, qty) << "op " << r << " rejected add";
            ASSERT_EQ(snapshot(), before)
                << "op " << r << " a rejected add changed the engine";
            // A passive order is rejected only for want of a ticket or node
            // (a marketable one is covered by the rule above).
            ASSERT_TRUE(off_book || crosses || no_ticket ||
                        book.free_nodes() == 0)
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
        ASSERT_TRUE(do_cancel(handle_t{entry.h}))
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
        const auto res = do_amend(
            handle_t{h}, stale_amend_price(*st),
            1U + (st->qty_sel % k_qty_up_jitter),
            [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                std::uint32_t) { ADD_FAILURE() << "a stale amend filled"; });
        ASSERT_TRUE(res.stale) << "op " << r << " stale amend not refused";
        ASSERT_FALSE(res.rejected);
        ASSERT_EQ(res.resting, handle_t{});
        ASSERT_EQ(res.filled, 0U);
        ASSERT_EQ(res.remaining, 0U);
      } else {
        ASSERT_FALSE(do_cancel(handle_t{h}))
            << "op " << r << " stale cancel not refused";
      }
      ASSERT_EQ(snapshot(), before)
          << "op " << r << " a refused request changed the engine";
    } else if (const auto* off = std::get_if<amend_op>(&ops[r]);
               off != nullptr && kind_of(*off) == amend_kind::change_price && off->price_over != 0) {
      // An amend to a price outside the book: refused, the order stays as it
      // was and keeps its handle.
      if (!live.empty()) {
        const Live entry = live[pick_live_index(off->ref_sel, live.size())];
        const std::vector<std::uint64_t> before = snapshot();
        const auto res = do_amend(
            handle_t{entry.h}, outside_book(off->price_over), off->qty_sel,
            [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                std::uint32_t) { ADD_FAILURE() << "a refused amend filled"; });
        ASSERT_TRUE(res.rejected) << "op " << r << " bad-price amend accepted";
        ASSERT_FALSE(res.stale);
        ASSERT_EQ(res.resting.value(), entry.h)
            << "op " << r << " refused amend lost the order's handle";
        ASSERT_EQ(res.remaining, off->qty_sel);
        ASSERT_EQ(snapshot(), before)
            << "op " << r << " a refused amend changed the engine";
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
        if (kind_of(*o) == amend_kind::reduce_qty && qty_cur > 1) {
          new_qty = 1U + (o->qty_sel % (qty_cur - 1));
        } else if (kind_of(*o) == amend_kind::increase_qty) {
          new_qty = qty_cur + 1U + (o->qty_sel % k_qty_up_jitter);
        } else if (kind_of(*o) == amend_kind::change_price) {
          new_price = cluster_price(o->price_sel);
          new_qty = o->qty_sel;
        }
        new_qty = fit_resting(new_qty);
        bool want_in_place = new_price == entry.price && new_qty <= qty_cur;
        // Mirrors add()'s own overflow precondition at the destination level
        // (checked against the model's total); stay inside it. Pool
        // exhaustion, unlike this, is refused: amend() reports it via
        // result::rejected, exercised below instead of dodged.
        if (!want_in_place) {
          const std::uint64_t dest_total =
              model_level_total(entry.instrument, entry.side, new_price);
          if (new_qty > k_u32_max - dest_total) {
            new_price = entry.price;
            new_qty = qty_cur;
            want_in_place = true;
          }
        }
        std::vector<fill_t> actual_fills;
        const auto res = do_amend(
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
          // The order goes back behind the orders already at its new price,
          // which the model knows now that this order has left. If there are
          // fewer of them than a node has slots, the last node has a free
          // slot, and if their lots plus this order's fit a node's running
          // total, they fit it: the order joins that node and needs no free
          // node. The exception is a last node that is wide: nothing may join
          // it, even after its one order has shrunk to a few lots.
          const std::uint64_t others_lots =
              model_level_total(entry.instrument, entry.side, new_price);
          const auto& others = model[entry.instrument][entry.side][new_price];
          const bool fits_behind_the_others =
              !others.empty() && others.size() < Book::slots_per_node &&
              !others.back().wide &&
              others_lots + new_qty <=
                  std::numeric_limits<std::conditional_t<
                      Policy::total_bits == 16, std::uint16_t,
                      std::uint32_t>>::max();
          auto [fills2, filled2, remaining2, resting2, h2] =
              ref_add(entry.instrument, entry.side, new_price, new_qty,
                      entry.id, res.rejected, entry.h);
          (void)h2;
          // amend() reuses its ticket, so only a full node pool justifies a
          // reject.
          ASSERT_TRUE(!res.rejected || book.free_nodes() == 0)
              << "op " << r << " amend() rejected with free nodes left";
          ASSERT_FALSE(res.rejected && fits_behind_the_others)
              << "op " << r
              << " amend() rejected an order that fits the last node of its level";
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
    ASSERT_TRUE(do_cancel(handle_t{entry.h}));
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
    ASSERT_FALSE(do_cancel(handle_t{h})) << "a dead handle cancelled";
  }
  for (std::uint32_t inst = 0; inst < instrument_count; ++inst) {
    for (const std::uint8_t side_u8 : {k_buy, k_sell}) {
      const std::uint32_t aggressive_price = side_u8 == k_buy ? levels - 1 : 0;
      bool filled_anything = false;
      do_add(
          inst, static_cast<side_t>(side_u8), aggressive_price,
          k_drain_probe_qty, 0U,
          [&](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
              std::uint32_t) { filled_anything = true; },
          tif_t::immediate_or_cancel);
      ASSERT_FALSE(filled_anything)
          << "add() filled something after draining every order";
    }
  }
  // With the counters on, every one of them must agree with the tally above
  // and with the others (the relations are listed in rt_stats_check.hpp).
  if constexpr (Policy::collect_stats) {
    EXPECT_TRUE(rt_check::counters_consistent(book, seen, true,
                                                instrument_count, "fuzz run"));
    g_refusals.bad_price += book.stats().requests_rejected_bad_price;
    g_refusals.no_node += book.stats().requests_rejected_no_node;
    g_refusals.no_ticket += book.stats().requests_rejected_no_ticket;
    g_refusals.stale += book.stats().requests_stale;
  }
}

// Tiny pools for the directed tests, in several files.
struct cfg_one_node : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 1;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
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
  static constexpr bool collect_stats = true;
};

// Small merge_delay so a directed test can walk through every tick.
struct cfg_merge_delay4 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 4;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
};

struct cfg_bad_price_small : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 3;
  static constexpr std::size_t node_capacity = 8;
  static constexpr std::size_t max_live_orders = 16;
  static constexpr bool collect_stats = true;
};

// Adds `count` orders at `price`: the first count-1 are qty 1 (cancelled by
// the caller to reach a trigger count), the last is qty `last_qty`, so the
// node's post-cancel total is exactly (count - 1) + last_qty.
template <class Book>
std::vector<typename Book::handle> fill_node(Book& book,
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
void run_due_merge(Book& book, typename Book::handle h,
                          std::uint32_t price, std::uint32_t qty) {
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  const auto res = book.amend(h, price, qty, noop_fill);
  EXPECT_FALSE(res.rejected);
  EXPECT_FALSE(res.stale);
}

// Which neighbour a sparse node is tidied into.
enum class merge_direction { into_node_before, into_node_after };

// The size limit on a merge when the book has no wide nodes (rt32, and rt16
// with allow_wide_orders = false): two nodes whose last totals add up to the
// node's largest total (65,535, or 2^32-1) must fold, and one lot more must
// not. Asked of the node before (the sparse node is the second of two) and of
// the node after (the sparse node is the first of two). `other_total` is the
// last total of the node that receives the orders, `moving_total` that of the
// sparse node that folds away; the two are given separately because the limit
// is written as a subtraction and the two sides of it are not alike.
//
// Example at 16 bits: nodes of 8 orders holding totals 5,535 (receiving) and
// 60,000 (moving) add to 65,535: the moving node folds in and one node is
// freed. With 60,001 the sum is 65,536 and both nodes stay.
//
// How the two nodes get there. Each starts with a full node (slots orders: the
// first slots-1 of 1 lot, the last of the size that sets the total). Cancelling
// slots/2 of the 1-lot orders leaves slots/2 orders and the total
// (slots/2 - 1) + last size. The receiving node is cut first, while the other
// node is still full, so its own tidy-up (due on the next cancel) is refused
// before the sparse node is cut; then the sparse node's tidy-up is due on the
// next no-change amend and is the only one that can run.
//
// `expect_merged` false means both nodes must stay, with the failure counted as
// an overflow on the side asked.
template <class Book>
void expect_merge_total_limit(merge_direction direction,
                              std::uint32_t other_total,
                              std::uint32_t moving_total, bool expect_merged) {
  constexpr std::uint32_t slots = Book::slots_per_node;
  constexpr std::uint32_t half = slots / 2;
  constexpr std::uint32_t price = 10;
  SCOPED_TRACE(::testing::Message()
               << (direction == merge_direction::into_node_before ? "into the node before"
                                                                  : "into the node after")
               << ", receiving total " << other_total << ", moving total "
               << moving_total << (expect_merged ? ", must fold" : ", must not fold"));
  ASSERT_GE(other_total, half);
  ASSERT_GE(moving_total, half);
  Book book(1);
  const bool before = direction == merge_direction::into_node_before;
  // The level's first node, then the second. The sparse node is the second
  // when it folds into the node before, the first when it folds into the next.
  const std::uint32_t first_total = before ? other_total : moving_total;
  const std::uint32_t second_total = before ? moving_total : other_total;
  auto first = fill_node(book, price, slots, first_total - (half - 1), 0);
  auto second = fill_node(book, price, slots, second_total - (half - 1), 100);
  auto& receiving = before ? first : second;
  auto& moving = before ? second : first;
  for (std::uint32_t order = 0; order < half; ++order) {
    book.cancel(receiving[order]);
  }
  // This cancel runs the receiving node's own tidy-up (refused: its neighbour
  // is full), before the sparse node is cut.
  book.cancel(moving[0]);
  for (std::uint32_t order = 1; order < half; ++order) {
    book.cancel(moving[order]);
  }
  const auto stats_before = book.stats();
  const std::size_t free_before = book.free_nodes();
  run_due_merge(book, receiving[half], price, 1);
  const auto stats_after = book.stats();
  EXPECT_EQ(stats_after.merges_due - stats_before.merges_due, 1U);
  if (expect_merged) {
    EXPECT_EQ(book.free_nodes(), free_before + 1);
    EXPECT_EQ(stats_after.failed - stats_before.failed, 0U);
    EXPECT_EQ(stats_after.folded_before - stats_before.folded_before,
              before ? 1U : 0U);
    EXPECT_EQ(stats_after.folded_after - stats_before.folded_after,
              before ? 0U : 1U);
  } else {
    EXPECT_EQ(book.free_nodes(), free_before);
    EXPECT_EQ(stats_after.failed - stats_before.failed, 1U);
    EXPECT_EQ(stats_after.folded_before - stats_before.folded_before, 0U);
    EXPECT_EQ(stats_after.folded_after - stats_before.folded_after, 0U);
    const auto overflow_before =
        stats_after.failed_before.overflow - stats_before.failed_before.overflow;
    const auto overflow_after =
        stats_after.failed_after.overflow - stats_before.failed_after.overflow;
    EXPECT_EQ(overflow_before, before ? 1U : 0U);
    EXPECT_EQ(overflow_after, before ? 0U : 1U);
  }
  // Every order is where the engine says it is, with the size it was given:
  // the level holds exactly the two totals, and each order cancels.
  EXPECT_EQ(book.level_total(0, Book::side::sell, price),
            static_cast<std::uint64_t>(other_total) + moving_total);
  for (std::uint32_t order = half; order < slots; ++order) {
    EXPECT_TRUE(book.cancel(receiving[order])) << "receiving order " << order;
  }
  for (std::uint32_t order = half; order < slots; ++order) {
    EXPECT_TRUE(book.cancel(moving[order])) << "moving order " << order;
  }
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

// One node in the pool, at 32 bits (cfg_one_node is the 16-bit one), for the
// amend that re-adds an order into the last node of its level.
struct cfg32_one_node : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = 1;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
};

// An amend that takes an order out and puts it back needs a free node only if
// the order does not fit in the last node of its level. Here the pool is one
// node, held by sells A (1 lot) and B (1 lot) at one price. Growing A to 2
// lots at that price takes A out (B stays) and puts it behind B in the same
// node, so no node is needed: the amend must succeed with A's own handle, 3
// lots must rest, and a buy of 3 must trade B for 1 and then A for 2. The
// mistake: asking for a free node whenever an order is put back, which would
// refuse this amend and lose the order.
template <class Policy>
void expect_amend_into_tail_needs_no_free_node() {
  using engine_t = lob::rt_engine<Policy>;
  engine_t book(1);
  const auto ignore = [](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) {};
  const auto order_a = book.add(0, engine_t::side::sell, 100, 1, 1, ignore).resting;
  const auto order_b = book.add(0, engine_t::side::sell, 100, 1, 2, ignore).resting;
  ASSERT_NE(order_a, typename engine_t::handle{});
  ASSERT_NE(order_b, typename engine_t::handle{});
  ASSERT_EQ(book.free_nodes(), 0U);
  const auto grown = book.amend(order_a, 100, 2, ignore);
  EXPECT_FALSE(grown.rejected) << "A fits behind B in the one node";
  EXPECT_FALSE(grown.stale);
  EXPECT_EQ(grown.resting, order_a);
  EXPECT_EQ(grown.filled, 0U);
  EXPECT_EQ(grown.remaining, 2U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{3});
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 100), 3U);
  EXPECT_EQ(book.free_nodes(), 0U);
  std::vector<std::array<std::uint32_t, 5>> fills;
  const auto buy = book.add(
      0, engine_t::side::buy, 100, 3, 3,
      [&](std::uint32_t ticket, std::uint32_t owner, std::uint32_t qty,
          std::uint32_t price, std::uint32_t leaves) {
        fills.push_back({ticket, owner, qty, price, leaves});
      });
  EXPECT_EQ(buy.filled, 3U);
  const std::vector<std::array<std::uint32_t, 5>> wanted{
      {ticket_of(order_b), 2, 1, 100, 0}, {ticket_of(order_a), 1, 2, 100, 0}};
  EXPECT_EQ(fills, wanted) << "B first (it kept its place), then A";
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

// Three nodes (the most the pool holds), and a tidy-up on the very next
// cancel or amend.
struct cfg_three_nodes_delay1 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 3;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
};
struct cfg32_three_nodes_delay1 : lob::rt32_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 3;
  static constexpr std::size_t max_live_orders = 64;
  static constexpr bool collect_stats = true;
};

// A sparse node folds into the node BEFORE it when that has room, even if the
// node after it has room too. Which one is chosen shows in how many nodes
// the next adds need, so the pool is three nodes, with S slots to a node
// (16, or 8 at 32 bits). One price level holds 2S+1 one-lot sells, in nodes of
// S, S and 1 order. Cancelling the first S/2 (node 1 is now half empty, S/2)
// and then S/2 from node 2 (also S/2): the first of those cancels runs node
// 1's tidy-up, which finds node 2 full and fails. An unchanged amend of the
// last order runs node 2's: both neighbours have room (S/2 + S/2 = S before,
// S/2 + 1 after). Example at 8 slots: nodes 8, 8, 1; after the cancels 4, 4, 1;
// the tidy-up must give 8, 1 and free one node, not 4, 5.
// Then S/2 more orders join the last node, which must have room for them (1 +
// S/2 of S) so that the free node is still free: a sell at another price needs
// it. Had the fold gone forward, the last node would hold S/2 + 1 and the last
// of the new orders would take the free node.
template <class Policy>
void expect_fold_goes_into_the_node_before() {
  using engine_t = lob::rt_engine<Policy>;
  constexpr std::uint32_t slots = engine_t::slots_per_node;
  constexpr std::uint32_t half = slots / 2;
  constexpr std::uint32_t price = 100;
  engine_t book(1);
  const auto ignore = [](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) {};
  std::vector<typename engine_t::handle> orders;
  for (std::uint32_t order = 0; order < 2 * slots + 1; ++order) {
    const auto placed = book.add(0, engine_t::side::sell, price, 1, order, ignore);
    ASSERT_FALSE(placed.rejected);
    orders.push_back(placed.resting);
  }
  ASSERT_EQ(book.census().live_nodes, 3U);
  ASSERT_EQ(book.free_nodes(), 0U);
  for (std::uint32_t order = 0; order < half; ++order) {
    ASSERT_TRUE(book.cancel(orders[order]));
  }
  for (std::uint32_t order = slots; order < slots + half; ++order) {
    ASSERT_TRUE(book.cancel(orders[order]));
  }
  // The first node's tidy-up has run and failed: the middle node was full.
  EXPECT_EQ(book.stats().merges_due, 1U);
  EXPECT_EQ(book.stats().failed, 1U);
  EXPECT_EQ(book.census().live_nodes, 3U);
  const auto unchanged = book.amend(orders.back(), price, 1, ignore);
  EXPECT_FALSE(unchanged.rejected);
  EXPECT_EQ(unchanged.resting, orders.back());
  EXPECT_EQ(book.stats().merges_due, 2U);
  EXPECT_EQ(book.stats().folded_before, 1U);
  EXPECT_EQ(book.stats().folded_after, 0U);
  EXPECT_EQ(book.stats().failed, 1U);
  const auto census = book.census();
  EXPECT_EQ(census.live_nodes, 2U);
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(lob::rt_node_position::head)][slots - 1], 1U)
      << "the first node holds S orders";
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(lob::rt_node_position::tail)][0], 1U)
      << "the last node still holds its one order";
  EXPECT_EQ(book.free_nodes(), 1U);
  for (std::uint32_t order = 0; order < half; ++order) {
    const auto joined = book.add(0, engine_t::side::sell, price, 1, 1000 + order, ignore);
    ASSERT_FALSE(joined.rejected);
    orders.push_back(joined.resting);
  }
  EXPECT_EQ(book.census().live_nodes, 2U) << "the new orders joined the last node";
  EXPECT_EQ(book.free_nodes(), 1U);
  const auto elsewhere = book.add(0, engine_t::side::sell, price + 1, 1, 2000, ignore);
  EXPECT_FALSE(elsewhere.rejected) << "the free node is still there for another price";
  EXPECT_EQ(book.census().live_nodes, 3U);
  // Nothing was lost or reordered: the level trades in arrival order.
  std::vector<std::uint32_t> traded;
  const std::uint32_t resting_at_price = slots + 1 + half;
  book.add(0, engine_t::side::buy, price, resting_at_price, 3000,
           [&](std::uint32_t ticket, std::uint32_t, std::uint32_t, std::uint32_t,
               std::uint32_t) { traded.push_back(ticket); });
  std::vector<std::uint32_t> wanted;
  for (std::uint32_t order = half; order < slots; ++order) {
    wanted.push_back(ticket_of(orders[order]));
  }
  for (std::uint32_t order = slots + half; order < orders.size(); ++order) {
    wanted.push_back(ticket_of(orders[order]));
  }
  EXPECT_EQ(traded, wanted);
}

// 1-bit generations: each ticket serves one order and is then retired.
struct cfg_one_bit_gen : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 4;
  static constexpr std::uint32_t generation_bits = 1;
  static constexpr bool collect_stats = true;
};

void run_default(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_merge_delay1(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_merge_delay64(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_gen3(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_gen1(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_gen2_small(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_tiny_lookahead(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_small_levels(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_big_levels(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_stats(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_no_wide(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run_no_wide_merge_delay1(std::uint32_t instrument_count_sel, bool reverse_drain,
         bool as_blocks, const std::vector<op>& ops);
void run32_default(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run32_small_pool(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run32_merge_delay1(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);
void run32_gen3(std::uint32_t instrument_count_sel, bool reverse_drain, bool as_blocks,
         const std::vector<op>& ops);

}  // namespace rt_fuzz

// Each fuzzed config has one free function (declared above, defined and
// registered with FUZZ_TEST in one of the rt_fuzz_run_*.cpp files), so the
// directed tests that run every config can call them from any file.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): wires run_ops<Policy> (the
// template helper) to its own free function and FUZZ_TEST, once per config;
// the alternative is ten near-identical copy-pasted blocks.
#define RT_ENGINE_FUZZ_TEST(ConfigType, Name)                            \
  void rt_fuzz::Name(std::uint32_t instrument_count_sel,                 \
                       bool reverse_drain, bool as_blocks,                 \
                       const std::vector<rt_fuzz::op>& ops) {            \
    rt_fuzz::run_ops<rt_fuzz::ConfigType>(instrument_count_sel,        \
                                              reverse_drain, as_blocks,    \
                                              ops);                        \
  }                                                                        \
  FUZZ_TEST(RTEngineFuzz, Name)                                          \
      .WithDomains(fuzztest::InRange<std::uint32_t>(0, 2),                 \
                   fuzztest::Arbitrary<bool>(),                            \
                   fuzztest::Arbitrary<bool>(), rt_fuzz::ops_domain())
