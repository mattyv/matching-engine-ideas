// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_generations.cpp - directed tests of handles and generations (stale handles), and the
// contract death tests for the level-total limit.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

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

}  // namespace

namespace {

// amend() requires that the level total stays within 32 bits (the caller's
// duty, see amend() "Requires"), and with contracts on the engine checks it.
// The random tests never break it, so these tests do: one amend that would
// overflow the level it moves into, one that would overflow its own level, and
// the two amends that fit exactly up to the last lot, which must not be refused.
// Each pair of quantities below adds up to just over, or exactly, 0xFFFFFFFF.
TEST(RT16EngineContractDeathTest, AmendMoveIntoFullLevelIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto overflow_by_moving = [] {
    Engine book(1);
    book.add(0, Engine::side::sell, 10, 0xFFFFFFF0U, 1, k_no_fills);
    const auto mover =
        book.add(0, Engine::side::sell, 11, 0xFFFFFFF0U, 2, k_no_fills).resting;
    // Smaller than before (so the "reduced in place" shortcut must not apply to a
    // move), but 0xFFFFFFF0 + 0x10 is one more than a level can hold.
    book.amend(mover, 10, 0x10U, k_no_fills);
  };
  EXPECT_DEATH(overflow_by_moving(), "precondition: contract_amend_fits");
}

TEST(RT16EngineContractDeathTest, AmendGrowInPlaceOverflowIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto overflow_by_growing = [] {
    Engine book(1);
    book.add(0, Engine::side::sell, 10, 0x7FFFFFF0U, 1, k_no_fills);
    const auto grower =
        book.add(0, Engine::side::sell, 10, 0x80000000U, 2, k_no_fills).resting;
    // The level holds 0xFFFFFFF0; growing the second order by 0x20 passes 32 bits.
    book.amend(grower, 10, 0x80000020U, k_no_fills);
  };
  EXPECT_DEATH(overflow_by_growing(), "precondition: contract_amend_fits");
}

TEST(RT16EngineContractDeathTest, AmendThatFillsLevelToTheLastLotIsAccepted) {
  using Engine = lob::rt16_engine<cfg_default>;
  Engine book(1);
  book.add(0, Engine::side::sell, 10, 0x7FFFFFF0U, 1, k_no_fills);
  const auto grower =
      book.add(0, Engine::side::sell, 10, 0x80000000U, 2, k_no_fills).resting;
  // Own quantity counts once, not twice: 0x7FFFFFF0 + 0x8000000F = 0xFFFFFFFF.
  EXPECT_FALSE(book.amend(grower, 10, 0x8000000FU, k_no_fills).stale);
  EXPECT_EQ(book.level_total(0, Engine::side::sell, 10), 0xFFFFFFFFU);
  // And a move into an empty level of an order as large as the level can hold.
  const auto mover =
      book.add(0, Engine::side::sell, 11, 5, 3, k_no_fills).resting;
  EXPECT_FALSE(book.amend(mover, 12, 0xFFFFFFFFU, k_no_fills).stale);
  EXPECT_EQ(book.level_total(0, Engine::side::sell, 12), 0xFFFFFFFFU);
}

// The preconditions on add() and on the level total, at the edge: the first
// value past the limit is caught, and the last value the limit allows is not.
// (Mull showed that a precondition weakened by one, such as `<` to `<=`, went
// unnoticed, because nothing passed a value exactly at the limit.)
TEST(RT16EngineContractDeathTest, AddToAnInstrumentPastTheLastIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto add_past_the_end = [] {
    Engine book(2);
    book.add(2, Engine::side::sell, 10, 1, 1, k_no_fills);  // instruments are 0 and 1
  };
  EXPECT_DEATH(add_past_the_end(), "precondition: instrument < instrument_count_");
}
TEST(RT16EngineContractDeathTest, LevelTotalOfAnInstrumentPastTheLastIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto ask_past_the_end = [] {
    Engine book(2);
    return book.level_total(2, Engine::side::sell, 10);
  };
  EXPECT_DEATH(ask_past_the_end(), "precondition: instrument < instrument_count_");
}
TEST(RT16EngineContractDeathTest, LevelTotalOfAPriceAtTheLevelCountIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto ask_past_the_top = [] {
    Engine book(1);
    return book.level_total(0, Engine::side::sell, cfg_default::levels_per_book);
  };
  EXPECT_DEATH(ask_past_the_top(), "precondition: price < levels_per_book");
  Engine book(1);  // and the last level is fine
  EXPECT_EQ(book.level_total(0, Engine::side::sell, cfg_default::levels_per_book - 1),
            0U);
}
TEST(RT16EngineContractDeathTest, NoInstrumentsIsCaught) {
  using Engine = lob::rt16_engine<cfg_default>;
  const auto build_empty = [] { Engine book(0); };
  EXPECT_DEATH(build_empty(), "precondition: instrument_count > 0");
}
TEST(RT16EngineContractDeathTest, AddThatFillsLevelToTheLastLotIsAccepted) {
  using Engine = lob::rt16_engine<cfg_default>;
  Engine book(1);
  book.add(0, Engine::side::sell, 10, 0xFFFFFFF0U, 1, k_no_fills);
  // 0xFFFFFFF0 + 0xF = 0xFFFFFFFF: the last lot the level can hold.
  const auto filler = book.add(0, Engine::side::sell, 10, 0xFU, 2, k_no_fills);
  EXPECT_FALSE(filler.rejected);
  EXPECT_EQ(book.level_total(0, Engine::side::sell, 10), 0xFFFFFFFFU);
}

}  // namespace
