// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_refusals.cpp - directed tests that run the generated sequences or the fuzzed configs
// directly: every refusal cause is generated, queues that merge, retired tickets.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

// Exercises huge_page_memory_resource::do_is_equal, which no book operation
// below reaches.
TEST(RTEngineFuzz, HugePageResourceIsSelfEqual) {
  EXPECT_TRUE(lob::huge_page_resource().is_equal(lob::huge_page_resource()));
}

// An engine sizes its table_block exactly, so no book operation makes it refuse
// a table, or compares it with another resource.
TEST(RTEngineFuzz, TableBlockRefusesWhatDoesNotFit) {
  lob::detail::table_block block(lob::detail::table_alignment,
                                 *std::pmr::new_delete_resource());
  EXPECT_TRUE(block.is_equal(block));
  EXPECT_THROW((void)block.allocate(lob::detail::table_alignment + 1, 1),
               std::bad_alloc);
  // Sizes that would wrap round to a small block. volatile: not constants.
  volatile std::size_t huge = std::numeric_limits<std::size_t>::max();
  EXPECT_THROW((void)lob::detail::table_span(huge), std::bad_alloc);
  EXPECT_THROW((void)lob::detail::table_bytes_for<std::uint64_t>(huge / 4),
               std::bad_alloc);
}

// The accessors only the engine checks call, and staggered_levels at run time:
// the policies call it at compile time.
TEST(RTEngineFuzz, TablesFillTheirBlockAndLevelsStagger) {
  const lob::rt16_engine<> engine(1);
  EXPECT_TRUE(engine.tables_fill_block());
  EXPECT_GT(engine.table_bytes(), 0U);
  volatile std::uint32_t ladder = 4096;
  EXPECT_EQ(lob::staggered_levels(ladder), 4100U);
  EXPECT_EQ(lob::staggered_levels(ladder, 32), 4098U);
}

namespace {

// A pool small enough that random sequences fill it.
struct cfg_tight_pool : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 6;
  static constexpr std::size_t max_live_orders = 40;
  static constexpr bool collect_stats = true;
};

// The other way round: nodes to spare, few tickets.
struct cfg_few_tickets : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 64;
  static constexpr std::size_t max_live_orders = 12;
  static constexpr bool collect_stats = true;
};

// The generated sequences must actually reach every way the engine can refuse
// a request: a price outside the book, no node, no ticket, a stale handle.
// Run random inputs from the same domain, as single calls and (some of them)
// as blocks, and require that the engine's own counters saw each cause, and
// that blocks saw the two pool refusals. (If a change to the
// domain or the configs stopped one from ever happening, the fuzz tests would
// go on passing while no longer testing it; this fails instead.)
TEST(RTEngineFuzz, EveryRefusalCauseIsGenerated) {
  g_refusals.bad_price = 0;
  g_refusals.no_node = 0;
  g_refusals.no_ticket = 0;
  g_refusals.stale = 0;
  g_block_refusals.no_node = 0;
  g_block_refusals.no_ticket = 0;
  std::mt19937_64 prng(20261215);  // fixed, so every run draws the same inputs
  auto domain = ops_domain();
  for (int input = 0; input < 60; ++input) {
    // One drawn vector is short; chain a few so the pools actually fill.
    std::vector<op> ops;
    for (int piece = 0; piece < 25; ++piece) {
      const std::vector<op> drawn = domain.GetRandomValue(prng);
      ops.insert(ops.end(), drawn.begin(), drawn.end());
    }
    run_ops<cfg_tight_pool>(static_cast<std::uint32_t>(input), (input & 1) != 0,
                            (input & 2) != 0, ops);
    run_ops<cfg_few_tickets>(static_cast<std::uint32_t>(input), false,
                             (input & 1) != 0, ops);
  }
  EXPECT_GT(g_refusals.bad_price.load(), 0U) << "no price outside the book";
  EXPECT_GT(g_refusals.no_node.load(), 0U) << "no request found the node pool full";
  EXPECT_GT(g_refusals.no_ticket.load(), 0U) << "no request found the tickets used up";
  EXPECT_GT(g_refusals.stale.load(), 0U) << "no stale handle";
  // And through process(): the blocks the model can foresee.
  EXPECT_GT(g_block_refusals.no_node.load(), 0U)
      << "no process() block found the node pool full";
  EXPECT_GT(g_block_refusals.no_ticket.load(), 0U)
      << "no process() block found the tickets used up";
}

// A queue of ordinary orders several nodes long at one price, then cancels:
// the shape that makes nodes merge. Coverage showed 20 seconds of fuzzing per
// config does not reliably reach a successful merge on its own. cfg_default's
// node_capacity (8) and max_live_orders (96) both comfortably cover this
// queue's peak of 64 live orders in 4 nodes.
TEST(RTEngineFuzz, QueueThenCancelsMergesNodes) {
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
    run_default(0, reverse_drain, false, ops);
    run_default(0, reverse_drain, true, ops);
    run_merge_delay1(0, reverse_drain, false, ops);
    run_merge_delay1(0, reverse_drain, true, ops);
    run_merge_delay64(0, reverse_drain, false, ops);
    run_merge_delay64(0, reverse_drain, true, ops);
    run_gen3(0, reverse_drain, false, ops);
    run_gen3(0, reverse_drain, true, ops);
    run_gen2_small(0, reverse_drain, false, ops);
    run_gen2_small(0, reverse_drain, true, ops);
    run_tiny_lookahead(0, reverse_drain, false, ops);
    run_tiny_lookahead(0, reverse_drain, true, ops);
    run_small_levels(0, reverse_drain, false, ops);
    run_small_levels(0, reverse_drain, true, ops);
    run_big_levels(0, reverse_drain, false, ops);
    run_big_levels(0, reverse_drain, true, ops);
  }
}

// Fills every ticket of cfg_gen1 (each at its last generation), then sweeps
// the queue with a marketable resting buy: the model's rule says refuse, and
// the same buy as a smaller order that fits inside the first order is not.
TEST(RTEngineFuzz, Gen1MarketableSweepWithRetiredTicketsRefused) {
  std::vector<op> ops(12, add_op{.instrument_sel = 0,
                                 .side_sel = 1,
                                 .price_sel = 0,
                                 .qty = 2,
                                 .ioc = false});
  ops.emplace_back(add_op{0, 0, 0, 100, false});  // refused: no ticket
  ops.emplace_back(add_op{0, 0, 0, 1, false});    // inside the first order
  ops.emplace_back(add_op{0, 0, 0, 100, true});   // IOC: fills
  for (const bool reverse_drain : {false, true}) {
    run_gen1(0, reverse_drain, false, ops);
    run_gen1(0, reverse_drain, true, ops);
  }
}

}  // namespace
