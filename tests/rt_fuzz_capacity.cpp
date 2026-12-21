// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_capacity.cpp - directed capacity, tail-cache and merge tests, hand-driven on tiny pools.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

namespace {

// Tiny pools, hand-driven rather than fuzzed, so a pool-exhaustion rejection
// (and recovery once something frees up) is exact and repeatable rather than
// left to chance. (The configs are in rt_fuzz_common.hpp.)

TEST(RTEngineFuzz, RejectsWhenNodePoolIsFull) {
  using engine_t = lob::rt_engine<cfg_one_node>;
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

TEST(RTEngineFuzz, RejectsWhenTicketPoolIsFull) {
  using engine_t = lob::rt_engine<cfg_one_ticket>;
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
TEST(RTEngineFuzz, MarketableRestingOrderWithNoTicketRejectedBeforeMatching) {
  using engine_t = lob::rt_engine<cfg_one_bit_gen>;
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
TEST(RTEngineFuzz, MarketableAddAgainstWideHeadWithNoTicket) {
  using engine_t = lob::rt_engine<cfg_one_bit_gen>;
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

TEST(RTEngineFuzz, MarketableAddWithReusableTicketOnFreeListAccepted) {
  using engine_t = lob::rt_engine<cfg_reusable_ticket>;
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
TEST(RTEngineFuzz, Gen2SmallMarketableAddWithReusableTickets) {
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
    run_gen2_small(0, reverse_drain, false, ops);
    run_gen2_small(0, reverse_drain, true, ops);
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
TEST(RTEngineFuzz, AddAfterPartialFillOfTailNodeRestsBehindWhatIsLeft) {
  using engine_t = lob::rt_engine<cfg_default>;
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
TEST(RTEngineFuzz, FreeNodesTracksPoolAndFreeList) {
  using engine_t = lob::rt_engine<cfg_two_nodes>;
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
TEST(RTEngineFuzz, AmendRejectsAndReleasesTicketWhenPoolIsFull) {
  using engine_t = lob::rt_engine<cfg_two_nodes>;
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
TEST(RTEngineFuzz, ProcessBlockSizes) {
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
                                                     .kind_sel = static_cast<std::uint8_t>(amend_kind::change_price),
                                                     .qty_sel = 4,
                                                     .price_sel = 9}}));
    }
    ops.emplace_back(adds);
    ops.emplace_back(cancels);
    ops.emplace_back(mixed);
    ops.emplace_back(cancels);
    run_default(0, false, false, ops);
    run_default(0, false, true, ops);
    run_default(1, true, false, ops);
    run_default(1, true, true, ops);
    run_merge_delay1(0, false, false, ops);
    run_merge_delay1(0, false, true, ops);
    run_merge_delay64(0, true, false, ops);
    run_merge_delay64(0, true, true, ops);
    run_gen3(0, false, false, ops);
    run_gen3(0, false, true, ops);
    run_gen1(0, true, false, ops);
    run_gen1(0, true, true, ops);
    run_tiny_lookahead(0, true, false, ops);
    run_tiny_lookahead(0, true, true, ops);
    run_small_levels(0, false, false, ops);
    run_small_levels(0, false, true, ops);
    run_big_levels(0, true, false, ops);
    run_big_levels(0, true, true, ops);
  }
}

// The two block views agree with the layout the matcher relies on.
static_assert(std::ranges::random_access_range<lob::strided_requests>);
static_assert(std::ranges::sized_range<lob::strided_requests>);
static_assert(std::same_as<std::ranges::range_reference_t<lob::strided_requests>,
                           const lob::request&>);
static_assert(std::ranges::random_access_range<std::span<const lob::request>>);

TEST(RTEngineFuzz, StridedRequestsWalksFrames) {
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
// select (rt/engine.hpp:299); both operators there only matter when the
// amended node is the level's tail. Phase 1: the node is the level's only
// node, so it is the tail. Phase 2: two nodes; the amended order is in the
// non-tail one, so the cache must be left alone.
TEST(RTEngineFuzz, AmendDownAtTailRefreshesTailCache) {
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
      amend_op{.ref_sel = 1, .kind_sel = static_cast<std::uint8_t>(amend_kind::reduce_qty), .qty_sel = 0, .price_sel = 0},
      add_op{.instrument_sel = 0,
             .side_sel = 1,
             .price_sel = k_price,
             .qty = 10,
             .ioc = false},
  };
  run_default(0, false, false, ops1);
  run_default(0, false, true, ops1);
  run_default(0, true, false, ops1);
  run_default(0, true, true, ops1);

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
      amend_op{.ref_sel = 65537, .kind_sel = static_cast<std::uint8_t>(amend_kind::reduce_qty), .qty_sel = 0, .price_sel = 0});
  ops2.push_back(add_op{.instrument_sel = 0,
                        .side_sel = 1,
                        .price_sel = k_price,
                        .qty = 3,
                        .ioc = false});
  run_default(0, false, false, ops2);
  run_default(0, false, true, ops2);
  run_default(0, true, false, ops2);
  run_default(0, true, true, ops2);
}

// T2: dropping a level's tail node must refresh the cache from the new
// tail's own last slot, not an off-by-one neighbour (rt/engine.hpp:649).
// 17 orders fill node A (16) and start node B (1, the tail). Cancelling an
// early order in A leaves it short of full; cancelling B's lone order drops
// B and must re-derive the cache from A's current last slot.
TEST(RTEngineFuzz, DropOfTailNodeRefreshesCache) {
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
  run_default(0, false, false, ops);
  run_default(0, false, true, ops);
  run_default(0, true, false, ops);
  run_default(0, true, true, ops);
}

// T3: cancel_located()'s branch-free tail-cache update after a node survives
// a cancel (rt/engine.hpp:788). Two orders, one node (the level's tail);
// cancelling the first leaves the node alive with one order, so the cache
// must be refreshed from it, not left stale.
TEST(RTEngineFuzz, CancelAtTailRefreshesCache) {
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
  run_default(0, false, false, ops);
  run_default(0, false, true, ops);
  run_default(0, true, false, ops);
  run_default(0, true, true, ops);
}

// T4: match()'s multi-order sweep loop and its per-slot fill quantity
// (rt/engine.hpp:978, 980). Three resting sells (5, 3, 10) at one price,
// then a crossing IOC buy for 9: must fill 5, then 3, then 1 of the 10,
// leaving 9 resting. run_ops()'s reference model checks the exact fill
// sequence.
TEST(RTEngineFuzz, PartialSweepFillsInOrder) {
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
  run_default(0, false, false, ops);
  run_default(0, false, true, ops);
  run_default(0, true, false, ops);
  run_default(0, true, true, ops);
}

// T5: the u16 running-total boundary in rest_order() (max_node_total ==
// 65535) -- whether a second add joins the tail node or needs a fresh one
// (rt/engine.hpp:677, 691), and whether a lone order right at the limit is
// wrongly classified wide (726).
TEST(RTEngineFuzz, QuantityBoundaryAtTailLimit) {
  using engine_t = lob::rt_engine<cfg_default>;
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


// T6: the deferred-merge ring's due check (rt/engine.hpp:591, both
// operators), its scheduling trigger (800, 801, 802), and that every
// cancel_located() exit path advances the ring exactly once (766, 794, 822).
TEST(RTEngineFuzz, MergeFiresExactlyAtDelay) {
  using engine_t = lob::rt_engine<cfg_merge_delay4>;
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

// T7: merge_node()'s count and total boundaries, into prev (838, 839 x3)
// and into next (861, 862, 863 x3), including a refusal when the sums
// exceed either cap and a prev that is full so the merge goes to next.
TEST(RTEngineFuzz, MergeBoundaries) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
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

// A node that has dropped to half full asks to be tidied into a neighbour. A
// wide node (one order above 65,535 lots, alone in its node) takes no other
// order, so when the only neighbour is wide the tidy-up is refused and the
// counters say why. Example: node A of 16 orders then a wide node W at one
// price. Cancel 8 of A. A has no node before it and W after it is wide, so
// the refusal is counted as "no neighbour" before and "wide" after, and
// nothing moves.
TEST(RTEngineFuzz, MergeRefusedWhenOnlyNeighbourIsWide) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
  constexpr std::uint32_t k_price = 10;
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  engine_t book(1);
  auto a = fill_node(book, k_price, 16, 1, 0);
  const auto wide =
      book.add(0, engine_t::side::sell, k_price, 70000, 500, noop_fill);
  ASSERT_FALSE(wide.rejected);
  for (std::uint32_t i = 0; i < 8; ++i) {
    book.cancel(a[i]);
  }
  const std::size_t free_before = book.free_nodes();
  run_due_merge(book, a[8], k_price, 1);
  EXPECT_EQ(book.free_nodes(), free_before) << "nothing may move";
  EXPECT_EQ(book.stats().failed, 1U);
  EXPECT_EQ(book.stats().failed_before.no_neighbour, 1U);
  EXPECT_EQ(book.stats().failed_after.wide, 1U);
  for (std::uint32_t i = 8; i < 16; ++i) {
    book.cancel(a[i]);
  }
  book.cancel(wide.resting);
  ASSERT_EQ(book.resting_lots(), std::uint64_t{0});
}

// T8: merging a node into next refreshes the level's tail cache when next
// is itself the tail (rt/engine.hpp:884, 885); otherwise a later add uses
// a stale cache and corrupts the merged node's tags.
TEST(RTEngineFuzz, MergeIntoTailNextRefreshesCache) {
  using engine_t = lob::rt_engine<cfg_merge_delay1>;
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

// T9: own_level_index()'s instrument-to-book multiply (rt/engine.hpp:425).
// An order on instrument 1 must not show up on instrument 0's book.
TEST(RTEngineFuzz, LevelTotalIsolatesInstrument) {
  using engine_t = lob::rt_engine<cfg_default>;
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
TEST(RTEngineFuzz, TailCacheAndMergeKeepNodeCounts) {
  const auto noop_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t) {};
  constexpr std::uint32_t k_price = 10;

  // Reducing or cancelling an order in a non-tail node must leave the tail's
  // cache alone, so the next add still fits the tail.
  {
    using engine_t = lob::rt_engine<cfg_default>;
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
    using engine_t = lob::rt_engine<cfg_default>;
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
    using engine_t = lob::rt_engine<cfg_merge_delay1>;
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

// An amend that puts an order back behind another one in the same node needs
// no free node, even when the pool has none. (16 bits; rt32 has the same test.)
TEST(RTEngineFuzz, AmendIntoTheTailNodeNeedsNoFreeNode) {
  expect_amend_into_tail_needs_no_free_node<cfg_one_node>();
}

// A sparse node folds into the node before it when both neighbours have room.
TEST(RTEngineFuzz, FoldGoesIntoTheNodeBeforeWhenBothHaveRoom) {
  expect_fold_goes_into_the_node_before<cfg_three_nodes_delay1>();
}

// A wide order (above 65,535 lots) that a trade leaves with few lots stays
// wide, in its own node, and no other order joins it. Here 70,000 lots lose
// 69,990 and keep 10, which would fit a normal node's 16-bit total. A sell of 5
// at the same price then needs the second node. A buy of 12 trades the 10
// first and 2 of the 5. The mistake: turning the node into an ordinary one
// when what is left fits 16 bits, so the 5 would join it and a node would
// stay free.
TEST(RTEngineFuzz, PartFilledWideOrderStaysAloneInItsNode) {
  using engine_t = lob::rt_engine<cfg_two_nodes>;
  engine_t book(1);
  const auto ignore = [](std::uint32_t, std::uint32_t, std::uint32_t,
                         std::uint32_t, std::uint32_t) {};
  const auto order_a = book.add(0, engine_t::side::sell, 100, 70000, 1, ignore).resting;
  ASSERT_NE(order_a, engine_t::handle{});
  EXPECT_EQ(book.census().wide_nodes, 1U);
  const auto trade = book.add(0, engine_t::side::buy, 100, 69990, 3, ignore);
  EXPECT_EQ(trade.filled, 69990U);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 100), 10U);
  EXPECT_EQ(book.census().live_nodes, 1U);
  EXPECT_EQ(book.census().wide_nodes, 1U) << "10 lots left, still a wide node";
  const auto order_b = book.add(0, engine_t::side::sell, 100, 5, 2, ignore).resting;
  ASSERT_NE(order_b, engine_t::handle{});
  EXPECT_EQ(book.census().live_nodes, 2U) << "B has a node of its own";
  EXPECT_EQ(book.census().wide_nodes, 1U);
  EXPECT_EQ(book.free_nodes(), 0U);
  std::vector<std::array<std::uint32_t, 5>> fills;
  const auto buy = book.add(
      0, engine_t::side::buy, 100, 12, 4,
      [&](std::uint32_t ticket, std::uint32_t owner, std::uint32_t qty,
          std::uint32_t price, std::uint32_t leaves) {
        fills.push_back({ticket, owner, qty, price, leaves});
      });
  EXPECT_EQ(buy.filled, 12U);
  const std::vector<std::array<std::uint32_t, 5>> wanted{
      {ticket_of(order_a), 1, 10, 100, 0}, {ticket_of(order_b), 2, 2, 100, 3}};
  EXPECT_EQ(fills, wanted);
  EXPECT_EQ(book.level_total(0, engine_t::side::sell, 100), 3U);
  EXPECT_EQ(book.census().wide_nodes, 0U);
  EXPECT_TRUE(book.cancel(order_b));
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

// The fuzz test's own model must know that too. A sell of 70,000 at 60 is cut
// to 10 lots where it stands, and two 1-lot sells at 61 take the second and
// last node. Moving one of them to 60 is rightly refused: 11 lots would fit a
// 16-bit total, but the node at 60 is wide. A model that only added up lots
// would call that refusal a mistake.
TEST(RTEngineFuzz, ModelAcceptsARefusalBehindAShrunkWideOrder) {
  std::vector<op> ops;
  ops.push_back(add_op{0, 1, 0, 70000, false});  // sell 70,000 at 60
  ops.push_back(amend_op{0, static_cast<std::uint8_t>(amend_kind::reduce_qty), 9, 0});           // cut to 10 lots in place
  ops.push_back(add_op{0, 1, 1, 1, false});      // sell 1 at 61
  ops.push_back(add_op{0, 1, 1, 1, false});      // sell 1 at 61
  ops.push_back(amend_op{1, static_cast<std::uint8_t>(amend_kind::change_price), 1, 0});           // move the first of them to 60
  run_ops<cfg_two_nodes>(0, false, false, ops);
}
