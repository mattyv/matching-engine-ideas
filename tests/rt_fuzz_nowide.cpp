// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_nowide.cpp - directed tests of the 16-bit engine with wide orders switched off
// (Policy::allow_wide_orders = false): 65,535 lots is the largest order that may rest, an
// immediate-or-cancel order may be any size, the precondition is caught in debug builds, and no counter ever
// mentions a wide node. The fuzzed configs are cfg_no_wide and cfg_no_wide_merge_delay1 (rt_fuzz_run_f.cpp).
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
//
// Every test here is about the 16-bit engine without wide orders; the 32-bit engine never has wide nodes, and
// the setting has no effect on it.
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

namespace {

// Levels and nodes few, and a tidy-up on the very next cancel, so each step has one answer.
struct cfg_no_wide_directed : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr bool collect_stats = true;
  static constexpr bool allow_wide_orders = false;
};
using engine_t = lob::rt_engine<cfg_no_wide_directed>;

const auto k_ignore_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                               std::uint32_t, std::uint32_t) {};

struct taken_fill {
  std::uint32_t ticket, qty, leaves;
  bool operator==(const taken_fill&) const = default;
};

// Buys `qty` (immediate-or-cancel) at `price`; returns what was filled and the fills in order.
struct sweep_result {
  std::uint32_t filled;
  std::vector<taken_fill> fills;
};
sweep_result sweep(engine_t& book, std::uint32_t price, std::uint32_t qty) {
  sweep_result result{};
  result.filled =
      book.add(
              0, engine_t::side::buy, price, qty, 9,
              [&](std::uint32_t ticket, std::uint32_t, std::uint32_t taken,
                  std::uint32_t, std::uint32_t leaves) {
                result.fills.push_back({ticket, taken, leaves});
              },
              engine_t::time_in_force::immediate_or_cancel)
          .filled;
  return result;
}

// No counter and no census figure ever reports a wide node, or an order placed as one.
void expect_no_wide_nodes(const engine_t& book) {
  EXPECT_EQ(book.stats().add_wide_order, 0U);
  EXPECT_EQ(book.stats().add_new_node_tail_wide, 0U);
  EXPECT_EQ(book.stats().failed_before.wide, 0U);
  EXPECT_EQ(book.stats().failed_after.wide, 0U);
  EXPECT_EQ(book.census().wide_nodes, 0U);
}

// The largest order that may rest, exactly 65,535 lots, fills a node's total. It rests and trades
// like any other, and any order after it opens a node of its own (the total would pass 65,535).
// Price 3: a 65,535-lot order, then 1 lot (a new node, counted as an overflow opening). An
// immediate-or-cancel buy of 200,000 takes both (65,536 lots) and drops the rest.
TEST(RTEngineNoWide, ExactlyTheLargestTotalRestsAndTrades) {
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto big = book.add(0, sell, 3, 65535, 1, k_ignore_fills);
  ASSERT_FALSE(big.rejected);
  EXPECT_EQ(book.level_total(0, sell, 3), 65535U);
  EXPECT_EQ(book.census().live_nodes, 1U);
  const auto one = book.add(0, sell, 3, 1, 2, k_ignore_fills);
  ASSERT_FALSE(one.rejected);
  EXPECT_EQ(book.census().live_nodes, 2U);
  EXPECT_EQ(book.stats().add_new_node_totals_overflow, 1U);
  EXPECT_EQ(book.level_total(0, sell, 3), 65536U);
  const sweep_result swept = sweep(book, 3, 200000);
  EXPECT_EQ(swept.filled, 65536U);
  const std::vector<taken_fill> wanted = {{ticket_of(big.resting), 65535, 0},
                                          {ticket_of(one.resting), 1, 0}};
  EXPECT_EQ(swept.fills, wanted);
  EXPECT_EQ(book.resting_lots(), 0U);
  expect_no_wide_nodes(book);
}

// An immediate-or-cancel order bigger than 65,535 lots is fine: it trades against nodes that each
// fit a 16-bit total, and what it cannot fill is dropped. Price 3 holds two orders of 65,535 lots
// (two nodes). A buy of 100,000 fills the first and 34,465 of the second (leaves 31,070); a second
// buy of 100,000 takes the 31,070 left and nothing more.
TEST(RTEngineNoWide, BigImmediateOrCancelTradesAcrossNodes) {
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto first = book.add(0, sell, 3, 65535, 1, k_ignore_fills);
  const auto second = book.add(0, sell, 3, 65535, 2, k_ignore_fills);
  const sweep_result partial = sweep(book, 3, 100000);
  EXPECT_EQ(partial.filled, 100000U);
  const std::vector<taken_fill> wanted = {{ticket_of(first.resting), 65535, 0},
                                          {ticket_of(second.resting), 34465, 31070}};
  EXPECT_EQ(partial.fills, wanted);
  EXPECT_EQ(book.level_total(0, sell, 3), 31070U);
  const sweep_result rest = sweep(book, 3, 100000);
  EXPECT_EQ(rest.filled, 31070U);
  const std::vector<taken_fill> wanted_rest = {{ticket_of(second.resting), 31070, 0}};
  EXPECT_EQ(rest.fills, wanted_rest);
  EXPECT_EQ(book.resting_lots(), 0U);
  // Nothing resting: an immediate-or-cancel order of any size is dropped whole.
  EXPECT_EQ(sweep(book, 3, 3000000000U).filled, 0U);
  expect_no_wide_nodes(book);
}

// An amend to exactly 65,535 lots is fine too (the new quantity may rest): an order of 10 grows to
// 65,535 (it goes to the back, keeping its handle) and then shrinks to 65,534 in place.
TEST(RTEngineNoWide, AmendToTheLargestTotal) {
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto order = book.add(0, sell, 3, 10, 1, k_ignore_fills);
  const auto grown = book.amend(order.resting, 3, 65535, k_ignore_fills);
  EXPECT_EQ(grown.resting, order.resting);
  EXPECT_EQ(book.level_total(0, sell, 3), 65535U);
  const auto shrunk = book.amend(order.resting, 3, 65534, k_ignore_fills);
  EXPECT_EQ(shrunk.resting, order.resting);
  EXPECT_EQ(book.stats().amend_shrunk_in_place, 1U);
  const sweep_result swept = sweep(book, 3, 65534);
  const std::vector<taken_fill> wanted = {{ticket_of(order.resting), 65534, 0}};
  EXPECT_EQ(swept.fills, wanted);
  expect_no_wide_nodes(book);
}

// An order that may rest must be at most 65,535 lots: a debug build stops one that is not (a release
// build would store the wrong size, which is why the gateway enforces the limit). An
// immediate-or-cancel order of any size is accepted.
TEST(RTEngineContractDeathTest, OversizedRestingAddIsCaught) {
  const auto add_oversized = [] {
    engine_t book(1);
    book.add(0, engine_t::side::sell, 3, 65536, 1, k_ignore_fills);
  };
  EXPECT_DEATH(add_oversized(), "precondition: any_resting_size_fits");
}

TEST(RTEngineContractDeathTest, AmendToAnOversizedQuantityIsCaught) {
  const auto amend_oversized = [] {
    engine_t book(1);
    const auto order = book.add(0, engine_t::side::sell, 3, 5, 1, k_ignore_fills);
    book.amend(order.resting, 3, 65536, k_ignore_fills);
  };
  EXPECT_DEATH(amend_oversized(), "precondition: any_resting_size_fits");
}

TEST(RTEngineContractDeathTest, OversizedImmediateOrCancelIsAccepted) {
  engine_t book(1);
  book.add(0, engine_t::side::sell, 3, 5, 1, k_ignore_fills);
  EXPECT_EQ(sweep(book, 3, 3000000000U).filled, 5U);
}

// The setting does nothing at 32 bits: an rt32 policy that sets it false still has an order above
// 65,535 lots resting (there are no wide nodes either way) and the same layout.
struct cfg_32_no_wide : lob::rt32_default_policy {
  static constexpr bool allow_wide_orders = false;
};
TEST(RTEngineNoWide, HasNoEffectAt32Bits) {
  lob::rt_engine<cfg_32_no_wide> book(1);
  const auto sell = lob::side::sell;
  const auto big = book.add(0, sell, 3, 1000000, 1, k_ignore_fills);
  ASSERT_FALSE(big.rejected);
  EXPECT_EQ(book.level_total(0, sell, 3), 1000000U);
  EXPECT_TRUE(book.cancel(big.resting));
  static_assert(lob::rt_engine<cfg_32_no_wide>::slots_per_node == 8);
}

// What the policy compiles in: wide orders only at 16 bits with allow_wide_orders on.
static_assert(lob::rt_engine<lob::rt16_default_policy>::supports_wide_orders);
static_assert(!lob::rt_engine<cfg_no_wide_directed>::supports_wide_orders);
static_assert(!lob::rt_engine<cfg_32_no_wide>::supports_wide_orders);
static_assert(!lob::rt32_engine<>::supports_wide_orders);
// What follows from the width does not change when wide orders are off.
static_assert(lob::rt_engine<cfg_no_wide_directed>::slots_per_node == 16);

// A node is 64 bytes and its id row 128, as with wide orders on (the layout follows the
// width, not the setting).
TEST(RTEngineNoWide, NodeAndIdRowSizesFollowTheWidthNotTheSetting) {
  engine_t book(1);
  const std::size_t before = book.high_water_bytes();
  ASSERT_FALSE(book.add(0, engine_t::side::sell, 1, 1, 1, k_ignore_fills).rejected);
  EXPECT_EQ(book.high_water_bytes() - before, std::size_t{64 + 128});
}

// The merge's size limit when the book has no wide nodes: two nodes of 8
// orders whose last totals add to exactly 65,535 fold into one; at 65,536
// they stay apart. Both directions, with the moving node larger and smaller
// than the node it joins (the limit is a subtraction, so the two sides are not
// alike). The 16-bit book with wide nodes has the same cases in
// MergeBoundaries; this is the no-wide book's own limit expression.
TEST(RTEngineNoWide, MergeFoldsAtExactlyTheLargestTotalAndNotOneMore) {
  using engine_t = lob::rt_engine<cfg_no_wide_merge_delay1>;
  for (const auto direction : {merge_direction::into_node_before,
                               merge_direction::into_node_after}) {
    for (const std::uint32_t moving_total : {60000U, 5535U, 32768U}) {
      const std::uint32_t other_total = 65535U - moving_total;
      expect_merge_total_limit<engine_t>(direction, other_total, moving_total,
                                         true);
      expect_merge_total_limit<engine_t>(direction, other_total + 1,
                                         moving_total, false);
      expect_merge_total_limit<engine_t>(direction, other_total,
                                         moving_total + 1, false);
    }
  }
}

}  // namespace
