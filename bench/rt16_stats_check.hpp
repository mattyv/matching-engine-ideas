// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// rt16_stats_check.hpp -- the consistency checks on rt16_engine's counters,
// shared by bench/rt16_engine_check.cpp and tests/rt16_engine_fuzz.cpp.
//
// The caller tallies what it saw the engine do (`Observed`: calls made, stale
// results, rejects, trades, blocks by size) and then asks counters_consistent()
// whether the engine's own counters agree with that tally and with each other.
// Every relation is an exact equality except where said: requests counted
// equal calls made, amend outcomes add up to the live amends, placements add
// up to the orders that rested, tidy-ups due equal folded plus skipped plus
// failed, the per-position and histogram counters add up to their totals,
// nodes handed out equal nodes live plus freed, and levels created equal
// levels live plus emptied. Any caller may use it, whatever stream it ran,
// as long as it tallies every call it made to the engine.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "lob/rt16/engine.hpp"

namespace rt16_check {

// What this program saw the engine return, to hold the counters against.
struct Observed {
  std::uint64_t add_calls = 0;      // add() that may rest
  std::uint64_t ioc_calls = 0;      // add() immediate-or-cancel
  std::uint64_t cancel_calls = 0;
  std::uint64_t amend_calls = 0;
  std::uint64_t cancel_stale = 0;
  std::uint64_t amend_stale = 0;
  std::uint64_t amend_bad_price = 0;  // amends refused for a price outside the book
  std::uint64_t amend_rejected = 0;  // amends whose re-add found no node
  std::uint64_t amend_traded = 0;    // amends whose re-add traded
  std::uint64_t rejected = 0;       // results with rejected set
  std::uint64_t traded = 0;         // add or amend results with filled > 0
  std::uint64_t add_resting = 0;    // adds that returned a resting handle
  std::uint64_t amend_resting = 0;  // amends that returned a resting handle
  std::array<std::uint64_t, 5> blocks_by_size{};  // process() calls
  // Fill callbacks called, over every call. The engine counts one order traded
  // per fill callback, exactly, so a caller that counts its callbacks sets
  // `counts_fills` and has `orders_traded` held to this number.
  bool counts_fills = false;
  std::uint64_t fill_calls = 0;
};

// The size classes of process() blocks, written out again here rather than
// shared with the engine.
inline std::size_t block_class(std::size_t block_size) {
  if (block_size == 1) return 0;
  if (block_size <= 4) return 1;
  if (block_size <= 8) return 2;
  if (block_size <= 32) return 3;
  return 4;
}

template <class Result, class Handle>
void observe_add(Observed& seen, const Result& result, bool immediate) {
  ++(immediate ? seen.ioc_calls : seen.add_calls);
  seen.rejected += static_cast<std::uint64_t>(result.rejected);
  seen.traded += static_cast<std::uint64_t>(result.filled != 0);
  if (!immediate) {
    seen.add_resting += static_cast<std::uint64_t>(result.resting != Handle{});
  }
}
// `bad_price`: the caller asked for a price outside the book. Such an amend is
// refused before it looks at the order, so it is neither a stale amend nor one
// of the live amends' outcomes (and the order still rests under its own handle,
// which is not a new placement). The handle is looked at first, though: a stale
// amend is stale whatever its price, so `stale` is tested before `bad_price`.
template <class Result, class Handle>
void observe_amend(Observed& seen, const Result& result, bool bad_price = false) {
  ++seen.amend_calls;
  if (result.stale) {
    ++seen.amend_stale;
    return;
  }
  if (bad_price) {
    ++seen.amend_bad_price;
    seen.rejected += static_cast<std::uint64_t>(result.rejected);
    return;
  }
  seen.rejected += static_cast<std::uint64_t>(result.rejected);
  seen.traded += static_cast<std::uint64_t>(result.filled != 0);
  seen.amend_rejected += static_cast<std::uint64_t>(result.rejected);
  seen.amend_traded += static_cast<std::uint64_t>(result.filled != 0);
  seen.amend_resting += static_cast<std::uint64_t>(result.resting != Handle{});
}

// Adds up every counter whose name starts with `prefix`, using the engine's
// own list of counters. A prefix that matches nothing is a typo in this
// program, so it stops the run instead of quietly summing to zero.
template <class Counters>
std::uint64_t sum_with_prefix(const Counters& counters,
                              const std::string& prefix) {
  std::uint64_t total = 0;
  std::size_t matched = 0;
  counters.for_each_counter([&](const std::string& name, std::uint64_t value) {
    if (name.rfind(prefix, 0) == 0) {
      total += value;
      ++matched;
    }
  });
  if (matched == 0) {
    std::fprintf(stderr, "check bug: no counter starts with \"%s\"\n",
                 prefix.c_str());
    std::exit(2);
  }
  return total;
}

// Walks the books through the public level_total() only, a second way of
// finding what the census reports about levels: how many books hold orders,
// the most levels in one book, and the span from best to worst price (largest
// and summed).
struct BookWalk {
  std::uint64_t books_with_orders = 0;
  std::uint64_t max_levels = 0;
  std::uint64_t max_span = 0;
  std::uint64_t sum_span = 0;
};
template <class Book>
BookWalk walk_books(const Book& book, std::uint32_t instrument_count) {
  BookWalk walk;
  for (std::uint32_t instrument = 0; instrument < instrument_count; ++instrument) {
    for (const auto side : {Book::side::buy, Book::side::sell}) {
      std::uint64_t levels = 0;
      std::uint32_t lowest = Book::levels_per_book;
      std::uint32_t highest = 0;
      for (std::uint32_t price = 0; price < Book::levels_per_book; ++price) {
        if (book.level_total(instrument, side, price) != 0) {
          ++levels;
          lowest = std::min(lowest, price);
          highest = std::max(highest, price);
        }
      }
      if (levels == 0) continue;
      ++walk.books_with_orders;
      walk.max_levels = std::max(walk.max_levels, levels);
      walk.max_span = std::max<std::uint64_t>(walk.max_span, highest - lowest);
      walk.sum_span += highest - lowest;
    }
  }
  return walk;
}

// Checks the relations that must hold whatever the numbers are, every one an
// exact equality except where said. Returns false and says which one failed.
// (Plain checks, not assert: this program is built with NDEBUG.)
template <class Book>
bool counters_consistent(const Book& book, const Observed& seen,
                         bool counted_process_blocks,
                         std::uint32_t instrument_count, const char* label) {
  const lob::rt16_stats& stats = book.stats();
  const lob::rt16_census census = book.census();
  bool ok = true;
  const auto expect = [&](bool condition, const char* what) {
    if (!condition) {
      std::fprintf(stderr, "  %-28s stats check failed: %s\n", label, what);
      ok = false;
    }
  };
  // What the caller saw against what the engine counted.
  expect(stats.requests_add == seen.add_calls, "add requests != calls made");
  expect(stats.requests_ioc == seen.ioc_calls, "ioc requests != calls made");
  expect(stats.requests_cancel == seen.cancel_calls,
         "cancel requests != calls made");
  expect(stats.requests_amend == seen.amend_calls,
         "amend requests != calls made");
  expect(stats.requests_stale == seen.cancel_stale + seen.amend_stale,
         "stale != stale results seen");
  expect(stats.requests_rejected_no_ticket + stats.requests_rejected_no_node +
                 stats.requests_rejected_bad_price ==
             seen.rejected,
         "rejected != rejected results seen");
  expect(stats.matches == seen.traded, "matches != adds and amends that traded");
  if (seen.counts_fills) {
    expect(stats.orders_traded == seen.fill_calls,
           "orders traded != fill callbacks seen");
  }
  if (counted_process_blocks) {
    expect(stats.blocks_by_size == seen.blocks_by_size,
           "block sizes != blocks seen");
  }
  // Amends: those that found a live order each did exactly one thing, and the
  // orders that rested split into exactly the placements.
  expect(stats.amend_unchanged + stats.amend_shrunk_in_place +
                 stats.amend_requeued + stats.amend_crossed +
                 stats.amend_rejected ==
             seen.amend_calls - seen.amend_stale - seen.amend_bad_price,
         "amend outcomes != live amends");
  expect(stats.amend_crossed == seen.amend_traded,
         "amend crossed != amends that traded");
  expect(stats.amend_rejected == seen.amend_rejected,
         "amend rejected != amends rejected");
  const std::uint64_t placements =
      stats.add_joined_tail + stats.add_new_node_tail_full +
      stats.add_new_node_totals_overflow + stats.add_new_node_tail_wide +
      stats.add_new_level + stats.add_wide_order;
  expect(placements == seen.add_resting + seen.amend_resting -
                           stats.amend_unchanged - stats.amend_shrunk_in_place,
         "placements != orders that rested");
  // Tidy-ups.
  const std::uint64_t triggers = sum_with_prefix(stats, "merge_triggers_");
  expect(stats.merges_due == stats.folded_before + stats.folded_after +
                                 stats.skipped_refilled + stats.skipped_other +
                                 stats.failed,
         "queued nodes due != folded + skipped + failed");
  expect(stats.merges_due <= triggers &&
             triggers - stats.merges_due <= Book::merge_delay,
         "queued vs due out of step");
  expect(sum_with_prefix(stats, "due_folded_at_") ==
             stats.folded_before + stats.folded_after,
         "folds by position != folds");
  expect(sum_with_prefix(stats, "due_failed_at_") == stats.failed,
         "failures by position != failures");
  expect(sum_with_prefix(stats, "failed_before_") == stats.failed,
         "failed != reasons on the before side");
  expect(sum_with_prefix(stats, "failed_after_") == stats.failed,
         "failed != reasons on the after side");
  expect(stats.orders_moved_in_folds >= stats.folded_before + stats.folded_after,
         "fewer orders moved than folds");
  // Matches.
  expect(sum_with_prefix(stats, "match_nodes_read_") == stats.matches,
         "match node histogram != matches");
  expect(sum_with_prefix(stats, "match_levels_swept_") == stats.matches,
         "match level histogram != matches");
  expect(stats.orders_traded >= stats.matches, "fewer orders traded than matches");
  // Nodes and levels: what was handed out is what is live plus what was freed.
  expect(census.live_nodes == Book::node_capacity - book.free_nodes(),
         "census nodes != nodes in use");
  expect(stats.node_from_free_list + stats.node_from_fresh ==
             census.live_nodes + sum_with_prefix(stats, "nodes_freed_at_"),
         "nodes handed out != live + freed");
  expect(stats.node_from_fresh == book.node_high_water(),
         "fresh nodes != node high water");
  expect(stats.levels_created ==
             census.levels_with_orders + stats.levels_emptied_by_match +
                 stats.levels_emptied_by_cancel,
         "levels created != live + emptied");
  // The census against itself.
  std::uint64_t fill_nodes = 0;
  std::uint64_t fill_orders = 0;
  for (const auto& by_position : census.node_fill) {
    for (std::size_t held = 0; held < by_position.size(); ++held) {
      fill_nodes += by_position[held];
      fill_orders += by_position[held] * (held + 1);
    }
  }
  expect(fill_nodes + census.wide_nodes == census.live_nodes,
         "node fill histogram + wide != live nodes");
  expect(fill_orders + census.wide_nodes == census.live_orders,
         "node fill orders + wide != live orders");
  expect(sum_with_prefix(census, "nodes_per_level_") ==
             census.levels_with_orders,
         "nodes per level != levels with orders");
  expect(census.tickets_retired <= census.tickets_issued &&
             census.tickets_issued <= Book::max_live_orders,
         "ticket counts out of range");
  expect(census.max_orders_per_book * census.books_with_orders >=
             census.live_orders,
         "per-book maximum too small for the total");
  // The per-book levels and spans, against a second walk of the books.
  const BookWalk walk = walk_books(book, instrument_count);
  expect(census.books_with_orders == walk.books_with_orders,
         "census books != walk books");
  expect(census.max_levels_per_book == walk.max_levels,
         "census max levels per book != walk");
  expect(census.max_span_ticks == walk.max_span, "census max span != walk");
  expect(census.sum_span_ticks == walk.sum_span, "census summed span != walk");
  // A retired ticket is free again and on its last generation. Each ticket
  // handed out has used between 1 and 2^generation_bits - 1 generations, and
  // every order that rested used one, so the retired ones bound the total.
  const std::uint64_t generations_per_ticket =
      Book::generation_bits >= 32
          ? 0xFFFFFFFFULL
          : (std::uint64_t{1} << Book::generation_bits) - 1;
  expect(census.tickets_retired * generations_per_ticket <= seen.add_resting &&
             seen.add_resting <= census.tickets_issued * generations_per_ticket,
         "tickets used out of range for the tickets retired and issued");
  return ok;
}

}  // namespace rt16_check
