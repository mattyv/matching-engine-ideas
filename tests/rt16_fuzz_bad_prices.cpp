// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_bad_prices.cpp - prices outside the book (fuzzed and directed), and the policy limits.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

namespace {

// --------------------------------------------- prices outside the book
// A price at or above levels_per_book is refused whole: result::rejected, no
// fills, nothing changed, and an amended order keeps its place and handle.
// The fuzzer picks the prices (just past the last level, around 2^31, up to
// 2^32 - 1) and the kind of request; the book holds one resting order on each
// side so a refusal that did change something would show.

auto bad_price_domain(std::uint32_t levels) {
  return fuzztest::OneOf(
      fuzztest::InRange<std::uint32_t>(levels, levels + 300U),
      fuzztest::InRange<std::uint32_t>(0x7FFFFF00U, 0x80000100U),
      fuzztest::InRange<std::uint32_t>(0xFFFFFF00U, 0xFFFFFFFFU));
}

template <class Policy>
void run_bad_prices(const std::vector<std::pair<std::uint32_t, std::uint8_t>>&
                        steps) {
  using book_t = lob::rt16_engine<Policy>;
  using side_t = typename book_t::side;
  constexpr std::uint32_t levels = Policy::levels_per_book;
  const auto no_fill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                          std::uint32_t, std::uint32_t) {};
  std::uint32_t fills = 0;
  const auto count_fill = [&](std::uint32_t, std::uint32_t, std::uint32_t,
                              std::uint32_t, std::uint32_t) { ++fills; };
  book_t book(1);
  const auto sell = book.add(0, side_t::sell, levels - 1, 3, 1, no_fill).resting;
  const auto buy = book.add(0, side_t::buy, 0, 2, 2, no_fill).resting;
  ASSERT_NE(sell.value(), 0U);
  ASSERT_NE(buy.value(), 0U);
  std::uint64_t refused = 0;
  // `still` is the order an amend left resting; none for an add.
  const auto expect_refused = [&](const lob::result& result, std::uint32_t qty,
                                  lob::handle still = lob::handle{}) {
    EXPECT_TRUE(result.rejected);
    EXPECT_FALSE(result.stale);
    EXPECT_EQ(result.filled, 0U);
    EXPECT_EQ(result.remaining, qty);
    EXPECT_EQ(result.resting.value(), still.value());
    ++refused;
  };
  for (const auto& [price, kind] : steps) {
    ASSERT_GE(price, levels);
    switch (kind % 5U) {
      case 0:
        expect_refused(book.add(0, side_t::buy, price, 7, 3, count_fill), 7);
        break;
      case 1:
        expect_refused(
            book.add(0, side_t::sell, price, 5, 3, count_fill,
                     book_t::time_in_force::immediate_or_cancel),
            5);
        break;
      case 2:
        expect_refused(book.amend(sell, price, 3, count_fill), 3, sell);
        break;
      case 3:
        expect_refused(book.amend(buy, price, 1, count_fill), 1, buy);  // smaller
        break;
      default: {
        std::array<lob::request, 2> block{};
        block[0].type = static_cast<std::uint8_t>(lob::request_type::add);
        block[0].side = static_cast<std::uint8_t>(side_t::sell);
        block[0].price = price;
        block[0].qty = 4;
        block[0].owner = 3;
        block[1].type = static_cast<std::uint8_t>(lob::request_type::amend);
        block[1].handle = sell.value();
        block[1].price = price;
        block[1].qty = 3;
        block[1].side = static_cast<std::uint8_t>(side_t::sell);
        std::size_t seen = 0;
        book.process(block, count_fill,
                     [&](std::size_t, const lob::result& result) {
                       expect_refused(result, seen == 0 ? 4U : 3U,
                                      seen == 0 ? lob::handle{} : sell);
                       ++seen;
                     });
        EXPECT_EQ(seen, 2U);
        break;
      }
    }
  }
  EXPECT_EQ(fills, 0U);
  EXPECT_EQ(book.resting_lots(), std::uint64_t{5});
  EXPECT_EQ(book.level_total(0, side_t::sell, levels - 1), std::uint64_t{3});
  EXPECT_EQ(book.level_total(0, side_t::buy, 0), std::uint64_t{2});
  if constexpr (Policy::collect_stats) {
    EXPECT_EQ(book.stats().requests_rejected_bad_price, refused);
    EXPECT_EQ(book.stats().requests_rejected_no_node, 0U);
    EXPECT_EQ(book.stats().requests_rejected_no_ticket, 0U);
  }
  // Both handles are still live: the refused amends did not touch them.
  EXPECT_TRUE(book.cancel(sell));
  EXPECT_TRUE(book.cancel(buy));
  EXPECT_EQ(book.resting_lots(), std::uint64_t{0});
}

void bad_prices_default_levels(
    const std::vector<std::pair<std::uint32_t, std::uint8_t>>& steps) {
  run_bad_prices<cfg_stats>(steps);
}
void bad_prices_three_levels(
    const std::vector<std::pair<std::uint32_t, std::uint8_t>>& steps) {
  run_bad_prices<cfg_bad_price_small>(steps);
}
FUZZ_TEST(RT16EngineFuzz, bad_prices_default_levels)
    .WithDomains(fuzztest::VectorOf(fuzztest::PairOf(
        bad_price_domain(lob::rt16_default_policy::levels_per_book),
        fuzztest::Arbitrary<std::uint8_t>())));
FUZZ_TEST(RT16EngineFuzz, bad_prices_three_levels)
    .WithDomains(fuzztest::VectorOf(fuzztest::PairOf(
        bad_price_domain(3), fuzztest::Arbitrary<std::uint8_t>())));

// Policy limits are compile-time: the concept refuses what the encodings
// cannot hold.
struct cfg_limit_ok : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = std::size_t{1} << 27;
  static constexpr std::size_t max_live_orders = (std::size_t{1} << 31) - 1;
  static constexpr std::uint32_t generation_bits = 32;
};
struct cfg_too_many_nodes : cfg_limit_ok {
  static constexpr std::size_t node_capacity = (std::size_t{1} << 27) + 1;
};
struct cfg_too_many_tickets : cfg_limit_ok {
  static constexpr std::size_t max_live_orders = std::size_t{1} << 31;
};
struct cfg_zero_generation_bits : cfg_limit_ok {
  static constexpr std::uint32_t generation_bits = 0;
};
struct cfg_wide_generation_bits : cfg_limit_ok {
  static constexpr std::uint32_t generation_bits = 33;
};
static_assert(lob::rt16_policy<cfg_limit_ok>);
static_assert(!lob::rt16_policy<cfg_too_many_nodes>);
static_assert(!lob::rt16_policy<cfg_too_many_tickets>);
static_assert(!lob::rt16_policy<cfg_zero_generation_bits>);
static_assert(!lob::rt16_policy<cfg_wide_generation_bits>);
static_assert(sizeof(lob::request) == 32);
static_assert(std::same_as<lob::owner_id, std::uint32_t>);

}  // namespace
