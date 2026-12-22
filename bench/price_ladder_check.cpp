// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Check of the occupancy structure in lob/common/price_ladder.hpp: after any
// run of set() and clear() calls, best_level() must name the lowest occupied
// level of the book, or `none` when the book is empty.
//
// It runs the real class against a plain std::set per book, for book widths
// chosen to hit every layer count: 1 and 63 and 64 levels (one word, one
// layer), 65 and 4,096 (two layers, the second one word), 4,097 and 20,000
// (three layers) and 300,000 (four layers: 4,688 words, 74, 2, 1; no engine
// policy uses that many levels today).
// Each width gets three books, so a level set in one book must not show up in
// another. The calls are random but weighted toward the case that matters:
// clearing the best level, so the search for the next one runs often.
// Prints ALL OK, or the first disagreement, and exits non-zero on one.
//
// Build and run: make check (GCC 16.2), make check-clang (Clang 22); see toolchain.mk.
// It builds and passes with -DLOB_LADDER_SEARCH_SCAN as well: both searches
// must give the same answers.
#include <cstdint>
#include <cstdio>
#include <random>
#include <set>
#include <vector>

#include "lob/common/price_ladder.hpp"

namespace {

template <std::uint32_t Levels>
bool check_width(std::uint64_t seed) {
  constexpr std::uint32_t book_count = 3;
  lob::detail::occupancy<Levels> occupancy(book_count,
                                           lob::huge_page_resource());
  std::vector<std::set<std::uint32_t>> expected(book_count);  // ladder positions
  std::mt19937_64 random(seed);
  const auto expected_best = [&](std::uint32_t book) {
    return expected[book].empty()
               ? lob::detail::occupancy<Levels>::none
               : (book * Levels) + *expected[book].begin();
  };
  for (int step = 0; step < 60000; ++step) {
    const std::uint32_t book = static_cast<std::uint32_t>(random() % book_count);
    std::uint32_t ladder = static_cast<std::uint32_t>(random() % Levels);
    const std::uint64_t action = random() % 8;
    if (action < 3 && !expected[book].empty()) {
      // Clear the best level, or the second best: the search runs.
      auto position = expected[book].begin();
      if (action == 1 && expected[book].size() > 1) ++position;
      ladder = *position;
    } else if (action < 5 && !expected[book].empty()) {
      // Clear or set next to something already there: same word, same bit.
      auto position = expected[book].begin();
      std::advance(position, static_cast<long>(random() % expected[book].size()));
      ladder = (*position + static_cast<std::uint32_t>(random() % 3)) % Levels;
    }
    const std::uint32_t level = (book * Levels) + ladder;
    if (expected[book].contains(ladder)) {
      // Only an occupied level is cleared (an engine never clears an empty one).
      if (random() % 3 != 0) {
        occupancy.clear(level);
        expected[book].erase(ladder);
      }
    } else if (random() % 2 == 0) {
      occupancy.set(level);
      expected[book].insert(ladder);
    }
    for (std::uint32_t check_book = 0; check_book < book_count; ++check_book) {
      if (occupancy.best_level(check_book) != expected_best(check_book)) {
        std::printf(
            "MISMATCH levels %u step %d book %u: best %u, wanted %u\n", Levels,
            step, check_book, occupancy.best_level(check_book),
            expected_best(check_book));
        return false;
      }
    }
  }
  // Empty every book completely, one best level at a time.
  for (std::uint32_t book = 0; book < book_count; ++book) {
    while (!expected[book].empty()) {
      const std::uint32_t ladder = *expected[book].begin();
      occupancy.clear((book * Levels) + ladder);
      expected[book].erase(ladder);
      if (occupancy.best_level(book) != expected_best(book)) {
        std::printf("MISMATCH levels %u draining book %u\n", Levels, book);
        return false;
      }
    }
  }
  return true;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= check_width<1>(1);
  ok &= check_width<63>(2);
  ok &= check_width<64>(3);
  ok &= check_width<65>(4);
  ok &= check_width<128>(5);
  ok &= check_width<4096>(6);
  ok &= check_width<4097>(7);
  // The staggered widths the engines' wide books use.
  ok &= check_width<lob::staggered_levels(128)>(10);
  ok &= check_width<lob::staggered_levels(4096)>(11);
  ok &= check_width<20000>(8);
  ok &= check_width<300000>(9);
  std::printf("price_ladder_check: %s\n", ok ? "ALL OK" : "MISMATCH");
  return ok ? 0 : 1;
}
