// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_stats.cpp - directed tests of the counters and of the census, with exact expected values, and of the
// two row checks the engine's debug build runs on a node (they need hand-built nodes, which no engine call makes).
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

// ---------------------------------------------------------------------------
// Directed tests of the counters, with exact expected values.
//
// Each test drives a small, fully worked sequence and then checks every
// counter: the ones named in `expected` must equal the value given, and every
// counter not named must be zero. So a counter that moves when it should not
// fails just as one that stays put does. The expected numbers are worked out
// by hand in the comment above each test, not copied from a run.
//
// The random tests above already check that the counters agree with each
// other and with a tally of what the caller did (rt_check::counters_consistent);
// these tests pin down the individual meanings, such as "joined the tail node"
// against "new node because the tail was full".
namespace {

using counter_map = std::map<std::string, std::uint64_t>;

template <class Book>
void expect_counters(const Book& book, const counter_map& expected,
                     const char* what) {
  SCOPED_TRACE(what);
  counter_map actual;
  book.stats().for_each_counter(
      [&](const std::string& name, std::uint64_t value) {
        actual[name] = value;
      });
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

const auto k_ignore_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                               std::uint32_t, std::uint32_t) {};

// Every way an order can be placed, one price per group.
// Price 10: 16 orders of 1 lot. The first makes the level (new level), the
//   next 15 join its tail node (now 16 of 16 slots used); a 17th finds the
//   tail full and starts a second node.
// Price 11: an order of 65,000 lots, then one of 1,000. Slots are free in the
//   node, but 66,000 would pass the 65,535 a node's totals can hold, so the
//   second starts a new node (totals overflow).
// Price 12: an order of 70,000 lots is too big for a shared node and takes a
//   node of its own (wide order, which also makes the level). A 5-lot order
//   then finds a wide tail and starts a node (tail wide). A second wide
//   order (80,000) is again a wide order.
// 22 adds in all; 7 nodes, all never used before; 3 levels made.
TEST(RTEngineFuzz, StatsPlacementKinds) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  for (std::uint32_t order = 0; order < 17; ++order) {
    ASSERT_FALSE(book.add(0, sell, 10, 1, order, k_ignore_fills).rejected);
  }
  ASSERT_FALSE(book.add(0, sell, 11, 65000, 100, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 11, 1000, 101, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 12, 70000, 200, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 12, 5, 201, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 12, 80000, 202, k_ignore_fills).rejected);
  expect_counters(book,
                  {{"requests_add", 22},
                   {"add_new_level", 2},
                   {"add_joined_tail", 15},
                   {"add_new_node_tail_full", 1},
                   {"add_new_node_totals_overflow", 1},
                   {"add_new_node_tail_wide", 1},
                   {"add_wide_order", 2},
                   {"levels_created", 3},
                   {"node_from_fresh", 7}},
                  "placement kinds");
}

// Each amend outcome once, on one book.
//   a = sell 5 @10, b = sell 5 @10 (b joins a's node), then:
//   amend a to 10 x 5: same price and size, nothing happens (unchanged).
//   amend a to 10 x 3: smaller at the same price, keeps its place (shrunk).
//   amend a to 11 x 3: a different price, so cancelled and added again
//     (requeued). a leaves b alone in the node at 10; at 11 it makes a level.
//   amend b to 10 x 7: bigger, so it loses its place (requeued). Cancelling
//     b empties the level at 10 and frees its node; the re-add makes the
//     level again and takes that node back from the free list.
//   c = buy 2 @5 rests; amend c to 11 x 2: cancelling c empties its level and
//     frees its node, then the re-add crosses b (sell 7 @10) and trades 2:
//     crossed. One node, one level and one order traded, nothing rests.
// Placements: a, b, a again, b again and c are the five that rest after an
// add or a re-add: new level, joined tail, new level, new level, new level.
TEST(RTEngineFuzz, StatsAmendOutcomes) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto buy = engine_t::side::buy;
  const auto a = book.add(0, sell, 10, 5, 1, k_ignore_fills).resting;
  const auto b = book.add(0, sell, 10, 5, 2, k_ignore_fills).resting;
  EXPECT_FALSE(book.amend(a, 10, 5, k_ignore_fills).rejected);
  EXPECT_FALSE(book.amend(a, 10, 3, k_ignore_fills).rejected);
  const auto a_moved = book.amend(a, 11, 3, k_ignore_fills);
  EXPECT_NE(a_moved.resting, engine_t::handle{});
  EXPECT_FALSE(book.amend(b, 10, 7, k_ignore_fills).rejected);
  const auto c = book.add(0, buy, 5, 2, 3, k_ignore_fills).resting;
  const auto crossed = book.amend(c, 11, 2, k_ignore_fills);
  EXPECT_EQ(crossed.filled, 2U);
  EXPECT_EQ(crossed.resting, engine_t::handle{});
  expect_counters(book,
                  {{"requests_add", 3},
                   {"requests_amend", 5},
                   {"amend_unchanged", 1},
                   {"amend_shrunk_in_place", 1},
                   {"amend_requeued", 2},
                   {"amend_crossed", 1},
                   {"add_new_level", 4},
                   {"add_joined_tail", 1},
                   {"levels_created", 4},
                   {"levels_emptied_by_cancel", 2},
                   {"node_from_fresh", 3},
                   {"node_from_free_list", 1},
                   {"nodes_freed_at_only", 2},
                   {"matches", 1},
                   {"match_nodes_read_1", 1},
                   {"match_levels_swept_1", 1},
                   {"orders_traded", 1}},
                  "amend outcomes");
}

// An amend whose re-add finds no node loses the order. The pool has one node;
// x and y share it at price 10. Amending y to price 11 cancels y (the node
// still holds x), and the re-add needs a second node, so it is refused: the
// order is gone (amend rejected), counted once as an amend and once as a
// request refused for lack of a node.
TEST(RTEngineFuzz, StatsAmendRejectedForNoNode) {
  using engine_t = lob::rt_engine<cfg_one_node>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  ASSERT_FALSE(book.add(0, sell, 10, 1, 1, k_ignore_fills).rejected);
  const auto y = book.add(0, sell, 10, 1, 2, k_ignore_fills).resting;
  const auto moved = book.amend(y, 11, 1, k_ignore_fills);
  ASSERT_TRUE(moved.rejected);
  expect_counters(book,
                  {{"requests_add", 2},
                   {"requests_amend", 1},
                   {"amend_rejected", 1},
                   {"requests_rejected_no_node", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 1}},
                  "amend rejected");
}

// Cancels, and stale handles. One order is added and cancelled (its level
// empties and its node, alone in its level, is freed). The same handle is
// cancelled again and amended: each is a request and each is stale.
TEST(RTEngineFuzz, StatsCancelAndStale) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto order =
      book.add(0, engine_t::side::sell, 10, 4, 1, k_ignore_fills).resting;
  EXPECT_TRUE(book.cancel(order));
  EXPECT_FALSE(book.cancel(order));
  EXPECT_TRUE(book.amend(order, 10, 4, k_ignore_fills).stale);
  expect_counters(book,
                  {{"requests_add", 1},
                   {"requests_cancel", 2},
                   {"requests_amend", 1},
                   {"requests_stale", 2},
                   {"add_new_level", 1},
                   {"levels_created", 1},
                   {"levels_emptied_by_cancel", 1},
                   {"node_from_fresh", 1},
                   {"nodes_freed_at_only", 1}},
                  "cancel and stale");
}

// Every reason an add is refused, one engine each.
// No ticket: one ticket in all; the first add takes it, the second finds none.
TEST(RTEngineFuzz, StatsRejectedForNoTicket) {
  using engine_t = lob::rt_engine<cfg_one_ticket>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  ASSERT_FALSE(book.add(0, sell, 10, 1, 1, k_ignore_fills).rejected);
  ASSERT_TRUE(book.add(0, sell, 10, 1, 2, k_ignore_fills).rejected);
  expect_counters(book,
                  {{"requests_add", 2},
                   {"requests_rejected_no_ticket", 1},
                   {"add_new_level", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 1}},
                  "no ticket");
}

// No node: one node in all; a second price needs a second node.
TEST(RTEngineFuzz, StatsRejectedForNoNode) {
  using engine_t = lob::rt_engine<cfg_one_node>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  ASSERT_FALSE(book.add(0, sell, 10, 1, 1, k_ignore_fills).rejected);
  ASSERT_TRUE(book.add(0, sell, 11, 1, 2, k_ignore_fills).rejected);
  expect_counters(book,
                  {{"requests_add", 2},
                   {"requests_rejected_no_node", 1},
                   {"add_new_level", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 1}},
                  "no node");
}

// Bad price: a book of 3 levels (prices 0 to 2). An add at 3 is refused. A
// live order amended to price 3 is refused too and stays where it was (its
// handle still cancels). A stale handle with a bad price is stale, not a bad
// price: the handle is checked first.
TEST(RTEngineFuzz, StatsRejectedForBadPrice) {
  using engine_t = lob::rt_engine<cfg_bad_price_small>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto live = book.add(0, sell, 1, 2, 1, k_ignore_fills).resting;
  ASSERT_NE(live, engine_t::handle{});
  EXPECT_TRUE(book.add(0, sell, 3, 1, 2, k_ignore_fills).rejected);
  EXPECT_TRUE(book.amend(live, 3, 2, k_ignore_fills).rejected);
  EXPECT_TRUE(book.amend(engine_t::handle{(7ULL << 32) | 5ULL}, 3, 2,
                         k_ignore_fills)
                  .stale);
  EXPECT_TRUE(book.cancel(live));
  expect_counters(book,
                  {{"requests_add", 2},
                   {"requests_amend", 2},
                   {"requests_cancel", 1},
                   {"requests_stale", 1},
                   {"requests_rejected_bad_price", 2},
                   {"add_new_level", 1},
                   {"levels_created", 1},
                   {"levels_emptied_by_cancel", 1},
                   {"node_from_fresh", 1},
                   {"nodes_freed_at_only", 1}},
                  "bad price");
}

// A sweep of three nodes over two levels. Price 10 holds 17 orders of 1 lot
// (a node of 16 and a node of 1), price 11 holds one order of 1 lot. A buy of
// 18 limited to 11 (immediate-or-cancel) takes all three nodes and both
// levels: one match, nodes read bucket "3", levels bucket "2", 18 orders
// traded. The first node of price 10 is the head of its level, the second
// becomes the only one when the head goes, and so does the node at 11: freed
// by position head 1, only 2. Both levels end empty by trade.
TEST(RTEngineFuzz, StatsSweepAcrossLevelsAndNodes) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  for (std::uint32_t order = 0; order < 17; ++order) {
    ASSERT_FALSE(book.add(0, sell, 10, 1, order, k_ignore_fills).rejected);
  }
  ASSERT_FALSE(book.add(0, sell, 11, 1, 99, k_ignore_fills).rejected);
  std::uint32_t traded = 0;
  const auto result = book.add(
      0, engine_t::side::buy, 11, 18, 500,
      [&](std::uint32_t, std::uint32_t, std::uint32_t qty, std::uint32_t,
          std::uint32_t) { traded += qty; },
      lob::time_in_force::immediate_or_cancel);
  EXPECT_EQ(result.filled, 18U);
  EXPECT_EQ(traded, 18U);
  expect_counters(book,
                  {{"requests_add", 18},
                   {"requests_ioc", 1},
                   {"add_new_level", 2},
                   {"add_joined_tail", 15},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 2},
                   {"node_from_fresh", 3},
                   {"matches", 1},
                   {"match_nodes_read_3", 1},
                   {"match_levels_swept_2", 1},
                   {"orders_traded", 18},
                   {"levels_emptied_by_match", 2},
                   {"nodes_freed_at_head", 1},
                   {"nodes_freed_at_only", 2}},
                  "sweep");
}

// A trade that stops inside a node. Three orders of 2 lots rest at 10; a buy
// of 3 takes the first whole and half of the second: one match, one node, one
// level, two orders traded (a whole and a part), no node freed.
TEST(RTEngineFuzz, StatsPartialMatchInsideNode) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  for (std::uint32_t order = 0; order < 3; ++order) {
    ASSERT_FALSE(book.add(0, sell, 10, 2, order, k_ignore_fills).rejected);
  }
  const auto result =
      book.add(0, engine_t::side::buy, 10, 3, 500, k_ignore_fills,
               lob::time_in_force::immediate_or_cancel);
  EXPECT_EQ(result.filled, 3U);
  expect_counters(book,
                  {{"requests_add", 3},
                   {"requests_ioc", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 2},
                   {"levels_created", 1},
                   {"node_from_fresh", 1},
                   {"matches", 1},
                   {"match_nodes_read_1", 1},
                   {"match_levels_swept_1", 1},
                   {"orders_traded", 2}},
                  "partial match");
}

// process() blocks, counted by size. The buckets are 1, 2-4, 5-8, 9-32 and 33
// or more, so the blocks below sit on each edge: 1; 4 (top of 2-4); 5 and 8
// (bottom and top of 5-8); 9 and 32 (bottom and top of 9-32); 33. Each request
// is an add of 1 lot at its own price (so none joins another and each makes
// its own node and level). 1+4+5+8+9+32+33 = 92 adds, 92 levels, 92 nodes. An
// empty block counts nothing.
struct cfg_blocks : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 128;
  static constexpr std::size_t node_capacity = 128;
  static constexpr std::size_t max_live_orders = 128;
  static constexpr bool collect_stats = true;
};

TEST(RTEngineFuzz, StatsBlocksBySize) {
  using engine_t = lob::rt_engine<cfg_blocks>;
  engine_t book(1);
  std::uint32_t next_price = 0;
  const auto run_block = [&](std::size_t size) {
    std::vector<lob::request> reqs(size);
    for (auto& req : reqs) {
      req.type = static_cast<std::uint8_t>(lob::request_type::add);
      req.side = static_cast<std::uint8_t>(lob::side::sell);
      req.price = next_price++;
      req.qty = 1;
    }
    std::size_t dones = 0;
    book.process(std::span<const lob::request>(reqs), k_ignore_fills,
                 [&](std::size_t, const engine_t::result& res) {
                   EXPECT_FALSE(res.rejected);
                   ++dones;
                 });
    EXPECT_EQ(dones, size);
  };
  run_block(0);
  for (const std::size_t size : {1U, 4U, 5U, 8U, 9U, 32U, 33U}) {
    run_block(size);
  }
  expect_counters(book,
                  {{"requests_add", 92},
                   {"blocks_by_size_1", 1},
                   {"blocks_by_size_2_4", 1},
                   {"blocks_by_size_5_8", 2},
                   {"blocks_by_size_9_32", 2},
                   {"blocks_by_size_33_plus", 1},
                   {"add_new_level", 92},
                   {"levels_created", 92},
                   {"node_from_fresh", 92}},
                  "blocks by size");
}

}  // namespace

// Tidy-ups of half-empty nodes, each ending worked out by hand. With
// merge_delay 1 a node queued by one cancel is looked at on the very next
// cancel or amend. A node is queued when a cancel leaves it with exactly 8 of
// its 16 slots used, and it is split by where it sits then (head, middle,
// tail, only).
namespace {

// Folded into the node before. Nodes A (head) and B (tail), 16 orders each.
// Cancel 8 of A: A is queued. The first cancel of B looks at A: it has no
// node before and B (16 slots used) cannot take 8 more, so it fails (no
// neighbour before, too full after). Cancel 7 more of B: the last leaves B
// with 8 and queues it. An unchanged amend looks at B: A has 8 slots used and
// totals 5,535, B has 8 and 60,000, and 16 slots and 65,535 lots both fit, so
// B folds into A (before) and its 8 orders move. B, the tail, is freed.
TEST(RTEngineFuzz, StatsMergeFoldedBefore) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  auto first = fill_node(book, 10, 16, 5528, 0);
  auto second = fill_node(book, 10, 16, 59993, 100);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(first[index]);
  }
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(second[index]);
  }
  run_due_merge(book, first[8], 10, 1);
  expect_counters(book,
                  {{"requests_add", 32},
                   {"requests_cancel", 16},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 30},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 2},
                   {"merge_triggers_head", 1},
                   {"merge_triggers_tail", 1},
                   {"merges_due", 2},
                   {"folded_before", 1},
                   {"due_folded_at_tail", 1},
                   {"orders_moved_in_folds", 8},
                   {"nodes_freed_at_tail", 1},
                   {"failed", 1},
                   {"due_failed_at_head", 1},
                   {"failed_before_no_neighbour", 1},
                   {"failed_after_too_full", 1}},
                  "folded before");
}

// Refused because the totals would pass 65,535. As above, but A holds 60,000
// lots and B 10,000 once each has 8 orders. A fails as before. B has A before
// it with room for 8 orders, but 70,000 lots would pass the cap (overflow),
// and no node after (no neighbour).
TEST(RTEngineFuzz, StatsMergeFailedTotalsOverflow) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  auto first = fill_node(book, 10, 16, 59993, 0);
  auto second = fill_node(book, 10, 16, 9993, 100);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(first[index]);
  }
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(second[index]);
  }
  run_due_merge(book, first[8], 10, 1);
  expect_counters(book,
                  {{"requests_add", 32},
                   {"requests_cancel", 16},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 30},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 1},
                   {"node_from_fresh", 2},
                   {"merge_triggers_head", 1},
                   {"merge_triggers_tail", 1},
                   {"merges_due", 2},
                   {"failed", 2},
                   {"due_failed_at_head", 1},
                   {"due_failed_at_tail", 1},
                   {"failed_before_no_neighbour", 1},
                   {"failed_before_overflow", 1},
                   {"failed_after_too_full", 1},
                   {"failed_after_no_neighbour", 1}},
                  "failed overflow");
}

// Folded into the node after. Nodes F (full, 16), T (16) and N (8 orders,
// 60,000 lots), in that order at one price. Cancel 8 of T: T, in the middle,
// is queued. At its turn F before it is too full, but N after it takes the 8
// (16 slots, 65,535 lots exactly): folded after, T freed from the middle.
TEST(RTEngineFuzz, StatsMergeFoldedAfter) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  auto full = fill_node(book, 10, 16, 1, 0);
  auto trig = fill_node(book, 10, 16, 5528, 100);
  auto next = fill_node(book, 10, 8, 59993, 200);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(trig[index]);
  }
  run_due_merge(book, full[0], 10, 1);
  expect_counters(book,
                  {{"requests_add", 40},
                   {"requests_cancel", 8},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 37},
                   {"add_new_node_tail_full", 2},
                   {"levels_created", 1},
                   {"node_from_fresh", 3},
                   {"merge_triggers_middle", 1},
                   {"merges_due", 1},
                   {"folded_after", 1},
                   {"due_folded_at_middle", 1},
                   {"orders_moved_in_folds", 8},
                   {"nodes_freed_at_middle", 1}},
                  "folded after");
  (void)next;
}

// Skipped because the node filled up again. One node of 16; cancel 8 (queued,
// the only node of its level), add 2 more (they join it: 10 slots used), then
// the due check finds it above half full and leaves it.
TEST(RTEngineFuzz, StatsMergeSkippedRefilled) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  auto orders = fill_node(book, 10, 16, 1, 0);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(orders[index]);
  }
  for (std::uint32_t extra = 0; extra < 2; ++extra) {
    ASSERT_FALSE(
        book.add(0, engine_t::side::sell, 10, 1, 50 + extra, k_ignore_fills)
            .rejected);
  }
  run_due_merge(book, orders[8], 10, 1);
  expect_counters(book,
                  {{"requests_add", 18},
                   {"requests_cancel", 8},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 17},
                   {"levels_created", 1},
                   {"node_from_fresh", 1},
                   {"merge_triggers_only", 1},
                   {"merges_due", 1},
                   {"skipped_refilled", 1}},
                  "skipped refilled");
}

// Skipped because the node is gone. merge_delay 4: the ring moves on one
// place at each cancel (an unchanged amend looks at the ring but does not move
// it), and a queued node is looked at when the ring comes round to its place,
// on the fourth call after the one that queued it. Three more orders P1-P3 rest
// beside one order O at price 20 for those calls to land on. A node of 16 at
// price 10: cancel 8 (queued), then a buy of 8 takes the other 8 and frees the
// node. Cancel P1, P2 and P3 (three calls that move the ring), then an
// unchanged amend of O: the fourth call finds the node freed.
TEST(RTEngineFuzz, StatsMergeSkippedNodeGone) {
  using engine_t = lob::rt_engine<cfg_merge_delay4>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto other = book.add(0, sell, 20, 1, 900, k_ignore_fills).resting;
  std::vector<engine_t::handle> fillers;
  for (std::uint32_t filler = 0; filler < 3; ++filler) {
    fillers.push_back(
        book.add(0, sell, 20, 1, 910 + filler, k_ignore_fills).resting);
  }
  auto orders = fill_node(book, 10, 16, 1, 0);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(orders[index]);
  }
  const auto bought =
      book.add(0, engine_t::side::buy, 10, 8, 901, k_ignore_fills,
               lob::time_in_force::immediate_or_cancel);
  ASSERT_EQ(bought.filled, 8U);
  for (const auto filler : fillers) {
    ASSERT_TRUE(book.cancel(filler));
  }
  run_due_merge(book, other, 20, 1);
  expect_counters(book,
                  {{"requests_add", 20},
                   {"requests_ioc", 1},
                   {"requests_cancel", 11},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 2},
                   {"add_joined_tail", 18},
                   {"levels_created", 2},
                   {"node_from_fresh", 2},
                   {"merge_triggers_only", 1},
                   {"merges_due", 1},
                   {"skipped_other", 1},
                   {"matches", 1},
                   {"match_nodes_read_1", 1},
                   {"match_levels_swept_1", 1},
                   {"orders_traded", 8},
                   {"levels_emptied_by_match", 1},
                   {"nodes_freed_at_only", 1}},
                  "skipped node gone");
}

}  // namespace

namespace {

// The census of a book that holds orders, worked out by hand (the random
// tests end with empty books, so they never get past an empty census).
// Sell side: price 10 has 17 orders of 1 lot (a head node of 16 and a tail
// node of 1), price 11 one wide order (70,000 lots), price 14 one order.
// Buy side: price 5 has 3 orders. So: 5 nodes (one wide), 22 orders, 4 levels;
// node fills: head 16 orders x1, tail 1 order x1, only 1 order x1 (price 14),
// only 3 orders x1 (the buy level); levels by node count: three with one node,
// one with two. 22 tickets issued, none retired. Two books hold orders; the
// sell book is the busiest (19 orders, 4 nodes, 3 levels, prices 10 to 14 so a
// span of 4); the buy book spans 0.
TEST(RTEngineFuzz, CensusOfPopulatedBooks) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  for (std::uint32_t order = 0; order < 17; ++order) {
    ASSERT_FALSE(book.add(0, sell, 10, 1, order, k_ignore_fills).rejected);
  }
  ASSERT_FALSE(book.add(0, sell, 11, 70000, 100, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 14, 1, 101, k_ignore_fills).rejected);
  for (std::uint32_t order = 0; order < 3; ++order) {
    ASSERT_FALSE(
        book.add(0, engine_t::side::buy, 5, 1, 200 + order, k_ignore_fills)
            .rejected);
  }
  const lob::rt_census census = book.census();
  EXPECT_EQ(census.live_nodes, 5U);
  EXPECT_EQ(census.live_orders, 22U);
  EXPECT_EQ(census.wide_nodes, 1U);
  EXPECT_EQ(census.levels_with_orders, 4U);
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(
                lob::rt_node_position::head)][15],
            1U);
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(
                lob::rt_node_position::tail)][0],
            1U);
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(
                lob::rt_node_position::only)][0],
            1U);
  EXPECT_EQ(census.node_fill[static_cast<std::size_t>(
                lob::rt_node_position::only)][2],
            1U);
  std::uint64_t fill_total = 0;
  for (const auto& by_position : census.node_fill) {
    for (const auto nodes : by_position) {
      fill_total += nodes;
    }
  }
  EXPECT_EQ(fill_total, 4U);  // the four ordinary nodes, none other
  EXPECT_EQ(census.nodes_per_level[0], 3U);
  EXPECT_EQ(census.nodes_per_level[1], 1U);
  EXPECT_EQ(census.tickets_issued, 22U);
  EXPECT_EQ(census.tickets_retired, 0U);
  EXPECT_EQ(census.books_with_orders, 2U);
  EXPECT_EQ(census.max_nodes_per_book, 4U);
  EXPECT_EQ(census.max_orders_per_book, 19U);
  EXPECT_EQ(census.max_levels_per_book, 3U);
  EXPECT_EQ(census.max_span_ticks, 4U);
  EXPECT_EQ(census.sum_span_ticks, 4U);
  EXPECT_EQ(census.busiest_book, 1U);
}

}  // namespace

namespace {

// An order of exactly 65,535 lots is the largest that shares a node (a wide
// order is anything above it). Price 12: an order of 65,535 makes the level
// (new level, not wide), then one more lot finds the node's totals full
// (totals overflow). Price 13: 16 orders of 1 lot fill a node; an order of
// 65,535 then finds the tail full (tail full: the slot count is checked, not
// hidden by the size). 19 adds, 4 nodes, 2 levels.
TEST(RTEngineFuzz, StatsPlacementAtLargestSharedOrder) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  ASSERT_FALSE(book.add(0, sell, 12, 65535, 1, k_ignore_fills).rejected);
  ASSERT_FALSE(book.add(0, sell, 12, 1, 2, k_ignore_fills).rejected);
  for (std::uint32_t order = 0; order < 16; ++order) {
    ASSERT_FALSE(book.add(0, sell, 13, 1, 10 + order, k_ignore_fills).rejected);
  }
  ASSERT_FALSE(book.add(0, sell, 13, 65535, 30, k_ignore_fills).rejected);
  expect_counters(book,
                  {{"requests_add", 19},
                   {"add_new_level", 2},
                   {"add_joined_tail", 15},
                   {"add_new_node_totals_overflow", 1},
                   {"add_new_node_tail_full", 1},
                   {"levels_created", 2},
                   {"node_from_fresh", 4}},
                  "largest shared order");
}

// A tidy-up refused on both sides, for the two different reasons. Nodes F
// (16 orders), T (16) and N (8 orders, 60,001 lots), in that order at one
// price. Cancel 8 of T: T, in the middle, has 8 orders and 5,535 lots. The node
// before it is full (24 orders would not fit: too full), and the node after it
// has room for the orders (8 + 8 = 16) but 5,535 + 60,001 = 65,536 passes
// 65,535 (overflow).
TEST(RTEngineFuzz, StatsMergeFailedBothSides) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  auto full = fill_node(book, 10, 16, 1, 0);
  auto trig = fill_node(book, 10, 16, 5528, 100);
  auto next = fill_node(book, 10, 8, 59994, 200);
  for (std::uint32_t index = 0; index < 8; ++index) {
    book.cancel(trig[index]);
  }
  run_due_merge(book, full[0], 10, 1);
  expect_counters(book,
                  {{"requests_add", 40},
                   {"requests_cancel", 8},
                   {"requests_amend", 1},
                   {"amend_unchanged", 1},
                   {"add_new_level", 1},
                   {"add_joined_tail", 37},
                   {"add_new_node_tail_full", 2},
                   {"levels_created", 1},
                   {"node_from_fresh", 3},
                   {"merge_triggers_middle", 1},
                   {"merges_due", 1},
                   {"failed", 1},
                   {"due_failed_at_middle", 1},
                   {"failed_before_too_full", 1},
                   {"failed_after_overflow", 1}},
                  "failed both sides");
  (void)next;
}

// The census when two books hold the same number of orders: the busiest book
// is the first one counted (the buy book, 0), not the last. 3 orders each.
TEST(RTEngineFuzz, CensusBusiestBookOnATie) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(2);
  for (std::uint32_t order = 0; order < 3; ++order) {
    ASSERT_FALSE(
        book.add(1, engine_t::side::buy, 5, 1, order, k_ignore_fills).rejected);
    ASSERT_FALSE(
        book.add(1, engine_t::side::sell, 9, 1, 10 + order, k_ignore_fills)
            .rejected);
  }
  const lob::rt_census census = book.census();
  EXPECT_EQ(census.books_with_orders, 2U);
  EXPECT_EQ(census.max_orders_per_book, 3U);
  EXPECT_EQ(census.busiest_book, 2U);  // instrument 1, buy: 1 * 2 + 0
}

// The census lists its numbers by name, 86 of them: the four totals, 16 fills
// for each of the four positions, 9 level sizes, two ticket counts and seven
// per-book figures. A few are checked by name and value (the same book as
// CensusOfPopulatedBooks, reduced: price 10 has 17 orders, price 14 one, buy
// price 5 has 3).
TEST(RTEngineFuzz, CensusCountersByName) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  for (std::uint32_t order = 0; order < 17; ++order) {
    ASSERT_FALSE(book.add(0, sell, 10, 1, order, k_ignore_fills).rejected);
  }
  ASSERT_FALSE(book.add(0, sell, 14, 1, 101, k_ignore_fills).rejected);
  for (std::uint32_t order = 0; order < 3; ++order) {
    ASSERT_FALSE(
        book.add(0, engine_t::side::buy, 5, 1, 200 + order, k_ignore_fills)
            .rejected);
  }
  counter_map named;
  std::size_t listed = 0;
  book.census().for_each_counter(
      [&](const std::string& name, std::uint64_t value) {
        named[name] = value;
        ++listed;
      });
  EXPECT_EQ(listed, 86U);
  EXPECT_EQ(named.size(), 86U) << "a name was listed twice";
  const counter_map expected{{"live_nodes", 4},
                             {"live_orders", 21},
                             {"levels_with_orders", 3},
                             {"node_fill_head_16", 1},
                             {"node_fill_tail_1", 1},
                             {"node_fill_only_1", 1},
                             {"node_fill_only_3", 1},
                             {"node_fill_head_1", 0},
                             {"node_fill_tail_16", 0},
                             {"nodes_per_level_1", 2},
                             {"nodes_per_level_2", 1},
                             {"nodes_per_level_9_plus", 0},
                             {"tickets_issued", 21},
                             {"books_with_orders", 2},
                             {"max_orders_per_book", 18},
                             {"max_span_ticks", 4},
                             {"busiest_book", 1}};
  for (const auto& [name, value] : expected) {
    ASSERT_TRUE(named.contains(name)) << name;
    EXPECT_EQ(named[name], value) << name;
  }
}

// Tickets retired for good. With one generation bit a ticket is used once; when
// its order is cancelled the ticket is free again but never handed out, so the
// census counts it. Two orders are added and both cancelled: issued 2, retired
// 2. (With none held, a count that mixed up free and in-use tickets would be
// off, and a scan that stopped after the first ticket would give 1.)
TEST(RTEngineFuzz, CensusCountsRetiredTickets) {
  using engine_t = lob::rt_engine<cfg_one_bit_gen>;
  engine_t book(1);
  const auto first =
      book.add(0, engine_t::side::sell, 10, 1, 1, k_ignore_fills).resting;
  const auto second =
      book.add(0, engine_t::side::sell, 10, 1, 2, k_ignore_fills).resting;
  ASSERT_TRUE(book.cancel(first));
  ASSERT_TRUE(book.cancel(second));
  EXPECT_EQ(book.census().tickets_issued, 2U);
  EXPECT_EQ(book.census().tickets_retired, 2U);
}

// A book deep enough for three layers of the occupancy bitmap (more than 64 x
// 64 = 4,096 levels). Sells at 100, 3000 and 4500: the best price is 100.
// Cancel it and a buy of 1 must trade at 3000, found by the search from the top
// layer down; then the 3000 order is gone and the next buy must trade at 4500.
struct cfg_deep_ladder : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 5000;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 16;
};

TEST(RTEngineFuzz, BestPriceSearchThroughThreeLayers) {
  using engine_t = lob::rt_engine<cfg_deep_ladder>;
  engine_t book(1);
  const auto sell = engine_t::side::sell;
  const auto top = book.add(0, sell, 4500, 1, 1, k_ignore_fills).resting;
  const auto middle = book.add(0, sell, 3000, 1, 2, k_ignore_fills).resting;
  const auto bottom = book.add(0, sell, 100, 1, 3, k_ignore_fills).resting;
  ASSERT_NE(top, engine_t::handle{});
  ASSERT_NE(middle, engine_t::handle{});
  ASSERT_TRUE(book.cancel(bottom));
  std::vector<std::uint32_t> prices;
  const auto record = [&](std::uint32_t, std::uint32_t, std::uint32_t,
                          std::uint32_t price, std::uint32_t) {
    prices.push_back(price);
  };
  for (std::uint32_t buy = 0; buy < 2; ++buy) {
    const auto result =
        book.add(0, engine_t::side::buy, 4999, 1, 50 + buy, record,
                 lob::time_in_force::immediate_or_cancel);
    EXPECT_EQ(result.filled, 1U);
  }
  EXPECT_EQ(prices, (std::vector<std::uint32_t>{3000, 4500}));
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

}  // namespace

// ---------------------------------------------------------------------------
// The node's two row checks, used only by the engine's debug-build invariants.
// A correct engine never builds a node that fails them, so no engine test can
// tell a weakened check from the real one; these tests hand them nodes built by
// hand, at both widths. Each bad row is wrong in exactly one way.

namespace {

// A node of `count` orders with the given running totals and tags, and the
// free tags a correct node would have.
template <class Total>
lob::detail::rt_node<Total> hand_built_node(
    std::initializer_list<std::uint32_t> totals,
    std::initializer_list<std::uint32_t> tags) {
  using node_type = lob::detail::rt_node<Total>;
  node_type node{};
  node.count = static_cast<std::uint8_t>(totals.size());
  std::uint32_t slot = 0;
  for (const std::uint32_t total : totals) {
    node.totals[slot++] = static_cast<Total>(total);
  }
  slot = 0;
  std::uint32_t in_use = 0;
  for (const std::uint32_t tag : tags) {
    node.tags[slot++] = static_cast<std::uint8_t>(tag);
    in_use |= std::uint32_t{1} << tag;
  }
  const std::uint32_t all_tags = (std::uint32_t{1} << node_type::slots) - 1U;
  node.free_tags = static_cast<typename node_type::free_tags_type>(all_tags & ~in_use);
  return node;
}

// Running totals must rise with every slot, starting above 0. Sizes 5, 3, 10
// give 5, 8, 18. Wrong rows: a first total of 0 (an order of 0 lots), a
// repeated total (5, 5, 18), a total that falls (5, 3, 18), and the same
// mistake in the last slot only, which a check of the first slot alone misses.
template <class Total>
void check_totals_must_strictly_increase() {
  EXPECT_TRUE(hand_built_node<Total>({5, 8, 18}, {2, 7, 5}).totals_strictly_increase());
  EXPECT_TRUE(hand_built_node<Total>({1}, {0}).totals_strictly_increase());
  EXPECT_FALSE(hand_built_node<Total>({0}, {0}).totals_strictly_increase())
      << "an order of 0 lots";
  EXPECT_FALSE(hand_built_node<Total>({0, 8, 18}, {2, 7, 5}).totals_strictly_increase())
      << "the first total must be above 0";
  EXPECT_FALSE(hand_built_node<Total>({5, 5, 18}, {2, 7, 5}).totals_strictly_increase())
      << "a repeated total";
  EXPECT_FALSE(hand_built_node<Total>({5, 3, 18}, {2, 7, 5}).totals_strictly_increase())
      << "a total that falls";
  EXPECT_FALSE(hand_built_node<Total>({5, 8, 18, 18}, {2, 7, 5, 1}).totals_strictly_increase())
      << "a repeat in the last slot only";
  EXPECT_FALSE(hand_built_node<Total>({5, 8, 18, 9}, {2, 7, 5, 1}).totals_strictly_increase())
      << "a fall in the last slot only";
  // Slots at and beyond count are not read, whatever they hold.
  auto node = hand_built_node<Total>({5, 8}, {2, 7});
  node.totals[2] = 1;
  EXPECT_TRUE(node.totals_strictly_increase());
}

// The tags of the first `count` slots must be distinct, below the slot count,
// and free_tags must be exactly the tags no slot holds. Tags 2, 7, 5 leave
// every other bit free.
template <class Total>
void check_tags_must_match_free_tags() {
  using node_type = lob::detail::rt_node<Total>;
  constexpr std::uint32_t slots = node_type::slots;
  EXPECT_TRUE(hand_built_node<Total>({5, 8, 18}, {2, 7, 5}).tags_match_free_tags());
  EXPECT_TRUE(hand_built_node<Total>({1}, {0}).tags_match_free_tags());
  {
    auto node = hand_built_node<Total>({5, 8, 18}, {2, 7, 2});
    EXPECT_FALSE(node.tags_match_free_tags()) << "one tag held twice";
  }
  {
    auto node = hand_built_node<Total>({5, 8, 18}, {2, 7, 5});
    node.free_tags = static_cast<typename node_type::free_tags_type>(
        node.free_tags | (1U << 7));
    EXPECT_FALSE(node.tags_match_free_tags()) << "a tag in use is also free";
  }
  {
    auto node = hand_built_node<Total>({5, 8, 18}, {2, 7, 5});
    node.free_tags = static_cast<typename node_type::free_tags_type>(
        node.free_tags & ~(1U << 0));
    EXPECT_FALSE(node.tags_match_free_tags()) << "an unused tag is not free";
  }
  {
    // A tag equal to the slot count is out of range, even though its bit
    // does not disturb the free tags of the others. In the last slot only.
    auto node = hand_built_node<Total>({5, 8, 18}, {2, 7, 5});
    node.tags[2] = static_cast<std::uint8_t>(slots);
    node.free_tags = static_cast<typename node_type::free_tags_type>(
        ((1U << slots) - 1U) & ~((1U << 2) | (1U << 7)));
    EXPECT_FALSE(node.tags_match_free_tags()) << "a tag past the last slot";
  }
  {
    // The same duplicate in the last slot only.
    auto node = hand_built_node<Total>({5, 8, 18}, {2, 7, 5});
    node.tags[2] = 7;
    node.free_tags = static_cast<typename node_type::free_tags_type>(
        ((1U << slots) - 1U) & ~((1U << 2) | (1U << 7)));
    EXPECT_FALSE(node.tags_match_free_tags()) << "a duplicate in the last slot";
  }
  // Slots at and beyond count are not read.
  auto node = hand_built_node<Total>({5, 8}, {2, 7});
  node.tags[2] = 2;
  EXPECT_TRUE(node.tags_match_free_tags());
}

TEST(RTNodeRowChecks, TotalsMustStrictlyIncrease) {
  check_totals_must_strictly_increase<std::uint16_t>();
  check_totals_must_strictly_increase<std::uint32_t>();
}

TEST(RTNodeRowChecks, TagsMustMatchFreeTags) {
  check_tags_must_match_free_tags<std::uint16_t>();
  check_tags_must_match_free_tags<std::uint32_t>();
}

}  // namespace
