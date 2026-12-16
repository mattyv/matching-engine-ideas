// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/rt16/stats.hpp -- the counters and the census of rt16_engine.
//
// rt16_stats holds the running counts an engine keeps while its policy sets
// collect_stats (all zero otherwise). rt16_census is a walk of every book on
// demand, which does not depend on that setting. Both list their numbers by
// name through for_each_counter(), so a harness can print them without knowing
// the fields. They are plain data: the engine fills them in
// (lob/rt16/engine.hpp), nothing here reads an engine.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace lob {

// Where a node sits in its price level's list of nodes. A node that is the
// only one in its level is `only`, not head or tail.
// Example: a level with nodes A, B, C has A head, B middle, C tail.
enum class rt16_node_position : std::uint8_t { head, middle, tail, only };
inline constexpr std::size_t rt16_node_position_count =
    static_cast<std::size_t>(rt16_node_position::only) + 1;
inline constexpr std::array<const char*, rt16_node_position_count>
    rt16_node_position_names{"head", "middle", "tail", "only"};

// The histograms' bucket counts, named once. A bucket is a range of values and
// the last one takes everything above.
//  - process() blocks by size: 1, 2-4, 5-8, 9-32, then 33 or more. The
//    bounds are the largest block size of each bucket but the last.
//  - nodes one match reads: 1 to 8, then 9 or more.
//  - price levels one match sweeps: 1, 2, 3, then 4 or more.
//  - nodes per price level (census): 1 to 8, then 9 or more.
inline constexpr std::array<std::size_t, 4> rt16_block_size_bounds{1, 4, 8, 32};
inline constexpr std::size_t rt16_block_size_buckets =
    rt16_block_size_bounds.size() + 1;
inline constexpr std::size_t rt16_nodes_read_buckets = 9;
inline constexpr std::size_t rt16_levels_swept_buckets = 4;
inline constexpr std::size_t rt16_nodes_per_level_buckets = 9;
// Orders in a node: 1 to 16 at 16 bits, 1 to 8 at 32 (rt_slots_per_node in
// lob/rt16/node.hpp, which this header does not include; the engine checks the
// node's slots fit). A 32-bit engine uses the first 8 entries.
inline constexpr std::size_t rt16_census_node_sizes = 16;

namespace detail {

// Calls callback(name, value) for each entry of a counter array, naming entry
// i "<name>_<labels[i]>". Used by the for_each_counter functions below.
template <class Callback, class Counts, std::size_t Size>
void visit_counter_array(Callback& callback, const std::string& name,
                         const Counts& counts,
                         const std::array<const char*, Size>& labels) {
  for (std::size_t index = 0; index < Size; ++index) {
    callback(name + "_" + labels[index], counts[index]);
  }
}

}  // namespace detail

// Running counts kept while Policy::collect_stats is true; all zero otherwise.
// Read them with engine.stats(), clear them with engine.reset_stats(), and
// list them with for_each_counter().
struct rt16_stats {
  using count = std::uint64_t;
  using by_position = std::array<count, rt16_node_position_count>;

  // Why one neighbour could not take a node's orders.
  struct refusals {
    count no_neighbour = 0;  // there is no node on that side
    count wide = 0;          // that node holds one big order and takes no more
    count too_full = 0;      // the orders would not fit in its slots (16, or 8 at 32 bits)
    count overflow = 0;      // slots fit, but the totals would pass the node's largest (65,535, or 2^32-1)
  };

  // Requests, counted when they arrive (a stale cancel is still a cancel).
  count requests_add = 0;      // add() that may rest
  count requests_ioc = 0;      // add() that is immediate-or-cancel
  count requests_cancel = 0;
  count requests_amend = 0;
  count requests_stale = 0;    // cancel or amend whose handle names no live order
  // An add found no ticket. (An amend's re-add keeps the order's own ticket,
  // so it never needs one.)
  count requests_rejected_no_ticket = 0;
  count requests_rejected_no_node = 0;    // it needed a node and the pool was empty
  // An add or amend named a price outside the book (price >= levels_per_book).
  count requests_rejected_bad_price = 0;

  // process() calls, by how many requests the block held: 1, 2-4, 5-8, 9-32,
  // 33 or more. Example: one block of 40 adds 1 to the last entry.
  std::array<count, rt16_block_size_buckets> blocks_by_size{};

  // Amends that found a live order, by what they did. Exclusive.
  count amend_unchanged = 0;        // same price and size: nothing happened
  count amend_shrunk_in_place = 0;  // same price, smaller: keeps its place
  count amend_requeued = 0;         // lost its place: cancelled and added again
  count amend_crossed = 0;          // as requeued, and the re-add traded
  count amend_rejected = 0;         // re-add found no node: the order is gone
  // Note for the level, node and tidy-up counters below: an amend that loses
  // its place is, inside the engine, a cancel followed by an add. So
  // levels_created, levels_emptied_by_cancel, nodes_freed_at, merge_triggers
  // and the placement counts include what amends do, not only cancels and adds.

  // How each order that rested was placed. Exclusive; the six add up to the
  // orders resting after an add or an amend's re-add.
  count add_joined_tail = 0;             // fitted in the level's last node
  count add_new_node_tail_full = 0;      // last node had all its slots in use (16, or 8 at 32 bits)
  count add_new_node_totals_overflow = 0;  // slots free, but totals would pass the node's largest (65,535, or 2^32-1)
  count add_new_node_tail_wide = 0;      // last node holds one wide order
  count add_new_level = 0;               // the level had no orders at all
  count add_wide_order = 0;              // above 65,535 lots: a node of its own (16 bits only; always 0 at 32)
  // Where each new node came from.
  count node_from_free_list = 0;
  count node_from_fresh = 0;
  // Nodes freed, by where each sat in its level when it went (a trade that
  // emptied it, a cancel of its last order, or a fold). A tail node with a
  // node before it makes the engine refill the level's tail cache.
  by_position nodes_freed_at{};

  // A cancel left a node half full, so it was queued for a tidy-up, split by
  // where the node sat then.
  by_position merge_triggers{};

  // Queued nodes that came due, and how each ended. The outcomes add up to
  // merges_due, because every node that comes due ends in exactly one.
  // Example: 1000 due = 180 folded_before + 90 folded_after + 600 skipped
  // + 130 failed.
  count merges_due = 0;
  count folded_before = 0;  // its orders moved into the node before it
  count folded_after = 0;   // its orders moved into the node after it
  count skipped_refilled = 0;  // it has more than half its slots filled again
  // Skipped for any other reason: the node was freed, or freed and reused as a
  // wide node.
  count skipped_other = 0;
  count failed = 0;         // it qualified but neither neighbour had room
  // Folds and failures by where the node sits when it comes due (not where it
  // sat when queued; cancels may have changed its neighbours).
  by_position due_folded_at{};
  by_position due_failed_at{};
  // Why each side refused, counted only for failures. A failure has one entry
  // in each of these two.
  refusals failed_before{};
  refusals failed_after{};
  count orders_moved_in_folds = 0;

  // Matches: calls that traded against the book, the nodes each read
  // (histogram: entry 0 is one node, ... entry 7 is eight, entry 8 is nine or
  // more), the price levels each swept (1, 2, 3, 4 or more) and the resting
  // orders traded in total (whole or in part).
  count matches = 0;
  std::array<count, rt16_nodes_read_buckets> match_nodes_read{};
  std::array<count, rt16_levels_swept_buckets> match_levels_swept{};
  count orders_traded = 0;
  // Price levels that gained their first order, and that lost their last,
  // split by what emptied them.
  count levels_created = 0;
  count levels_emptied_by_match = 0;
  count levels_emptied_by_cancel = 0;

  // Calls callback(name, value) for every counter, in a fixed order. Anything
  // that lists or sums the counters uses this, so a new field is added here
  // and nowhere else.
  template <class Callback>
  void for_each_counter(Callback&& callback) const {
    const auto each = [&](const char* name, count value) {
      callback(std::string(name), value);
    };
    const auto each_array = [&](const char* name, const auto& counts,
                                const auto& labels) {
      detail::visit_counter_array(callback, name, counts, labels);
    };
    const auto each_refusal = [&](const char* name, const refusals& counts) {
      const std::string prefix = name;
      callback(prefix + "_no_neighbour", counts.no_neighbour);
      callback(prefix + "_wide", counts.wide);
      callback(prefix + "_too_full", counts.too_full);
      callback(prefix + "_overflow", counts.overflow);
    };
    static constexpr std::array<const char*, rt16_nodes_read_buckets> nodes_labels{
        "1", "2", "3", "4", "5", "6", "7", "8", "9_plus"};
    static constexpr std::array<const char*, rt16_levels_swept_buckets>
        levels_labels{"1", "2", "3", "4_plus"};
    static constexpr std::array<const char*, rt16_block_size_buckets> block_labels{
        "1", "2_4", "5_8", "9_32", "33_plus"};
    each("requests_add", requests_add);
    each("requests_ioc", requests_ioc);
    each("requests_cancel", requests_cancel);
    each("requests_amend", requests_amend);
    each("requests_stale", requests_stale);
    each("requests_rejected_no_ticket", requests_rejected_no_ticket);
    each("requests_rejected_bad_price", requests_rejected_bad_price);
    each("requests_rejected_no_node", requests_rejected_no_node);
    each_array("blocks_by_size", blocks_by_size, block_labels);
    each("amend_unchanged", amend_unchanged);
    each("amend_shrunk_in_place", amend_shrunk_in_place);
    each("amend_requeued", amend_requeued);
    each("amend_crossed", amend_crossed);
    each("amend_rejected", amend_rejected);
    each("add_joined_tail", add_joined_tail);
    each("add_new_node_tail_full", add_new_node_tail_full);
    each("add_new_node_totals_overflow", add_new_node_totals_overflow);
    each("add_new_node_tail_wide", add_new_node_tail_wide);
    each("add_new_level", add_new_level);
    each("add_wide_order", add_wide_order);
    each("node_from_free_list", node_from_free_list);
    each("node_from_fresh", node_from_fresh);
    each_array("nodes_freed_at", nodes_freed_at, rt16_node_position_names);
    each_array("merge_triggers", merge_triggers, rt16_node_position_names);
    each("merges_due", merges_due);
    each("folded_before", folded_before);
    each("folded_after", folded_after);
    each("skipped_refilled", skipped_refilled);
    each("skipped_other", skipped_other);
    each("failed", failed);
    each_array("due_folded_at", due_folded_at, rt16_node_position_names);
    each_array("due_failed_at", due_failed_at, rt16_node_position_names);
    each_refusal("failed_before", failed_before);
    each_refusal("failed_after", failed_after);
    each("orders_moved_in_folds", orders_moved_in_folds);
    each("matches", matches);
    each_array("match_nodes_read", match_nodes_read, nodes_labels);
    each_array("match_levels_swept", match_levels_swept, levels_labels);
    each("orders_traded", orders_traded);
    each("levels_created", levels_created);
    each("levels_emptied_by_match", levels_emptied_by_match);
    each("levels_emptied_by_cancel", levels_emptied_by_cancel);
  }
};

// A snapshot of what the books hold now, made by engine.census(), which walks
// every level. It works whatever Policy::collect_stats says.
//
// A "book" is one side of one instrument. The per-book figures count only
// books that hold at least one order.
struct rt16_census {
  using count = std::uint64_t;
  count live_nodes = 0;
  count live_orders = 0;
  count wide_nodes = 0;         // nodes holding one order above 65,535 lots
  count levels_with_orders = 0;
  // Ordinary (not wide) nodes by how many orders they hold, split by the
  // node's place in its level. Index with [position][orders - 1].
  // Example: node_fill[head][15] is the head nodes holding 16 orders.
  std::array<std::array<count, rt16_census_node_sizes>, rt16_node_position_count>
      node_fill{};
  // Levels by how many nodes they have: entry 0 is one node, ... entry 7 is
  // eight, entry 8 is nine or more.
  std::array<count, rt16_nodes_per_level_buckets> nodes_per_level{};
  // Tickets ever handed out (the table's fresh high-water mark) and tickets
  // retired for good because they used every generation.
  count tickets_issued = 0;
  count tickets_retired = 0;
  // Per book. Means are the live totals above divided by books_with_orders.
  count books_with_orders = 0;
  count max_nodes_per_book = 0;
  count max_orders_per_book = 0;
  count max_levels_per_book = 0;
  // Span: ticks from a book's best occupied level to its worst. A book with
  // one occupied level has span 0.
  count max_span_ticks = 0;
  count sum_span_ticks = 0;
  // The book with the most orders, as instrument * 2 + side (buy 0, sell 1).
  count busiest_book = 0;

  template <class Callback>
  void for_each_counter(Callback&& callback) const {
    callback(std::string("live_nodes"), live_nodes);
    callback(std::string("live_orders"), live_orders);
    callback(std::string("wide_nodes"), wide_nodes);
    callback(std::string("levels_with_orders"), levels_with_orders);
    for (std::size_t position = 0; position < rt16_node_position_count;
         ++position) {
      for (std::size_t held = 0; held < node_fill[position].size(); ++held) {
        callback(std::string("node_fill_") +
                     rt16_node_position_names[position] + "_" +
                     std::to_string(held + 1),
                 node_fill[position][held]);
      }
    }
    for (std::size_t nodes = 0; nodes < nodes_per_level.size(); ++nodes) {
      callback(std::string("nodes_per_level_") +
                   std::to_string(nodes + 1) +
                   (nodes + 1 == nodes_per_level.size() ? "_plus" : ""),
               nodes_per_level[nodes]);
    }
    callback(std::string("tickets_issued"), tickets_issued);
    callback(std::string("tickets_retired"), tickets_retired);
    callback(std::string("books_with_orders"), books_with_orders);
    callback(std::string("max_nodes_per_book"), max_nodes_per_book);
    callback(std::string("max_orders_per_book"), max_orders_per_book);
    callback(std::string("max_levels_per_book"), max_levels_per_book);
    callback(std::string("max_span_ticks"), max_span_ticks);
    callback(std::string("sum_span_ticks"), sum_span_ticks);
    callback(std::string("busiest_book"), busiest_book);
  }
};

// What a policy with the counters off keeps in place of rt16_stats: nothing.
struct rt16_no_stats {};

}  // namespace lob
