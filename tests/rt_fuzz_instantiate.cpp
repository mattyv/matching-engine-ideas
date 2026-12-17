// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_instantiate.cpp - explicit instantiation of the engine for cfg_stats (so the coverage gate
// sees every member), reset_stats, and counting_row.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

// Explicit instantiation of the engine, its ticket table and its occupancy
// map, for cfg_stats. (Not for the default policy: with the counters off a few
// private members, such as record_merge_failure(), name counters that policy does
// not have, and are never compiled unless called, so they cannot be
// instantiated in full.) llvm-cov gives no count to a
// member of a class template that no test calls (the member is never
// compiled), so the coverage gate (scripts/coverage_gate.py) would not see it
// as unexecuted. Instantiating every member here makes a member no test calls
// show up as a never-executed line, which the gate then reports.
template class lob::rt_engine<cfg_stats>;
template class lob::detail::ticket_table<cfg_stats::max_live_orders,
                                         cfg_stats::generation_bits>;
template class lob::detail::occupancy<cfg_stats::levels_per_book>;
// And for the 32-bit-total engine (8 orders to a node, no wide nodes, a u64 tail
// cache), so that a member no test calls shows there too.
template class lob::rt_engine<cfg32_default>;
// And for 16-bit totals with wide orders off, where every wide-node path is compiled out.
template class lob::rt_engine<cfg_no_wide>;

namespace {

// reset_stats() zeroes every counter and nothing else.
TEST(RTEngineFuzz, ResetStatsZeroesCounters) {
  lob::rt_engine<cfg_stats> book(1);
  const auto ignore = [](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) {};
  const auto resting = book.add(0, lob::side::sell, 10, 5, 1, ignore).resting;
  book.add(0, lob::side::buy, 10, 2, 2, ignore);
  ASSERT_GT(book.stats().requests_add, 0U);
  ASSERT_GT(book.stats().matches, 0U);
  book.reset_stats();
  EXPECT_EQ(book.stats().requests_add, 0U);
  EXPECT_EQ(book.stats().matches, 0U);
  EXPECT_EQ(book.stats().requests_cancel, 0U);
  // The book itself is untouched: 3 lots of the sell still rest.
  EXPECT_EQ(book.resting_lots(), std::uint64_t{3});
  EXPECT_TRUE(book.cancel(resting));
  EXPECT_EQ(book.stats().requests_cancel, 1U);
}

struct cfg_reset_pending : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 2;
  static constexpr std::size_t max_live_orders = 32;
  static constexpr bool collect_stats = true;
};

// Resetting the counters does not forget a tidy-up that is already waiting.
// Two nodes, a tidy-up on the next cancel or amend: 17 one-lot sells make nodes
// of 16 and 1; cancelling the first 8 leaves the first node half empty and puts
// it on the waiting list. After the reset, an amend that changes nothing runs
// that tidy-up: the 8 orders fold into the node after, 9 lots rest in one
// node, a node is free, and the new counters show one tidy-up due and one
// fold. The mistake: emptying the waiting list along with the counters, which
// leaves the half empty node in place and every counter at zero.
TEST(RTEngineFuzz, ResetStatsKeepsAPendingTidyUp) {
  lob::rt_engine<cfg_reset_pending> book(1);
  const auto ignore = [](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) {};
  std::vector<lob::rt_engine<cfg_reset_pending>::handle> orders;
  for (std::uint32_t order = 0; order < 17; ++order) {
    orders.push_back(book.add(0, lob::side::sell, 100, 1, order, ignore).resting);
  }
  for (std::uint32_t order = 0; order < 8; ++order) {
    ASSERT_TRUE(book.cancel(orders[order]));
  }
  ASSERT_EQ(book.stats().merge_triggers[static_cast<std::size_t>(lob::rt_node_position::head)],
            1U);
  ASSERT_EQ(book.free_nodes(), 0U);
  book.reset_stats();
  EXPECT_EQ(book.stats().merge_triggers[static_cast<std::size_t>(lob::rt_node_position::head)],
            0U);
  const auto unchanged = book.amend(orders[16], 100, 1, ignore);
  EXPECT_FALSE(unchanged.rejected);
  EXPECT_EQ(book.stats().merges_due, 1U);
  EXPECT_EQ(book.stats().folded_after, 1U);
  EXPECT_EQ(book.stats().folded_before, 0U);
  EXPECT_EQ(book.stats().failed, 0U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{9});
  EXPECT_EQ(book.level_total(0, lob::side::sell, 100), 9U);
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.free_nodes(), 1U);
  const auto elsewhere = book.add(0, lob::side::sell, 101, 2, 99, ignore);
  EXPECT_FALSE(elsewhere.rejected) << "the freed node takes a new level";
}

}  // namespace

namespace {

// The slot-number rows of the AVX2 node operations are built by
// counting_row() when the program is compiled, so the line coverage of that
// function would show it as never run. Run it here as an ordinary call too (a
// function pointer, so the compiler cannot fold it) and hold it to the plain
// 0, 1, 2, ... it must give.
TEST(RTEngineFuzz, CountingRowCountsUp) {
  using lob::detail::rt16_slots_per_node;
  // Called through a volatile pointer so the compiler cannot fold the call into a
  // compile-time constant: the point is that the table builder runs, so that the
  // coverage gate sees its lines executed.
  auto* volatile build_u16 =
      &lob::detail::node_ops_avx2::counting_row<std::uint16_t,
                                                rt16_slots_per_node>;
  auto row = build_u16();
  for (std::size_t position = 0; position < row.size(); ++position) {
    EXPECT_EQ(row[position], position);
  }
  EXPECT_EQ(row.size(), rt16_slots_per_node);
  // The same for the 32-bit nodes' rows.
  using lob::detail::rt32_slots_per_node;
  auto* volatile build_u32 =
      &lob::detail::node_ops_avx2::counting_row<std::uint32_t,
                                                rt32_slots_per_node>;
  auto row_u32 = build_u32();
  for (std::size_t position = 0; position < row_u32.size(); ++position) {
    EXPECT_EQ(row_u32[position], position);
  }
  EXPECT_EQ(row_u32.size(), rt32_slots_per_node);
}

}  // namespace
