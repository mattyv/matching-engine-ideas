// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_rt32.cpp - directed tests of what differs in the 32-bit-total engine (rt32): 8 orders to a
// node, a tidy-up asked for at 4 orders, orders above 65,535 lots sharing nodes (no wide nodes), a 64-bit tail
// cache, and the policy limits that depend on the width.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
//
// Every test here is about the 32-bit engine. The 16-bit engine's matching directed tests are in the
// other files (rt16_fuzz_capacity.cpp, rt16_fuzz_stats.cpp, ...); a test that holds only at 16 bits says so.
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

namespace {

// A small pool and a tidy-up on the very next cancel, so each step has one answer.
struct cfg32_directed : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr bool collect_stats = true;
};
using engine32_t = lob::rt32_engine<cfg32_directed>;

const auto k_ignore_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                               std::uint32_t, std::uint32_t) {};

using counter_map = std::map<std::string, std::uint64_t>;

// The named counters must equal the values given; every counter not named
// must be zero.
void expect_counters(const engine32_t& book, const counter_map& expected,
                     const char* what) {
  SCOPED_TRACE(what);
  counter_map actual;
  book.stats().for_each_counter(
      [&](const std::string& name, std::uint64_t value) { actual[name] = value; });
  for (const auto& [name, value] : expected) {
    ASSERT_TRUE(actual.contains(name)) << "no counter named " << name;
    EXPECT_EQ(actual[name], value) << name;
  }
  for (const auto& [name, value] : actual) {
    if (!expected.contains(name)) {
      EXPECT_EQ(value, 0U) << name << " should be zero";
    }
  }
}

// A 32-bit engine has no wide nodes and never refuses a node for overflowing
// totals: every counter that names either is zero, and so is the census's.
void expect_no_wide_nodes(const engine32_t& book) {
  book.stats().for_each_counter([&](const std::string& name, std::uint64_t value) {
    if (name.find("wide") != std::string::npos ||
        name.find("overflow") != std::string::npos) {
      EXPECT_EQ(value, 0U) << name << " should be zero at 32 bits";
    }
  });
  EXPECT_EQ(book.census().wide_nodes, 0U);
}

constexpr std::size_t position_index(lob::rt16_node_position position) {
  return static_cast<std::size_t>(position);
}

// Eight orders fill a node; the ninth opens another. Price 3 has orders of 1
// lot. The first makes the level, the next 7 join its tail node (8 of 8 slots
// used: the 8th entry of the census, index 7); the ninth finds the tail full
// and starts a node. At 16 bits that would have been the 17th order.
TEST(RT16EngineRt32, EightOrdersFillANodeAndTheNinthOpensAnother) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  for (std::uint32_t order = 0; order < 8; ++order) {
    ASSERT_FALSE(book.add(0, sell, 3, 1, 10 + order, k_ignore_fills).rejected);
  }
  expect_counters(book,
                  {{"requests_add", 8},
                   {"add_new_level", 1},
                   {"add_joined_tail", 7},
                   {"levels_created", 1},
                   {"node_from_fresh", 1}},
                  "after 8 orders");
  {
    const lob::rt16_census census = book.census();
    EXPECT_EQ(census.live_nodes, 1U);
    EXPECT_EQ(census.live_orders, 8U);
    EXPECT_EQ(census.node_fill[position_index(lob::rt16_node_position::only)][7], 1U);
  }
  ASSERT_FALSE(book.add(0, sell, 3, 1, 20, k_ignore_fills).rejected);
  expect_counters(book,
                  {{"requests_add", 9},
                   {"add_new_level", 1},
                   {"add_joined_tail", 7},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 2}},
                  "after 9 orders");
  const lob::rt16_census census = book.census();
  EXPECT_EQ(census.live_nodes, 2U);
  EXPECT_EQ(census.live_orders, 9U);
  EXPECT_EQ(census.node_fill[position_index(lob::rt16_node_position::head)][7], 1U);
  EXPECT_EQ(census.node_fill[position_index(lob::rt16_node_position::tail)][0], 1U);
  // The census's orders-per-node array is 16 long, and an 8-slot node never
  // reaches the entries past the 8th.
  for (const auto& by_position : census.node_fill) {
    for (std::size_t held = 8; held < by_position.size(); ++held) {
      EXPECT_EQ(by_position[held], 0U);
    }
  }
  EXPECT_EQ(book.level_total(0, sell, 3), 9U);
  expect_no_wide_nodes(book);
}

// A tidy-up is asked for at 4 orders (half of 8), not at 8 or 5, and folds two
// half-empty nodes into one. Price 3 holds 16 orders: node A (orders a0..a7)
// then node B (b0..b7). With a tidy-up on the next cancel:
//   cancel a0, a1, a2 and b0, b1, b2: A and B have 5 each. No trigger.
//   cancel a3: A has 4: queued (head). cancel b3 runs it: B has 5 and 5 + 4 > 8
//     (too full after; nothing before). Then B has 4: queued (tail).
//   cancel a4 runs B's: A has 4, 4 + 4 = 8: B folds into A (before), B is freed.
//     A holds a5, a6, a7 and b4..b7; a4 then goes: 7 orders in one node.
TEST(RT16EngineRt32, TidyUpIsAskedForAtFourOrdersAndFolds) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  for (std::uint32_t order = 0; order < 16; ++order) {
    const auto result = book.add(0, sell, 3, 1, order, k_ignore_fills);
    ASSERT_FALSE(result.rejected);
    handle.push_back(result.resting);
  }
  for (const std::uint32_t order : {0U, 1U, 2U, 8U, 9U, 10U}) {
    ASSERT_TRUE(book.cancel(handle[order]));
  }
  expect_counters(book,
                  {{"requests_add", 16},
                   {"add_new_level", 1},
                   {"add_joined_tail", 14},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 2},
                   {"requests_cancel", 6}},
                  "5 orders in each node: no trigger");
  for (const std::uint32_t order : {3U, 11U, 4U}) {
    ASSERT_TRUE(book.cancel(handle[order]));
  }
  using position = lob::rt16_node_position;
  expect_counters(book,
                  {{"requests_add", 16},
                   {"add_new_level", 1},
                   {"add_joined_tail", 14},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 2},
                   {"requests_cancel", 9},
                   {"merge_triggers_head", 1},
                   {"merge_triggers_tail", 1},
                   {"merges_due", 2},
                   {"failed", 1},
                   {"due_failed_at_head", 1},
                   {"failed_before_no_neighbour", 1},
                   {"failed_after_too_full", 1},
                   {"folded_before", 1},
                   {"due_folded_at_tail", 1},
                   {"orders_moved_in_folds", 4},
                   {"nodes_freed_at_tail", 1}},
                  "folded");
  const lob::rt16_census census = book.census();
  EXPECT_EQ(census.live_nodes, 1U);
  EXPECT_EQ(census.live_orders, 7U);
  EXPECT_EQ(census.node_fill[position_index(position::only)][6], 1U);
  EXPECT_EQ(book.level_total(0, sell, 3), 7U);
  // The orders that moved are found at their new places.
  for (const std::uint32_t order : {5U, 6U, 7U, 12U, 13U, 14U, 15U}) {
    EXPECT_TRUE(book.cancel(handle[order])) << "order " << order;
  }
  EXPECT_EQ(book.resting_lots(), 0U);
  EXPECT_EQ(book.census().live_nodes, 0U);
}

// Orders above 65,535 lots share a node (there is no wide node at 32 bits),
// and are swept, amended and cancelled like any other. Price 4 holds, in
// order: A 70,000, B 1, C 100,000, D 5, E 2,147,483,647 (all in one node).
//   amend C to 90,000: smaller at the same price, so in place.
//   amend B to 200,000: larger, so it goes to the back (and keeps its handle).
//   cancel A.
//   Queue: C 90,000, D 5, E 2,147,483,647, B 200,000.
//   An immediate-or-cancel buy of 100,000 fills C (90,000, leaves 0), D (5,
//   leaves 0) and 9,995 of E (leaves 2,147,473,652).
TEST(RT16EngineRt32, OrdersAbove65535ShareANodeAndAreSweptCancelledAndAmended) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  const std::uint32_t sizes[] = {70000, 1, 100000, 5, 2147483647U};
  std::vector<engine32_t::handle> handle;
  for (std::uint32_t order = 0; order < 5; ++order) {
    const auto result = book.add(0, sell, 4, sizes[order], 100 + order, k_ignore_fills);
    ASSERT_FALSE(result.rejected);
    handle.push_back(result.resting);
  }
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.census().wide_nodes, 0U);
  EXPECT_EQ(book.level_total(0, sell, 4), 70000ULL + 1 + 100000 + 5 + 2147483647ULL);

  const auto shrunk = book.amend(handle[2], 4, 90000, k_ignore_fills);
  EXPECT_EQ(shrunk.resting, handle[2]);
  EXPECT_EQ(book.level_total(0, sell, 4), 70000ULL + 1 + 90000 + 5 + 2147483647ULL);
  const auto moved = book.amend(handle[1], 4, 200000, k_ignore_fills);
  EXPECT_EQ(moved.resting, handle[1]);
  EXPECT_FALSE(moved.rejected);
  EXPECT_TRUE(book.cancel(handle[0]));
  EXPECT_EQ(book.level_total(0, sell, 4), 90000ULL + 5 + 2147483647ULL + 200000);
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.census().live_orders, 4U);

  struct fill_record {
    std::uint32_t ticket, qty, leaves;
  };
  std::vector<fill_record> fills;
  const auto result = book.add(
      0, engine32_t::side::buy, 4, 100000, 7,
      [&](std::uint32_t ticket, std::uint32_t, std::uint32_t qty, std::uint32_t,
          std::uint32_t leaves) { fills.push_back({ticket, qty, leaves}); },
      engine32_t::time_in_force::immediate_or_cancel);
  EXPECT_EQ(result.filled, 100000U);
  ASSERT_EQ(fills.size(), 3U);
  EXPECT_EQ(fills[0].ticket, ticket_of(handle[2]));
  EXPECT_EQ(fills[0].qty, 90000U);
  EXPECT_EQ(fills[0].leaves, 0U);
  EXPECT_EQ(fills[1].ticket, ticket_of(handle[3]));
  EXPECT_EQ(fills[1].qty, 5U);
  EXPECT_EQ(fills[1].leaves, 0U);
  EXPECT_EQ(fills[2].ticket, ticket_of(handle[4]));
  EXPECT_EQ(fills[2].qty, 9995U);
  EXPECT_EQ(fills[2].leaves, 2147473652U);
  EXPECT_EQ(book.level_total(0, sell, 4), 2147473652ULL + 200000);
  // E and B are still live, and nothing else is.
  EXPECT_FALSE(book.cancel(handle[2]));
  EXPECT_FALSE(book.cancel(handle[3]));
  EXPECT_TRUE(book.cancel(handle[4]));
  EXPECT_TRUE(book.cancel(handle[1]));
  EXPECT_EQ(book.resting_lots(), 0U);
  // None of it was wide: the counters never say so.
  EXPECT_EQ(book.stats().add_joined_tail, 5U);  // 4 adds and B's re-add
  EXPECT_EQ(book.stats().add_new_level, 1U);
  expect_no_wide_nodes(book);
}

// The tail cache holds a 32-bit last total (in the top half of a u64) beside
// the free tags. Two orders of 2,147,483,647 and one of 1 take a node's total
// to 4,294,967,295, the most a level may hold: each add must read the right
// total from the cache. Cancelling the middle order must update the cache
// without a branch (the total drops to 2,147,483,648), and the next add must
// join on top of that.
TEST(RT16EngineRt32, TailCacheHoldsA32BitTotal) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  const auto first = book.add(0, sell, 5, 2147483647U, 1, k_ignore_fills);
  const auto middle = book.add(0, sell, 5, 2147483647U, 2, k_ignore_fills);
  const auto last = book.add(0, sell, 5, 1, 3, k_ignore_fills);
  ASSERT_FALSE(first.rejected || middle.rejected || last.rejected);
  EXPECT_EQ(book.level_total(0, sell, 5), 4294967295ULL);
  EXPECT_EQ(book.census().live_nodes, 1U);
  ASSERT_TRUE(book.cancel(middle.resting));
  EXPECT_EQ(book.level_total(0, sell, 5), 2147483648ULL);
  const auto again = book.add(0, sell, 5, 2147483647U, 4, k_ignore_fills);
  ASSERT_FALSE(again.rejected);
  EXPECT_EQ(book.level_total(0, sell, 5), 4294967295ULL);
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.stats().add_joined_tail, 3U);

  struct fill_record {
    std::uint32_t owner, qty, leaves;
  };
  std::vector<fill_record> fills;
  const auto sweep = book.add(
      0, engine32_t::side::buy, 5, 0xFFFFFFFFU, 9,
      [&](std::uint32_t, std::uint32_t owner, std::uint32_t qty, std::uint32_t,
          std::uint32_t leaves) { fills.push_back({owner, qty, leaves}); },
      engine32_t::time_in_force::immediate_or_cancel);
  EXPECT_EQ(sweep.filled, 0xFFFFFFFFU);
  ASSERT_EQ(fills.size(), 3U);
  EXPECT_EQ(fills[0].owner, 1U);
  EXPECT_EQ(fills[0].qty, 2147483647U);
  EXPECT_EQ(fills[1].owner, 3U);
  EXPECT_EQ(fills[1].qty, 1U);
  EXPECT_EQ(fills[2].owner, 4U);
  EXPECT_EQ(fills[2].qty, 2147483647U);
  for (const auto& record : fills) EXPECT_EQ(record.leaves, 0U);
  EXPECT_EQ(book.resting_lots(), 0U);
}

// What one fill reported: the resting order's ticket, its quantity taken and
// what it has left.
struct taken_fill {
  std::uint32_t ticket, qty, leaves;
  bool operator==(const taken_fill&) const = default;
};

// Buys `qty` (immediate-or-cancel) at `price` and returns the fills in order.
std::vector<taken_fill> sweep(engine32_t& book, std::uint32_t price, std::uint32_t qty) {
  std::vector<taken_fill> fills;
  (void)book.add(
      0, engine32_t::side::buy, price, qty, 9,
      [&](std::uint32_t ticket, std::uint32_t, std::uint32_t taken, std::uint32_t,
          std::uint32_t leaves) { fills.push_back({ticket, taken, leaves}); },
      engine32_t::time_in_force::immediate_or_cancel);
  return fills;
}

// A cancel, or an in-place shrink, in a node that is not the level's last must
// leave the tail cache alone. The cache is a u64 here (total << 32 | free
// tags), and the update is branch-free: "is this the tail" becomes an all-ones
// or all-zeros mask, which must be as wide as the cache. A mask only 32 bits
// wide, widened with zeros, would clear the cached total on every such cancel,
// and the next order added to the tail would be given the wrong running total.
//
// Price 3: node A holds eight orders (10 to 17 lots), node B (the tail) holds
// two (100 and 200). Cancel a3 (13 lots), or shrink a3 from 13 to 4 lots, then
// add 1,000 lots to the tail and sweep it all: every fill must be the order's
// own size, the new order's last of all (its running total is B's 300 + 1,000).
void expect_tail_cache_survives(bool shrink_instead_of_cancel) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  std::vector<taken_fill> wanted;
  const std::uint32_t sizes[] = {10, 11, 12, 13, 14, 15, 16, 17, 100, 200};
  for (const std::uint32_t qty : sizes) {
    const auto result = book.add(0, sell, 3, qty, qty, k_ignore_fills);
    ASSERT_FALSE(result.rejected);
    handle.push_back(result.resting);
  }
  ASSERT_EQ(book.census().live_nodes, 2U);
  if (shrink_instead_of_cancel) {
    ASSERT_EQ(book.amend(handle[3], 3, 4, k_ignore_fills).resting, handle[3]);
    EXPECT_EQ(book.stats().amend_shrunk_in_place, 1U);
  } else {
    ASSERT_TRUE(book.cancel(handle[3]));
  }
  const auto added = book.add(0, sell, 3, 1000, 1000, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.stats().add_joined_tail, 9U);  // 7 + 1 (B's 2nd) + the 1,000
  EXPECT_EQ(book.census().live_nodes, 2U);
  for (std::uint32_t order = 0; order < 10; ++order) {
    if (order == 3 && !shrink_instead_of_cancel) continue;
    const std::uint32_t qty = (order == 3) ? 4 : sizes[order];
    wanted.push_back({ticket_of(handle[order]), qty, 0});
  }
  wanted.push_back({ticket_of(added.resting), 1000, 0});
  const std::uint64_t total = 10 + 11 + 12 + (shrink_instead_of_cancel ? 4 : 0) + 14 + 15 +
                              16 + 17 + 100 + 200 + 1000;
  EXPECT_EQ(book.level_total(0, sell, 3), total);
  EXPECT_EQ(sweep(book, 3, static_cast<std::uint32_t>(total)), wanted);
  EXPECT_EQ(book.resting_lots(), 0U);
  expect_no_wide_nodes(book);
}

TEST(RT16EngineRt32, CancelInANonTailNodeLeavesTheTailCacheAlone) {
  expect_tail_cache_survives(false);
}

TEST(RT16EngineRt32, ShrinkInANonTailNodeLeavesTheTailCacheAlone) {
  expect_tail_cache_survives(true);
}

// A tidy-up that folds a half-empty node into the node AFTER it, where that
// node is the level's last, must refresh the tail cache (its total and free
// tags both change). Price 3: node A (a0..a7: 10 to 17 lots, full) then node B
// (b0..b2: 100 to 102 lots, the tail). Cancel a0, a1, a2 (5 left), a3 (4 left:
// queued as the head); the next cancel, b0, runs A's tidy-up first. It folds
// A's four orders into B (3 + 4 = 7 of 8 slots), ahead of B's own, then b0 is
// cancelled (6 orders left). 1,000 lots are then added: they must join B (2
// slots free), at the right running total, so the sweep reports every size.
TEST(RT16EngineRt32, FoldIntoTheNodeAfterRefreshesTheTailCache) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  for (std::uint32_t order = 0; order < 8; ++order) {
    handle.push_back(book.add(0, sell, 3, 10 + order, 0, k_ignore_fills).resting);
  }
  for (std::uint32_t order = 0; order < 3; ++order) {
    handle.push_back(book.add(0, sell, 3, 100 + order, 0, k_ignore_fills).resting);
  }
  ASSERT_EQ(book.census().live_nodes, 2U);
  for (const std::uint32_t order : {0U, 1U, 2U, 3U, 8U}) {
    ASSERT_TRUE(book.cancel(handle[order]));
  }
  EXPECT_EQ(book.stats().folded_after, 1U);
  EXPECT_EQ(book.stats().orders_moved_in_folds, 4U);
  EXPECT_EQ(book.census().live_nodes, 1U);
  const auto added = book.add(0, sell, 3, 1000, 0, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.census().live_nodes, 1U);  // joined the node: 6 + 1 = 7 orders
  EXPECT_EQ(book.stats().add_new_node_tail_full, 1U);  // only B's own start
  std::vector<taken_fill> wanted;
  std::uint64_t total = 0;
  for (const std::uint32_t order : {4U, 5U, 6U, 7U, 9U, 10U}) {
    const std::uint32_t qty = order < 8 ? 10 + order : 100 + (order - 8);
    wanted.push_back({ticket_of(handle[order]), qty, 0});
    total += qty;
  }
  wanted.push_back({ticket_of(added.resting), 1000, 0});
  total += 1000;
  EXPECT_EQ(book.level_total(0, sell, 3), total);
  EXPECT_EQ(sweep(book, 3, static_cast<std::uint32_t>(total)), wanted);
  expect_no_wide_nodes(book);
}

// The same into the node BEFORE: node B is the level's last, so when it folds
// forward into A, A becomes the last and the cache must be refilled from A.
// Price 3: A (a0..a2: 10 to 12 lots, padded to full) then B (b0..b7: 100 to
// 107, full). Cancel
// b0..b3 (4 left: queued as the tail); the next cancel, b4, runs B's tidy-up:
// B's orders move into A (3 + 4 = 7 of 8), B is freed, and b4 is then cancelled
// from its new place. Adding 1,000 lots must join A.
TEST(RT16EngineRt32, FoldIntoTheNodeBeforeRefreshesTheTailCache) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  for (std::uint32_t order = 0; order < 3; ++order) {
    handle.push_back(book.add(0, sell, 3, 10 + order, 0, k_ignore_fills).resting);
  }
  // A must be full for B to start, so pad A with five 1-lot orders and cancel
  // them once B exists (A is left with a0..a2).
  std::vector<engine32_t::handle> filler;
  for (std::uint32_t order = 0; order < 5; ++order) {
    filler.push_back(book.add(0, sell, 3, 1, 0, k_ignore_fills).resting);
  }
  for (std::uint32_t order = 0; order < 8; ++order) {
    handle.push_back(book.add(0, sell, 3, 100 + order, 0, k_ignore_fills).resting);
  }
  ASSERT_EQ(book.census().live_nodes, 2U);
  // The fourth of these cancels queues A's tidy-up (4 orders) and the fifth
  // runs it: B is full, so it fails and A keeps its 3 orders.
  for (const auto& order : filler) ASSERT_TRUE(book.cancel(order));
  const std::uint64_t folded_before_start = book.stats().folded_before;
  for (const std::uint32_t order : {3U, 4U, 5U, 6U, 7U}) {
    ASSERT_TRUE(book.cancel(handle[order]));
  }
  EXPECT_EQ(book.stats().folded_before, folded_before_start + 1);
  EXPECT_EQ(book.stats().failed, 1U);
  EXPECT_EQ(book.census().live_nodes, 1U);
  const auto added = book.add(0, sell, 3, 1000, 0, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.census().live_nodes, 1U);
  std::vector<taken_fill> wanted;
  std::uint64_t total = 0;
  // The orders left: a0..a2 (10, 11, 12) and b5..b7 (105, 106, 107), then 1,000.
  for (const std::uint32_t order : {0U, 1U, 2U, 8U, 9U, 10U}) {
    const std::uint32_t qty = order < 3 ? 10 + order : 100 + (order - 3);
    wanted.push_back({ticket_of(handle[order]), qty, 0});
    total += qty;
  }
  wanted.push_back({ticket_of(added.resting), 1000, 0});
  total += 1000;
  EXPECT_EQ(book.level_total(0, sell, 3), total);
  EXPECT_EQ(sweep(book, 3, static_cast<std::uint32_t>(total)), wanted);
  expect_no_wide_nodes(book);
}

// When the level's last node empties, the node before it becomes the last and
// the level's tail cache is refilled from it (its total and its free tags).
// Price 3: node A holds eight orders (full), node B (the tail) holds three.
// Cancel all three of B (a node of three never asks for a tidy-up). A is the
// tail now and has no free tag, so the next add must open a new node.
TEST(RT16EngineRt32, EmptyingTheLastNodeRefillsTheTailCacheFromAFullNode) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  for (std::uint32_t order = 0; order < 11; ++order) {
    handle.push_back(book.add(0, sell, 3, 10 + order, 0, k_ignore_fills).resting);
  }
  ASSERT_EQ(book.census().live_nodes, 2U);
  for (const std::uint32_t order : {8U, 9U, 10U}) ASSERT_TRUE(book.cancel(handle[order]));
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.stats().nodes_freed_at[position_index(lob::rt16_node_position::tail)], 1U);
  const auto added = book.add(0, sell, 3, 1000, 0, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.census().live_nodes, 2U);
  EXPECT_EQ(book.stats().add_new_node_tail_full, 2U);  // B's first start, and this
  EXPECT_EQ(book.level_total(0, sell, 3), 10ULL + 11 + 12 + 13 + 14 + 15 + 16 + 17 + 1000);
}

// The same with room in the node that becomes last: A holds six (10 to 15
// lots), B three. With B gone, an add of 1,000 lots joins A at its own running
// total (the cache must carry A's last total, 75, not B's), seen in the sweep.
TEST(RT16EngineRt32, EmptyingTheLastNodeRefillsTheTailCacheFromANodeWithRoom) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  std::vector<engine32_t::handle> handle;
  std::vector<engine32_t::handle> filler;
  for (std::uint32_t order = 0; order < 6; ++order) {
    handle.push_back(book.add(0, sell, 3, 10 + order, 0, k_ignore_fills).resting);
  }
  for (std::uint32_t order = 0; order < 2; ++order) {  // pad A to 8, then B starts
    filler.push_back(book.add(0, sell, 3, 1, 0, k_ignore_fills).resting);
  }
  for (std::uint32_t order = 0; order < 3; ++order) {
    handle.push_back(book.add(0, sell, 3, 100 + order, 0, k_ignore_fills).resting);
  }
  ASSERT_EQ(book.census().live_nodes, 2U);
  for (const auto& order : filler) ASSERT_TRUE(book.cancel(order));  // A: 6 orders
  for (const std::uint32_t order : {6U, 7U, 8U}) ASSERT_TRUE(book.cancel(handle[order]));
  EXPECT_EQ(book.census().live_nodes, 1U);
  const auto added = book.add(0, sell, 3, 1000, 0, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.census().live_nodes, 1U);
  std::vector<taken_fill> wanted;
  for (std::uint32_t order = 0; order < 6; ++order) {
    wanted.push_back({ticket_of(handle[order]), 10 + order, 0});
  }
  wanted.push_back({ticket_of(added.resting), 1000, 0});
  EXPECT_EQ(sweep(book, 3, 75 + 1000), wanted);
}

// A node's total of exactly 4,294,967,295 (the most a node may hold), cancelled
// from the front and from the back, then swept. Price 3: front_order =
// 2,147,483,647, middle_order = 2,147,483,647, last_lot = 1 in one node. Cancel the
// front order: the total is 2,147,483,648
// (2^31, which a signed compare sees as negative). Cancel the last lot: 2,147,483,647.
// Add 2,147,483,648 on top: back to 4,294,967,295, and a sweep of that takes
// the middle order then the new one, leaving nothing.
TEST(RT16EngineRt32, ANodeAtTheLargestTotalCanLoseOrdersFromFrontAndBack) {
  engine32_t book(1);
  const auto sell = engine32_t::side::sell;
  const auto front_order = book.add(0, sell, 3, 0x7FFFFFFFU, 0, k_ignore_fills);
  const auto middle_order = book.add(0, sell, 3, 0x7FFFFFFFU, 0, k_ignore_fills);
  const auto last_lot = book.add(0, sell, 3, 1, 0, k_ignore_fills);
  ASSERT_FALSE(front_order.rejected || middle_order.rejected || last_lot.rejected);
  EXPECT_EQ(book.level_total(0, sell, 3), 0xFFFFFFFFULL);
  ASSERT_TRUE(book.cancel(front_order.resting));
  EXPECT_EQ(book.level_total(0, sell, 3), 0x80000000ULL);
  ASSERT_TRUE(book.cancel(last_lot.resting));
  EXPECT_EQ(book.level_total(0, sell, 3), 0x7FFFFFFFULL);
  const auto added = book.add(0, sell, 3, 0x80000000U, 0, k_ignore_fills);
  ASSERT_FALSE(added.rejected);
  EXPECT_EQ(book.level_total(0, sell, 3), 0xFFFFFFFFULL);
  EXPECT_EQ(book.census().live_nodes, 1U);
  const std::vector<taken_fill> wanted = {{ticket_of(middle_order.resting), 0x7FFFFFFFU, 0},
                                          {ticket_of(added.resting), 0x80000000U, 0}};
  EXPECT_EQ(sweep(book, 3, 0xFFFFFFFFU), wanted);
  EXPECT_EQ(book.resting_lots(), 0U);
  expect_no_wide_nodes(book);
}

// A node of the 32-bit engine costs 64 bytes and its id row 64 more (8 entries
// of ticket and owner), against 64 and 128 at 16 bits.
TEST(RT16EngineRt32, NodeAndIdRowAreOneCacheLineEach) {
  engine32_t book(1);
  const std::size_t before = book.high_water_bytes();
  ASSERT_FALSE(book.add(0, engine32_t::side::sell, 1, 1, 1, k_ignore_fills).rejected);
  EXPECT_EQ(book.high_water_bytes() - before, std::size_t{64 + 64});
  lob::rt16_engine<cfg_stats> narrow(1);
  const std::size_t narrow_before = narrow.high_water_bytes();
  ASSERT_FALSE(narrow.add(0, lob::side::sell, 1, 1, 1, k_ignore_fills).rejected);
  EXPECT_EQ(narrow.high_water_bytes() - narrow_before, std::size_t{64 + 128});
}

// The policy limits that follow from the width: the setting is 16 or 32; the
// largest node count is 2^27 at 16 slots (4 tag bits) and 2^28 at 8 (3 tag
// bits); rt32_engine takes only a 32-bit policy.
struct cfg_24_bits : lob::rt16_default_policy {
  static constexpr std::uint32_t total_bits = 24;
};
struct cfg_16_big_pool : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = std::size_t{1} << 28;
};
struct cfg_32_big_pool : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = std::size_t{1} << 28;
};
struct cfg_32_too_big_pool : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = (std::size_t{1} << 28) + 1;
};
static_assert(lob::rt16_policy<lob::rt16_default_policy>);
static_assert(lob::rt16_policy<lob::rt32_default_policy>);
static_assert(lob::rt16_default_policy::total_bits == 16);
static_assert(lob::rt32_default_policy::total_bits == 32);
static_assert(!lob::rt16_policy<cfg_24_bits>);
static_assert(!lob::rt16_policy<cfg_16_big_pool>);
static_assert(lob::rt16_policy<cfg_32_big_pool>);
static_assert(!lob::rt16_policy<cfg_32_too_big_pool>);
template <class Policy>
concept rt32_engine_accepts = requires { typename lob::rt32_engine<Policy>; };
static_assert(rt32_engine_accepts<lob::rt32_default_policy>);
static_assert(!rt32_engine_accepts<lob::rt16_default_policy>);
static_assert(engine32_t::slots_per_node == 8);
static_assert(lob::rt16_engine<cfg_stats>::slots_per_node == 16);
static_assert(std::is_same_v<lob::rt32_engine<>, lob::rt16_engine<lob::rt32_default_policy>>);

// The 32-bit engine, instantiated in full for the coverage gate (see
// rt16_fuzz_instantiate.cpp for the 16-bit one).
TEST(RT16EngineRt32, PolicyLimitsFollowTheWidth) {
  EXPECT_EQ(lob::detail::rt_max_nodes<std::uint16_t>, std::size_t{1} << 27);
  EXPECT_EQ(lob::detail::rt_max_nodes<std::uint32_t>, std::size_t{1} << 28);
  EXPECT_EQ(lob::detail::rt_slots_per_node<std::uint16_t>, 16U);
  EXPECT_EQ(lob::detail::rt_slots_per_node<std::uint32_t>, 8U);
}

}  // namespace
