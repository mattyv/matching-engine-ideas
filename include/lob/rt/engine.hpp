// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/rt/engine.hpp -- rt_engine, the matching engine.
//
// A header-only limit order book for a set of instruments, each with a buy
// and a sell side. It adds, cancels and amends orders, and trades an incoming
// order against the book when it crosses, reporting every fill. Requests
// arrive in blocks of 32-byte records (lob/common/request.hpp) and are applied in
// order, with the next requests' memory fetched ahead while the current one
// runs. All instruments share one pool of nodes and one ticket table.
//
// The aim is predictable latency: a trade that sweeps many resting orders
// should cost little more than one that fills a single order. Orders at a
// price are packed 16 to a cache line with running totals (below), so a
// sweep reads a few lines instead of one per order. Every claim about this
// engine is measured against lob/classic/engine.hpp, which has the same
// contract.
//
// Two widths of running total, one engine. Policy::total_bits is 16 (rt16, the
// default and the primary configuration: 16 orders to a node) or 32 (rt32, an
// experiment for markets whose order sizes pass 65,535 lots: 8 orders to a
// node, no wide nodes). The matching, ticket and price-ladder code is shared;
// everything that depends on the width (slots, tag bits, the free-tags and
// tail-cache types, the id row, the merge trigger, the node-count limit) is
// derived from it. rt16_engine<> and rt32_engine<> name the two configurations. The text in
// this file describes the 16-bit engine and says where 32 bits differs.
//
// Needs AVX-512 (BW, VL and VBMI2) or AVX2, and C++26. Background:
// archive/docs/design.md section 3; archive/docs/findings.md runs 9, 10, 12, 14.
//
// How a price level is stored (nodes of 16 orders with running totals, tags
// and wide nodes) is explained at the top of lob/rt/node.hpp. In short: a
// price level is a list of 64-byte nodes, each holding up to 16 orders as
// running totals, so a trade or a cancel is a few instructions on one cache
// line.
//
// Tickets and handles. The handle is (generation << 32 | ticket). A ticket is
// a number given to each resting order, up to Policy::max_live_orders at
// once, and taken back when the order is cancelled or fully filled. Tickets
// are reused most-recent-first, because the entry just freed is the one most
// likely still in the CPU cache. Each reuse raises the ticket's generation,
// so a late cancel or amend carrying an old handle is refused (result::stale)
// instead of hitting whichever order holds the ticket now. Any 64-bit handle
// value is safe to pass. "Order id" in this engine always means the handle.
//
//   handle, 64 bits:   | generation 3 | ticket 41 |
//                                          |
//   ticket table                           v
//   entry 41:   generation 3, node 9, tag 7
//                    |           |       |
//                    |           v       v
//                    |        node 9:  tags 2 7 5  ->  tag 7 is in slot 1
//                    v
//               equal to the handle's generation, so the order is live;
//               a handle saying generation 2 would get result::stale
//
// Owners and fills. The owner is the client's own account or trader id. Next
// to each node sits an id row holding {ticket, owner} for each of its orders,
// so a fill reports who traded from one place: one cache miss per order
// filled, not two. Fills report the ticket, not the whole handle, for the
// same reason: the generation lives in the ticket table, and reading it would
// add a second cache miss per order swept.
//
//   node 9                         id row of node 9, one entry per tag
//   slot     0  1  2               tag      0   1   2      ...   7
//   tags     2  7  5               ticket   .   .   17     ...   41
//   totals   5  8  18              owner    .   .   600    ...   77
//
//   A trade filling slot 0 reads tag 2, then entry 2 of the id row:
//   ticket 17, owner 600.
//
// Running out of room. An order that finds no free node or ticket is not
// rested. It gets result::rejected, with no fills and nothing changed. A trade
// cannot be undone afterwards, so before a marketable order trades, the engine
// checks that its remainder will find a ticket (see add()). It needs no check
// for a node: a remainder exists only if the trade emptied one.
//
// process() applies a block of requests in order and loads data ahead of
// itself while it does. One thread only. Each public operation states what it
// requires and ensures as contracts (lob/common/contract.hpp), checked in
// builds without -DNDEBUG; the rest of the checks are LOB_INVARIANT.
//
#pragma once

#include <immintrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <new>
#include <ranges>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "lob/common/book_contracts.hpp"
#include "lob/common/contract.hpp"
#include "lob/common/price_ladder.hpp"
#include "lob/common/request.hpp"
#include "lob/rt/node.hpp"
#include "lob/rt/stats.hpp"
#include "lob/common/ticket_table.hpp"

namespace lob {

namespace detail {

// Tickets are 31 bits (see max_tickets in lob/common/ticket_table.hpp): the
// marker that ends the free list is 0x7FFFFFFF, so the most tickets is one
// fewer than 2^31.
inline constexpr std::size_t rt_max_tickets = max_tickets;

}  // namespace detail

// What a policy struct must provide, and the limits on its numbers. Each
// setting is explained on rt16_default_policy below. A policy that breaks a
// limit fails to compile, with the clause that failed in the message.
template <class Policy>
concept rt_policy =
    requires {
      { Policy::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { Policy::merge_delay } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { Policy::node_capacity } -> std::convertible_to<std::size_t>;
      { Policy::max_live_orders } -> std::convertible_to<std::size_t>;
      { Policy::generation_bits } -> std::convertible_to<std::uint32_t>;
      { Policy::total_bits } -> std::convertible_to<std::uint32_t>;
      { Policy::allow_wide_orders } -> std::convertible_to<bool>;
      // Required so that a policy that forgets it fails here, with this
      // name, rather than deep inside the engine at the first counter.
      { Policy::collect_stats } -> std::convertible_to<bool>;
    } &&
    // The engine stores these six as 32-bit numbers, so a larger value (a
    // 64-bit look-ahead of 2^32 + 4 would become 4) or a negative one is
    // refused here instead of being silently changed.
    detail::policy_value_fits<std::uint32_t>(Policy::levels_per_book) &&
    detail::policy_value_fits<std::uint32_t>(Policy::merge_delay) &&
    detail::policy_value_fits<std::uint32_t>(Policy::lookahead_table) &&
    detail::policy_value_fits<std::uint32_t>(Policy::lookahead_node) &&
    detail::policy_value_fits<std::uint32_t>(Policy::generation_bits) &&
    detail::policy_value_fits<std::uint32_t>(Policy::total_bits) &&
    Policy::levels_per_book > 0 &&
    // The waiting list for tidy-ups is indexed with a mask, not a modulo.
    Policy::merge_delay >= 1 &&
    std::has_single_bit(static_cast<std::uint32_t>(Policy::merge_delay)) &&
    // A ticket entry is read lookahead_node requests early, so it must have
    // been asked for earlier still.
    Policy::lookahead_node > 0 &&
    Policy::lookahead_table > Policy::lookahead_node &&
    // A running total is 16 or 32 bits wide.
    (Policy::total_bits == 16 || Policy::total_bits == 32) &&
    // A location packs (node << tag bits) | tag into 31 bits: 2^27 nodes of 16
    // slots, 2^28 of 8.
    Policy::node_capacity > 0 &&
    Policy::node_capacity <=
        detail::rt_max_nodes<detail::rt_total_type<static_cast<std::uint32_t>(
            Policy::total_bits)>> &&
    // Tickets are 31 bits, with one value kept to end the free list.
    Policy::max_live_orders > 0 &&
    Policy::max_live_orders <= detail::rt_max_tickets &&
    // The generation is the top half of a 64-bit handle.
    Policy::generation_bits >= 1 &&
    Policy::generation_bits <= max_generation_bits;

// The engine's settings. They are fixed at compile time, because nobody
// changes them at startup and constants let the compiler fold arithmetic.
// To change one, derive from this struct, override the setting, and pass
// the result as the engine's template argument:
//
//   struct my_policy : lob::rt16_default_policy {
//     static constexpr std::uint32_t levels_per_book = 1024;
//   };
//   lob::rt_engine<my_policy> engine(500);
struct rt16_default_policy {
  // Price levels in each book. A price is a whole number of ticks from 0 up
  // to levels_per_book - 1; mapping a real price to ticks is the caller's job.
  //
  // Raising it widens the range of prices a book can hold. Cost: 16 bytes
  // per level for each side of each instrument (500 instruments at 128
  // levels is 2 MB; 32 bytes at 32-bit totals, see level_entry) plus one bit
  // per level for the occupancy bitmap, a few
  // bits per 64 levels above that, and a remembered best level per book.
  // Finding the next best price when a level empties takes one step per
  // 64-fold of width (see occupancy in lob/common/price_ladder.hpp), so a wide
  // book costs almost nothing more.
  // A price at or above this is refused (result::rejected).
  //
  // For a wide book (thousands of levels) use lob::staggered_levels(n)
  // (lob/common/price_ladder.hpp), not a power of two: it keeps the same price
  // in different books out of the same cache set.
  //
  static constexpr std::uint32_t levels_per_book = 128;

  // How many orders are taken out (by a cancel, or by an amend that re-adds)
  // between a node asking to be tidied up and the tidy-up running (see
  // merge_waiting_node()).
  //
  // Why wait at all. The tidy-up reads the node beside the half-empty one,
  // which is probably not in cache. The cancel that found the gap asks the
  // CPU to start loading it and moves on; merge_delay requests later the
  // line has arrived and the tidy-up does not stall. Measured: deferring cut
  // the cancel mean from about 30 to 24 ns and its p99 from 381 to about
  // 220 (archive/docs/findings.md).
  //
  // Lower (1) tidies almost at once and stalls on the load. Higher keeps
  // half-empty nodes around longer, so matches read more lines, and the
  // waiting list is this many u32s. 8 is a sensible guess, not tuned.
  static constexpr std::uint32_t merge_delay = 8;

  // How far ahead of the request being applied process() starts loading
  // memory, counted in requests. There are two stages, because the second
  // load's address comes out of the first:
  //
  //   lookahead_table (8): load the request's ticket entry (cancel, amend)
  //                        and its price level (add).
  //   lookahead_node  (4): those have arrived; read them to find the order's
  //                        node, the level's last node and its id row, and
  //                        load those.
  //
  // Example: applying request 10 also starts stage 1 for request 18 and
  // stage 2 for request 14.
  //
  // Too small and a load has not arrived when its request is applied. Too
  // large and the line may be pushed out of cache again first, and more of
  // each block gets no look-ahead: its first lookahead_table requests miss
  // stage 1, and its first lookahead_node miss stage 2 as well. Only
  // process() uses these; add(), cancel() and amend() called one at a time get
  // none. 8 and 4 are not tuned.
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;

  // The number of 64-byte nodes in the shared pool. Each node also has an
  // id row of 8 bytes per slot (128 bytes at 16 slots, 64 at 8), so memory is
  // 192 bytes per node (2^20 nodes is 192 MB), or 128 at 32-bit totals. Nodes
  // hold 5 to 9 live orders on average, not 16, because cancels leave gaps;
  // size for that. When the pool is empty an add that
  // needs a new node gets result::rejected, with nothing changed.
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;

  // The most orders resting at once across all books: the number of
  // tickets. Memory is 8 bytes per ticket (2^22 is 32 MB). When every
  // ticket is in use an add that would rest gets result::rejected, with
  // nothing changed.
  static constexpr std::size_t max_live_orders = std::size_t{1} << 22;

  // How many bits of a ticket's generation count. Each time a ticket is
  // handed out again its generation goes up by one, so an old handle no
  // longer matches and a late cancel cannot hit someone else's order.
  //
  // When a ticket has used every generation it is retired for good rather
  // than wrapped round, because wrapping would let a very old handle match
  // again. At 32 bits a ticket retires after about 4 billion uses. Fewer
  // bits only make retirement come sooner; the tests use 1 and 3 to make it
  // happen.
  static constexpr std::uint32_t generation_bits = 32;

  // Whether the engine keeps running counts of what it does: how often a
  // half-empty node asks for a tidy-up and how that ends, how many nodes each
  // match reads, rejected and stale requests (see rt_stats). The most
  // nodes ever in use is always kept: see node_high_water(). The counts answer questions such
  // as "do tidy-ups usually succeed?" for tuning the other settings here.
  //
  // Off by default and free when off: every counter update sits inside an
  // `if constexpr` on this setting, so with it false the engine's code is
  // exactly what it would be without the feature. On, each update is a plain
  // add to a counter (one thread, so no atomics), which still costs a little
  // on the hot paths; measure before leaving it on in production.
  // engine.census() does not depend on this setting.
  static constexpr bool collect_stats = false;

  // The width of a node's running totals in bits: 16 (rt16) or 32 (rt32).
  //
  // 16 is the primary configuration. A node holds 16 orders, and an order
  // above 65,535 lots gets a node to itself (a wide node).
  //
  // 32 holds 8 orders per node, so a long sweep reads about twice the nodes,
  // but there are no wide nodes: an order is a u32 and every u32 fits in a
  // total. The caller keeps each price level's total within a u32, so a node's
  // total cannot overflow either; the engine checks the node all the same and
  // opens a new one for an order that does not fit. Costs: the level
  // array doubles (32-byte entries) and the tail cache is a u64. See
  // rt32_default_policy.
  static constexpr std::uint32_t total_bits = 16;

  // Whether an order above 65,535 lots may rest in a 16-bit book (as a wide
  // node of its own, see total_bits). True, the default, is the engine as it
  // has always been. False compiles every wide-node path out, which makes the
  // book smaller and a little faster, and in return makes this a rule for the
  // caller: with it off, an order that may rest (an add with time in force
  // rest, and an amend's new quantity) must be at most 65,535 lots. That is a
  // precondition, checked by LOB_PRE in debug builds only. It is NOT checked in
  // a release build, which given an oversized resting order stores a wrong
  // size (the low 16 bits of it) and will then report and trade the wrong
  // quantity. The gateway must enforce the limit (docs/gateway.md).
  //
  // An immediate-or-cancel order may be any size when this is off, because it
  // never rests: it trades against resting orders, each of which fits, and
  // whatever is left is dropped.
  //
  // At 32 bits there are never wide nodes, so this setting has no effect there
  // (every u32 order size fits a total).
  static constexpr bool allow_wide_orders = true;
};
static_assert(rt_policy<rt16_default_policy>);

// The same settings with 32-bit running totals (see total_bits above), for
// markets whose order sizes pass 65,535 lots. An experiment, slower than 16 bits
// when orders are small (docs/next-steps.md, "rt32").
struct rt32_default_policy : rt16_default_policy {
  static constexpr std::uint32_t total_bits = 32;
};
static_assert(rt_policy<rt32_default_policy>);

// The order book. The header comments of this file and of lob/rt/node.hpp
// say how orders are stored. Policy::total_bits chooses the width of the
// running totals; rt16_engine and rt32_engine (below the class) name the two.
// The memory resource given to the constructor must outlive the engine. An
// engine cannot be moved or copied.
template <rt_policy Policy = rt16_default_policy>
class rt_engine {
 private:
  using u8 = std::uint8_t;
  using u16 = std::uint16_t;
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;
  // The type of a running total, and the node built from it.
  using total_type =
      detail::rt_total_type<static_cast<std::uint32_t>(Policy::total_bits)>;
  using node_type = detail::rt_node<total_type>;
  // Is the running total 16 bits wide? Everything that follows from the width
  // (the tail cache's type, the level entry's size, the id row's size) is
  // chosen by this, never by has_wide_nodes.
  static constexpr bool narrow_totals = sizeof(total_type) == sizeof(u16);
  // Whether this book has wide nodes (one order above the largest total, alone
  // in a node). Only 16 bits does, and only if the policy allows wide orders:
  // at 32 bits every u32 order size fits in a total, so no order needs a node
  // to itself. The code that reads or writes a wide node sits inside
  // `if constexpr (has_wide_nodes)`, so without wide nodes it is not compiled.
  // The check that an order fits the node's total stays at 32 bits too, though
  // no caller who keeps each price level within a u32 can fail it.
  static constexpr bool has_wide_nodes = narrow_totals && Policy::allow_wide_orders;
  // True when any size a resting order may have fits a node's total, so the
  // caller has no size limit to keep: wide nodes take the big orders at 16
  // bits, and at 32 bits every u32 fits.
  static constexpr bool any_resting_size_fits = has_wide_nodes || !narrow_totals;

 public:
  using policy = Policy;

  static constexpr u32 levels_per_book = Policy::levels_per_book;
  static constexpr u32 merge_delay = Policy::merge_delay;
  static constexpr u32 lookahead_table = Policy::lookahead_table;
  static constexpr u32 lookahead_node = Policy::lookahead_node;
  static constexpr std::size_t node_capacity = Policy::node_capacity;
  static constexpr std::size_t max_live_orders = Policy::max_live_orders;
  static constexpr u32 generation_bits = Policy::generation_bits;
  static constexpr u32 total_bits = Policy::total_bits;
  // Whether this book can hold an order above 65,535 lots (as a wide node): true
  // for 16 bits with Policy::allow_wide_orders, never at 32 bits (where no order
  // needs one), and false when the policy turns wide orders off.
  static constexpr bool supports_wide_orders = has_wide_nodes;
  static_assert(node_capacity <= detail::rt_max_nodes<total_type>,
                "rt_engine: a packed location needs its top bit clear");
  static_assert(max_live_orders <= detail::rt_max_tickets,
                "rt_engine: tickets are 31 bits");
  static constexpr std::size_t slots_per_node = node_type::slots;
  using side = lob::side;
  using time_in_force = lob::time_in_force;

  using handle = lob::handle;
  using result = lob::result;

  // Requires: 0 < instrument_count <= (2^32 - 1) / 2 / levels_per_book, so
  //   that every level has a u32 index below 2^32 - 1, the value that means
  //   "none".
  // Ensures: every book is empty and every node is free.
  // On refusal: there is none; a caller that breaks the first line has a bug.
  //
  // instrument_count: how many instruments to serve, each with a buy book and
  // a sell book. The pool sizes come from the policy. `memory` supplies every
  // table the engine matches with (best prices, bitmap, levels, tickets, nodes
  // and id rows) as one allocation, made here; the default asks for huge
  // pages.
  explicit rt_engine(u32 instrument_count,
                       std::pmr::memory_resource& memory = huge_page_resource())
      : tables_(total_table_bytes(instrument_count), memory),
        occ_(layout::book_count(instrument_count), tables_),
        levels_(level_count(instrument_count), &tables_),
        tickets_(tables_),
        nodes_(node_capacity, &tables_),
        id_rows_(node_capacity * slots_per_node, &tables_),
        instrument_count_(instrument_count) {
    LOB_PRE(instrument_count > 0);
    LOB_PRE(instrument_count <=
            std::numeric_limits<u32>::max() / layout::books_per_instrument /
                levels_per_book);
    pend_.fill(nil);
    LOB_POST(tables_.full() && "every table is in the engine's one block");
    LOB_POST(total_lots_ == 0 && free_nodes() == node_capacity);
  }

  // Not copyable or movable: the engine's counters and free lists point into
  // its own pools, so a copy or move would leave them pointing at the wrong
  // memory.
  rt_engine(const rt_engine&) = delete;
  rt_engine& operator=(const rt_engine&) = delete;
  rt_engine(rt_engine&&) = delete;
  rt_engine& operator=(rt_engine&&) = delete;
  ~rt_engine() = default;

  // Requires (the caller's job, checked in debug builds only; the engine never
  //   refuses these, because request checking belongs to the gateway):
  //   instrument < the configured count; side is buy or sell; tif is rest or
  //   immediate_or_cancel; qty >= 1; for a resting order, qty plus the total
  //   already at its price level fits in 32 bits (a level that holds orders
  //   cannot cross, so this is also the whole of what would rest); `fill`
  //   does not call back into the engine and does not throw; one thread.
  // Ensures: filled + rested + discarded == qty, where rested is `remaining`
  //   when the result carries a handle and discarded is the rest (only an
  //   immediate_or_cancel remainder, or the whole order when refused); the
  //   fills reported add up to `filled`; the resting handle is live; every
  //   order a fill emptied is gone from the ticket table; the lots resting in
  //   the book, its live orders and the order's own price level change by
  //   exactly that; and the instrument's best buy stays below its best sell
  //   with its remembered best prices equal to what the bitmap says.
  // On refusal: result::rejected for a price at or above levels_per_book (no
  //   room for it), for no free node and for no usable ticket. Nothing was
  //   traded and nothing changed, and no handle comes back.
  //
  // Adds an order. It trades against the opposite side as far as `price`
  // allows, best price first and oldest first at each price. Then it rests
  // whatever is left at `price`, unless tif is immediate_or_cancel, in which
  // case the rest is dropped.
  //
  // The fill callback. fill(ticket, owner, quantity, resting_price, leaves)
  // is called once for each resting order traded. `ticket` is the low half of
  // that order's handle (the full handle would cost an extra read of the
  // ticket table for every order swept). `leaves` is what remains of that
  // order: 0 means it is gone and its handle is dead. fill cannot change the
  // book through its arguments, and must not call back into the engine. If it
  // throws, std::terminate runs.
  //
  // When there is no room. An order that should rest but finds no node to
  // join or open, or no ticket, gets result::rejected, not an assert, with no
  // fills and nothing changed. (A full pool alone refuses nothing: the order
  // may fit in the last node at its price.) A
  // trade cannot be undone, so an order that is going to trade and then rest
  // is checked for a ticket before it trades. A full ticket table alone does
  // not refuse it, because its own trade frees tickets (an order no larger than
  // the first resting order it meets fills completely and needs none). It is
  // refused only when no ticket can be handed out now and the first order it
  // would fill holds a ticket that has used every generation. That is
  // cautious on purpose: a later fill might have freed a usable ticket. An
  // immediate_or_cancel order needs no ticket and is still accepted.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result add(u32 instrument, side book_side, u32 price, u32 qty, owner_id owner,
             Fill&& fill, time_in_force tif = time_in_force::rest) noexcept {
    LOB_PRE(instrument < instrument_count_);
    LOB_PRE(static_cast<u32>(book_side) <= 1U);
    LOB_PRE(static_cast<u32>(tif) <= 1U);
    LOB_PRE(qty >= 1);
    LOB_PRE(price >= levels_per_book || tif != time_in_force::rest ||
            qty <= std::numeric_limits<u32>::max() -
                       own_level_total(instrument, book_side, price));
    // With wide orders off (Policy::allow_wide_orders), an order that may rest
    // must fit a node's total. An immediate-or-cancel order may be any size.
    // The limit holds even for an order the engine would refuse anyway (a price
    // outside the book here, a stale handle in amend()).
    LOB_PRE(any_resting_size_fits || tif != time_in_force::rest ||
            qty <= max_node_total);
    LOB_CAPTURE(level_before, contract_add_level(instrument, book_side, price));
    LOB_CAPTURE(before, contract_state(level_before));
    LOB_WATCH_FILLS(watched_fill, fill_tally, fill);
    LOB_CONTRACT_CALL(fill_tally.expect(
        contract_aggressor(instrument, book_side, price)));
    const result outcome = add_unchecked(instrument, book_side, price, qty,
                                         owner, watched_fill, tif);
    LOB_CONTRACT_CALL(contract_check_add(level_before, before, qty, tif,
                                         outcome, fill_tally, instrument,
                                         book_side, owner));
    return outcome;
  }

 private:
  template <class Fill>
  [[gnu::always_inline]] result add_unchecked(u32 instrument, side book_side,
                                              u32 price, u32 qty,
                                              owner_id owner, Fill& fill,
                                              time_in_force tif) noexcept {
    if constexpr (collect_stats) {
      ++(tif == time_in_force::rest ? stats_.requests_add
                                    : stats_.requests_ioc);
    }
    if (price >= levels_per_book) [[unlikely]] {
      return refuse_bad_price(qty);
    }
    return add_impl(instrument, book_side, price, qty, owner, fill, tif,
                    handle{});
  }

 public:
  // Requires: nothing of the handle: any 64-bit value is safe (safe is not
  //   authorised; that is the gateway's job). One thread.
  // Ensures: true exactly when the handle named a live order; then that
  //   order's lots left its level and the book, the live count fell by one
  //   and the handle is dead. false: nothing changed. (A refused cancel
  //   also leaves the waiting list of nodes to tidy up alone; no contract
  //   checks that, the directed test RefusalDoesNotAdvanceMergeRing does.) Either way the instrument's best buy stays
  //   below its best sell and the remembered best prices match the bitmap.
  // On refusal: false, for a handle that names no live order.
  //
  // Cancels the live resting order the handle names, a handle from add() or
  // amend(). Returns true if it cancelled the order. Returns false, having
  // changed nothing (not even the waiting list of nodes to tidy up), if the
  // handle names no live order. Any 64-bit value may be passed.
  //
  // Forced inline because GCC stopped inlining it into process() once it
  // gained the live check (whole run, results/gen_local: 100.3G instructions
  // without the forced inline, 94.5G with it).
  [[gnu::always_inline]] bool cancel(handle order_handle) noexcept {
    LOB_CAPTURE(order, contract_order(order_handle));
    LOB_CAPTURE(before, contract_state(order.level_index));
    const bool cancelled = cancel_unchecked(order_handle);
    LOB_CONTRACT_CALL(
        contract_check_cancel(before, order, cancelled, order_handle));
    return cancelled;
  }

 private:
  [[gnu::always_inline]] bool cancel_unchecked(handle order_handle) noexcept {
    if constexpr (collect_stats) {
      ++stats_.requests_cancel;
    }
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      if constexpr (collect_stats) {
        ++stats_.requests_stale;
      }
      return false;
    }
    // Tidy up first: it can move orders, so look this one up only afterwards.
    merge_waiting_node();
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    // Where the named order sits, read from the ticket table on its own (for
    // rule 16, below), not from what the removal below was told.
    LOB_CAPTURE(named_location, tickets_.location(ticket));
    const auto [node_idx, tag] = resolve(ticket);
    LOB_INVARIANT(id_row(node_idx)[tag].ticket == ticket &&
                  "the id row at the named order's location holds the named "
                  "ticket");
    cancel_located(node_idx, tag);
    LOB_CONTRACT_CALL(contract_check_cancelled(named_location));
    tickets_.release(ticket);
    return true;
  }

 public:
  // Requires: new_qty >= 1; if the order will be added again (any change but
  //   a smaller size at the same price), new_qty plus the total of the other
  //   orders at the destination level fits in 32 bits (the order's own old
  //   lots leave first when that is its own level); `fill` does not call back
  //   into the engine and does not throw. The handle may be anything.
  // Ensures: stale, or rejected with the order still live and untouched
  //   (resting is its handle), or rejected with the order gone for want of
  //   room, or done: the order rests under the same handle with new_qty less
  //   what it traded, or it traded in full and its handle is dead. The lots
  //   in the book, the live orders and the order's old level change by exactly
  //   that, the fills add up to `filled`, and the instrument's best buy stays
  //   below its best sell with its remembered best prices matching the bitmap.
  // On refusal: result::stale for a handle that names no live order; and
  //   result::rejected for a price at or above levels_per_book (the order
  //   stays live) or when the re-add finds no node (the order is gone).
  //
  // Changes the price or size of the resting order the handle names.
  // Instrument and side come from the resting order.
  //
  // Keeping its place. Same price and a smaller size: the order is reduced in
  // place and keeps its place in the queue. Same price and same size leaves
  // every order as it is, though like any amend it may run a waiting tidy-up
  // first, which can free a node. Any other change loses the place: the order is cancelled and
  // added again at the back of the queue at the new price, and that re-add
  // may trade.
  //
  // A price outside the book is refused with result::rejected before
  // anything changes: the order keeps its place, and result::resting is its
  // handle, which is still live.
  //
  // The handle. It stays the same while the order rests. If the re-add fills
  // in full, or is rejected, the handle is dead afterwards. A rejected re-add
  // made no fills. It can only be a re-add that crossed nothing, because after
  // a fill the amend's own ticket and a freed node guarantee the rest.
  //
  // A handle that names no live order gives result::stale and changes
  // nothing.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result amend(handle order_handle, u32 new_price, u32 new_qty,
               Fill&& fill) noexcept {
    LOB_PRE(new_qty >= 1);
    // With wide orders off, the amended order rests (or may) at its new size.
    LOB_PRE(any_resting_size_fits || new_qty <= max_node_total);
    LOB_CAPTURE(order, contract_order(order_handle));
    LOB_PRE(contract_amend_fits(order, new_price, new_qty));
    LOB_CAPTURE(before, contract_state(order.level_index));
    LOB_WATCH_FILLS(watched_fill, fill_tally, fill);
    LOB_CONTRACT_CALL(fill_tally.expect(
        contract_amend_aggressor(order, new_price, new_qty)));
    const result outcome =
        amend_unchecked(order_handle, new_price, new_qty, watched_fill);
    LOB_CONTRACT_CALL(contract_check_amend(before, order, order_handle,
                                           new_price, new_qty, outcome,
                                           fill_tally));
    return outcome;
  }

 private:
  template <class Fill>
  [[gnu::always_inline]] result amend_unchecked(handle order_handle,
                                                u32 new_price, u32 new_qty,
                                                Fill& fill) noexcept {
    if constexpr (collect_stats) {
      ++stats_.requests_amend;
    }
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      if constexpr (collect_stats) {
        ++stats_.requests_stale;
      }
      return result{handle{}, 0, 0, false, true};
    }
    // A price outside the book is refused before anything is touched, so the
    // order keeps its place and its handle.
    if (new_price >= levels_per_book) [[unlikely]] {
      return refuse_bad_price(new_qty, order_handle);
    }
    // Tidy up first: it can move orders, so look this one up only afterwards.
    merge_waiting_node();
    const auto [node_idx, tag] =
        resolve(ticket_table_type::ticket_of(order_handle));
    node_type& node = nodes_[node_idx];
    const u32 book = layout::book_of(node.level);
    const u32 instrument = layout::instrument_of(book);
    const side book_side = layout::side_of(book);
    const u32 ladder = layout::ladder_of(node.level);
    const u32 current_price = layout::ladder_index(book_side, ladder);

    // A wide node holds exactly one order, and its tag is the first tag.
    const bool wide = is_wide(node);
    LOB_INVARIANT(!wide || tag == first_tag);
    u32 slot = 0;
    u32 current_qty;
    if (wide) [[unlikely]] {
      if constexpr (has_wide_nodes) {
        current_qty = node.wide_qty();
      }
    } else {
      LOB_INVARIANT(node.count >= 1 && node.count <= slots_per_node);
      slot = node.find_tag_slot(tag);
      current_qty = node.slot_qty(slot);
    }
    if (new_price == current_price) {
      if (new_qty == current_qty) {
        if constexpr (collect_stats) {
          ++stats_.amend_unchanged;
        }
        return result{order_handle, 0, new_qty};
      }
      if (new_qty < current_qty) {
        if constexpr (collect_stats) {
          ++stats_.amend_shrunk_in_place;
        }
        const u32 diff = current_qty - new_qty;
        level_entry& level = levels_[node.level];
        level.total -= diff;
        total_lots_ -= diff;
        if (wide) [[unlikely]] {
          if constexpr (has_wide_nodes) {
            node.set_wide_qty(new_qty);
          }
          LOB_CONTRACT_CALL(contract_check_node(node_idx));
          return result{order_handle, 0, new_qty};
        }
        node.reduce_totals_slot(slot, diff);
        // Update the tail cache without a branch, as a cancel does. Here the
        // node keeps all its orders, so the special case for a node that has
        // just emptied does not arise.
        const cache_type is_tail = static_cast<cache_type>(level.tail == node_idx);
        const cache_type updated = pack_tail_cache(
            unpack_tail_total(level.cache) - diff, node.free_tags);
        level.cache = (level.cache & (is_tail - 1)) |
                      (updated & (cache_type{0} - is_tail));
        LOB_CONTRACT_CALL(contract_check_node(node_idx));
        return result{order_handle, 0, new_qty};
      }
    }
    const owner_id owner = id_row(node_idx)[tag].owner;
    // Rule 16 for the take-out of a re-adding amend, as for a cancel.
    LOB_CAPTURE(named_location, tickets_.location(
                                    ticket_table_type::ticket_of(order_handle)));
    LOB_INVARIANT(id_row(node_idx)[tag].ticket ==
                      ticket_table_type::ticket_of(order_handle) &&
                  "the id row at the named order's location holds the named "
                  "ticket");
    cancel_located(node_idx, tag);
    LOB_CONTRACT_CALL(contract_check_cancelled(named_location));
    if constexpr (collect_stats) {
      const result readded = add_impl(instrument, book_side, new_price, new_qty,
                                      owner, fill, time_in_force::rest,
                                      order_handle);
      ++(readded.rejected     ? stats_.amend_rejected
         : readded.filled != 0 ? stats_.amend_crossed
                               : stats_.amend_requeued);
      return readded;
    } else {
      return add_impl(instrument, book_side, new_price, new_qty, owner, fill,
                      time_in_force::rest, order_handle);
    }
  }


 public:
  // Requires: every request meets the "Requires" of its operation (add,
  //   cancel or amend) and has a type that is add, cancel or amend: the
  //   caller's job, checked in debug builds only. The block's memory holds
  //   block.size() requests, readable until process() returns.
  // Ensures: each request was applied as its operation would have applied it,
  //   in order, and done() was called exactly once for each, in order, right
  //   after it was applied. Every operation's own "Ensures" holds after each
  //   request.
  // On refusal: as each operation (a price outside the book, no node, no
  //   ticket, a stale handle); the request's done() says so and the block goes
  //   on.
  //
  // Applies block[0..block_size) strictly in order, each request as add(),
  // cancel() or amend() would handle it. `fill` is add()'s.
  //
  // When results come out. done(req_index, result) runs right after request
  // req_index and before request req_index+1 is touched, never at the end of
  // the block, so the first request in a burst does not wait for the rest. A
  // cancel reports a default handle and zero filled and remaining, with
  // `stale` set if the handle named no live order. An amend's result is
  // amend()'s. done gets a fresh std::size_t and a const result& (the same in
  // debug and release builds). done must not throw: if it does, std::terminate
  // runs, and by then the request has already taken effect (a resting order
  // is in the book, fills were made) and the rest of the block never runs, so
  // a failed acknowledgement cannot be retried by sending the block again.
  //
  // Look-ahead. While it works, it looks ahead in the block and asks the CPU
  // to start loading what later requests will need, so their data has arrived
  // when their turn comes. Policy::lookahead_table and lookahead_node set how
  // far.
  //
  // What is trusted. The block's requests meet the preconditions of add(),
  // cancel() and amend() (their "Requires"), and each has a known type: that
  // is the caller's job, checked in debug builds only. A price outside the
  // book (price >= levels_per_book) is not trusted: the add or amend is
  // refused with result::rejected and nothing changes (an amended order keeps
  // its handle, and `resting` says so). Handles are not trusted: any 64-bit
  // value is safe. Safe is not authorised: whether the sender may touch that
  // order is the gateway's job. A cancel's instrument, side and price, and an
  // amend's instrument and side, are hints for the look-ahead only, and may
  // hold any value (an amend's price is the new price, trusted as above).
  template <std::ranges::random_access_range Block, class Fill, class Done>
    requires std::ranges::sized_range<Block> &&
             std::same_as<std::ranges::range_value_t<Block>, request> &&
             std::invocable<Fill&, u32, owner_id, u32, u32, u32> &&
             std::invocable<Done&, std::size_t, const result&>
  void process(Block&& block, Fill&& fill, Done&& done) noexcept {
    LOB_CAPTURE(request_count, std::ranges::size(block));
    LOB_WATCH_DONE(watched_done, done_calls, done);
    process_unchecked(block, fill, watched_done);
    LOB_CONTRACT_CALL(LOB_POST(done_calls == request_count));
  }

 private:
  template <class Block, class Fill, class Done>
  [[gnu::always_inline]] void process_unchecked(Block& block, Fill& fill,
                                                Done& done) noexcept {
    const std::size_t block_size = std::ranges::size(block);
    if constexpr (collect_stats) {
      if (block_size != 0) {
        constexpr auto& bounds = rt_block_size_bounds;
        ++stats_.blocks_by_size[block_size <= bounds[0]   ? 0
                                : block_size <= bounds[1] ? 1
                                : block_size <= bounds[2] ? 2
                                : block_size <= bounds[3] ? 3
                                                          : 4];
      }
    }
    const auto first = std::ranges::begin(block);
    const auto apply = [&](std::size_t req_index) noexcept {
      const request& req = first[static_cast<std::ptrdiff_t>(req_index)];
      switch (static_cast<request_type>(req.type)) {
        case request_type::add:
          done(auto(req_index),
               static_cast<const result&>(
                   add(req.instrument, static_cast<side>(req.side), req.price,
                       req.qty, req.owner, fill,
                       static_cast<time_in_force>(req.tif))));
          break;
        case request_type::cancel:
          done(auto(req_index),
               static_cast<const result&>(
                   result{handle{}, 0, 0, false, !cancel(handle{req.handle})}));
          break;
        case request_type::amend:
          done(auto(req_index),
               static_cast<const result&>(
                   amend(handle{req.handle}, req.price, req.qty, fill)));
          break;
        default:
          LOB_PRE(false && "unknown request type");
          break;
      }
    };
    // Look-ahead follows both routes a request can take to its data, for
    // every request whatever its type, so it needs no branch on the type. The
    // route a request does not use costs a load of something already in
    // cache, or one wasted load.
    //  - By handle (cancel, amend): the ticket-table entry, then the node.
    //  - By price (add, or an amend's re-add): the level's entry, then its
    //    last node and that node's id row.
    // Every index is forced into range, so a hint or handle holding any value
    // stays safe.
    //
    // The level a request would rest at. A cancel's unused instrument, price
    // and side still name a real level.
    const auto level_ahead = [&](const request& req) noexcept {
      const u32 price = req.price < levels_per_book ? req.price : 0U;
      const u32 instrument =
          req.instrument < instrument_count_ ? req.instrument : 0U;
      return own_level_index(instrument, layout::side_hint(req.side), price);
    };
    // lookahead_table requests ahead: start loading the ticket-table entry
    // and the level entry. It uses _mm_prefetch, not __builtin_prefetch,
    // because the builtin compiled to nothing here.
    const auto table_ahead = [&](std::size_t req_index) noexcept {
      const request& req = first[static_cast<std::ptrdiff_t>(req_index)];
      _mm_prefetch(
          tickets_.entry_address(tickets_.ticket_to_preload(req.handle)),
          _MM_HINT_T0);
      _mm_prefetch(reinterpret_cast<const char*>(&levels_[level_ahead(req)]),
                   _MM_HINT_T0);
    };
    // lookahead_node requests ahead: the ticket-table entry has arrived by
    // now, so read it to find the node, and start loading that node.
    const auto node_ahead = [&](std::size_t req_index) noexcept {
      const request& req = first[static_cast<std::ptrdiff_t>(req_index)];
      const u32 packed =
          tickets_.location_unchecked(tickets_.ticket_to_preload(req.handle));
      // A dead ticket's entry holds a link, not a location, so this address
      // may lie outside the pool. It is built as a plain number and never
      // dereferenced.
      _mm_prefetch(reinterpret_cast<const char*>(
                       reinterpret_cast<std::uintptr_t>(nodes_.data()) +
                       (static_cast<std::size_t>(unpack_node(packed)) *
                        sizeof(node_type))),
                   _MM_HINT_T0);
      // By price: the level entry was requested lookahead_table -
      // lookahead_node requests ago, so it has arrived. A level with no
      // orders has no last node; node 0 stands in.
      const u32 tail = levels_[level_ahead(req)].tail;
      // Written as arithmetic, which leaves the compiler nothing to turn
      // into a jump: nil is all ones, so adding 1 to it wraps to 0, and any
      // other value gets 0 added. As "tail != nil ? tail : 0U" GCC 16.2
      // emitted a jump in some builds (-O3, or -O2 with -flto) and a
      // conditional move in others. The jump waits on the level entry asked
      // for only a few requests ago, and whether a level is empty is close
      // to random, so it was mispredicted about once every two requests:
      // 4 ns per message on the ES replay.
      static_assert(nil == std::numeric_limits<u32>::max());
      const u32 tail_node = tail + static_cast<u32>(tail == nil);
      _mm_prefetch(reinterpret_cast<const char*>(
                       reinterpret_cast<std::uintptr_t>(nodes_.data()) +
                       (static_cast<std::size_t>(tail_node) *
                        sizeof(node_type))),
                   _MM_HINT_T0);
      const char* row = reinterpret_cast<const char*>(id_rows_.data()) +
                        (static_cast<std::size_t>(tail_node) * slots_per_node *
                         sizeof(row_entry));
      _mm_prefetch(row, _MM_HINT_T0);
      if constexpr (sizeof(row_entry) * slots_per_node > cache_line_bytes) {
        _mm_prefetch(row + cache_line_bytes, _MM_HINT_T0);
      }
    };
    // The main loop, then two shorter loops for the end of the block, where
    // looking ahead would run past it.
    std::size_t req_index = 0;
    for (; req_index + lookahead_table < block_size; ++req_index) {
      table_ahead(req_index + lookahead_table);
      node_ahead(req_index + lookahead_node);
      apply(req_index);
    }
    for (; req_index + lookahead_node < block_size; ++req_index) {
      node_ahead(req_index + lookahead_node);
      apply(req_index);
    }
    for (; req_index < block_size; ++req_index) {
      apply(req_index);
    }
  }


 public:
  // The size of the one block that holds the engine's tables, and whether they
  // use all of it. A table built anywhere else, or a size sum that is out,
  // leaves the block short of full.
  [[nodiscard]] std::size_t table_bytes() const noexcept {
    return tables_.size();
  }
  [[nodiscard]] bool tables_fill_block() const noexcept {
    return tables_.full();
  }
  // Lots resting across all books.
  [[nodiscard]] u64 resting_lots() const noexcept { return total_lots_; }
  // Lots resting at one price level.
  // Requires: instrument below the configured count, a side that is buy or
  //   sell, and a price below levels_per_book (checked in debug builds only).
  [[nodiscard]] u64 level_total(u32 instrument, side book_side,
                                u32 price) const noexcept {
    LOB_PRE(instrument < instrument_count_);
    LOB_PRE(book_side == side::buy || book_side == side::sell);
    LOB_PRE(price < levels_per_book);
    return own_level_total(instrument, book_side, price);
  }
  // How many nodes have ever been taken from the never-used part of the pool.
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  // Nodes an add could still take: never used, plus freed ones.
  [[nodiscard]] std::size_t free_nodes() const noexcept {
    return (node_capacity - fresh_) + free_count_;
  }
  // Bytes of nodes and id rows ever used, plus the whole ticket table. It
  // counts what was used, not what is in use now, because the pools are
  // allocated and zeroed up front. It leaves out the level table and the
  // occupancy bitmap.
  [[nodiscard]] std::size_t high_water_bytes() const noexcept {
    return (fresh_ * sizeof(node_type)) +
           (fresh_ * slots_per_node * sizeof(row_entry)) + tickets_.bytes();
  }

  static constexpr bool collect_stats = Policy::collect_stats;

  // The running counts. All zero unless Policy::collect_stats is true.
  [[nodiscard]] const rt_stats& stats() const noexcept {
    if constexpr (collect_stats) {
      return stats_;
    } else {
      static const rt_stats none{};
      return none;
    }
  }
  // Zeroes the counts.
  void reset_stats() noexcept {
    if constexpr (collect_stats) {
      stats_ = rt_stats{};
    }
  }

  // Counts what the books hold now by walking every level. Slow (it reads
  // every node), so call it between runs, never on the request path. It does
  // not depend on Policy::collect_stats and adds nothing to the other
  // functions.
  [[nodiscard, gnu::cold, gnu::noinline]] rt_census census() const noexcept {
    rt_census out;
    out.tickets_issued = tickets_.issued();
    out.tickets_retired = tickets_.retired();
    const u32 book_count = instrument_count_ * layout::books_per_instrument;
    for (u32 book = 0; book < book_count; ++book) {
      std::uint64_t book_nodes = 0;
      std::uint64_t book_orders = 0;
      std::uint64_t book_levels = 0;
      u32 best_ladder = nil;
      u32 worst_ladder = 0;
      for (u32 ladder = 0; ladder < levels_per_book; ++ladder) {
        const level_entry& level =
            levels_[layout::storage_level_index(book, ladder)];
        if (level.head == nil) {
          continue;
        }
        ++book_levels;
        if (best_ladder == nil) {
          best_ladder = ladder;
        }
        worst_ladder = ladder;
        std::size_t nodes_in_level = 0;
        for (u32 node_idx = level.head; node_idx != nil;
             node_idx = nodes_[node_idx].next) {
          const node_type& node = nodes_[node_idx];
          ++nodes_in_level;
          book_orders += node.count;
          if constexpr (has_wide_nodes) {
            if (node.wide) {
              ++out.wide_nodes;
              continue;
            }
          }
          const auto position = position_of(node);
          ++out.node_fill[static_cast<std::size_t>(position)][node.count - 1U];
        }
        book_nodes += nodes_in_level;
        ++out.nodes_per_level[std::min<std::size_t>(
                                    nodes_in_level,
                                    out.nodes_per_level.size()) -
                                1];
      }
      out.live_nodes += book_nodes;
      out.live_orders += book_orders;
      out.levels_with_orders += book_levels;
      if (book_levels == 0) {
        continue;
      }
      ++out.books_with_orders;
      out.max_nodes_per_book = std::max(out.max_nodes_per_book, book_nodes);
      out.max_levels_per_book = std::max(out.max_levels_per_book, book_levels);
      if (book_orders > out.max_orders_per_book) {
        out.max_orders_per_book = book_orders;
        out.busiest_book = book;
      }
      const std::uint64_t span = worst_ladder - best_ladder;
      out.max_span_ticks = std::max(out.max_span_ticks, span);
      out.sum_span_ticks += span;
    }
    return out;
  }

 private:
  static constexpr u32 tag_bits =
      static_cast<u32>(std::countr_zero(slots_per_node));
  static constexpr u32 tag_mask = static_cast<u32>(slots_per_node) - 1;
  // The largest running total a node can hold. At 32 bits it is the largest
  // u32. The caller keeps a level's lots within a u32 (a debug-build contract),
  // but a release build must still not wrap a node's total if it does not, so
  // the checks below are written as subtractions at 32 bits ("qty <= max -
  // last_total"): "last_total + qty <= max" would itself wrap in a u32.
  static constexpr u32 max_node_total = std::numeric_limits<total_type>::max();
  // A node's free_tags has one bit per tag, set while no order holds that
  // tag. A new node's first order takes tag 0.
  static constexpr u32 first_tag = 0;
  using free_tags_type = typename node_type::free_tags_type;
  static constexpr free_tags_type all_tags_free =
      static_cast<free_tags_type>((u32{1} << slots_per_node) - 1);
  static constexpr free_tags_type all_tags_free_except_0 =
      static_cast<free_tags_type>(all_tags_free & ~free_tags_type{1});
  // The tail cache (see level_entry) holds the last total in its top half and
  // the free tags in its bottom half: one u32 at 16 bits (16 + 16), one u64 at
  // 32 bits (32 + 32; 8 free-tag bits would leave the rest of the low half
  // empty, but a 32-bit total needs the whole top half).
  using cache_type = std::conditional_t<narrow_totals, u32, u64>;
  static constexpr u32 tail_cache_shift = std::numeric_limits<total_type>::digits;
  using layout = detail::book_layout<levels_per_book>;
  using ticket_table_type =
      detail::ticket_table<max_live_orders, generation_bits>;
  // A cancel that leaves a node exactly half full (8 orders of 16, or 4 of 8
  // at 32 bits) asks for
  // a tidy-up of that node (see merge_waiting_node()). It is an equality
  // test, so a node asks once as it shrinks past half, not on every cancel
  // below it. Only half is a trigger: a node that could not fold at 8
  // orders almost never folds later at 4 or 2, because its neighbours are
  // still full. Measured on 9 Dec 2026 (results/merge_local), 18% of the
  // asks at 8 orders ended in a fold, against 5.5% at 4 and 4.5% at 2, so
  // those two extra triggers spent about 45% of the merging prefetch traffic
  // for about 21% of the folds. Asking only at half was faster in every seed
  // and cost 0.6 MB more memory.
  static constexpr u32 merge_trigger_half =
      static_cast<u32>(slots_per_node) / 2;

  static constexpr std::size_t cache_line_bytes = detail::rt_node_bytes;
  // A node: see detail::rt_node in lob/rt/node.hpp (node_type is declared at
  // the top of the class).

  // Is this a wide node? Always false at 32 bits, which has none.
  [[nodiscard, gnu::always_inline]] static bool is_wide(
      const node_type& node) noexcept {
    if constexpr (has_wide_nodes) {
      return node.wide != 0;
    } else {
      return false;
    }
  }
  // Why a neighbour refused a fold (merge_node), kept only for the counters.
  enum class refusal : u8 { none, no_neighbour, wide, too_full, overflow };


  // One entry of an id row: an order's ticket and owner, side by side. A node
  // has a row of 16 entries (128 bytes; 8 entries and 64 bytes at 32 bits),
  // indexed by tag. A fill reads both
  // numbers from here, one cache miss per order filled, where reading the
  // owner elsewhere would cost a second (sweeps of 8+ orders went 735 ->
  // 485 ns).
  struct row_entry {
    u32 ticket;
    owner_id owner;
  };
  static_assert(sizeof(row_entry) * slots_per_node ==
                    (narrow_totals ? 2 * cache_line_bytes : cache_line_bytes),
                "a node's id row is two cache lines at 16 slots (the 128-byte "
                "row the comments above and the look-ahead refer to) and one "
                "at 8");

  // What resting an order gives back: the new handle, and whether there was
  // room.
  struct rest_outcome {
    handle order_handle;
    bool ok;
  };

  // "No node" in a link, and "empty" in the waiting list for tidy-ups.
  static constexpr u32 nil = std::numeric_limits<u32>::max();
  // The occupancy map says "no level" with its own constant; the two are
  // compared with each other, so they must be the same value.
  static_assert(nil == detail::occupancy<levels_per_book>::none);
  static_assert(slots_per_node <= rt_census_node_sizes,
                "the census counts nodes by orders held, one entry per slot "
                "(a node of fewer slots uses the first entries)");
  // Places in the waiting list for tidy-ups (see pend_).
  static constexpr u32 ring_size = merge_delay;

  // Where `node` sits in its level's list (counters and census only).
  [[nodiscard]] static rt_node_position position_of(
      const node_type& node) noexcept {
    if (node.prev == nil) {
      return node.next == nil ? rt_node_position::only
                              : rt_node_position::head;
    }
    return node.next == nil ? rt_node_position::tail
                            : rt_node_position::middle;
  }

  // Adds one to a refusal counter (counters only).
  static void count_refusal(rt_stats::refusals& counts,
                            refusal reason) noexcept {
    switch (reason) {
      case refusal::no_neighbour: ++counts.no_neighbour; break;
      case refusal::wide: ++counts.wide; break;
      case refusal::too_full: ++counts.too_full; break;
      case refusal::overflow: ++counts.overflow; break;
      case refusal::none: break;
    }
  }

  // One price level: its first and last node, and the lots resting there.
  //
  // The problem. A new order joins the back of its level. To tell whether it
  // fits in the last node, the engine needs that node's last total and which
  // tags are free. Reading the node for them is a cache miss.
  //
  // The tail cache. A copy of both numbers sits here in the level's own
  // entry: last total in the top 16 bits, free tags in the bottom 16. An add
  // can then decide, and write, without reading the node first. Writing to
  // memory that is not in cache is cheap (the CPU queues the write); reading
  // it stalls.
  //
  // A wide last node caches zero free tags, so nothing ever fits behind it.
  //
  // At 32 bits the cache is a u64 (a 32-bit last total and the free tags), so
  // the entry would be 24 bytes and some would straddle two cache lines. It is
  // padded to 32 bytes and aligned to 32, so an entry never does. This doubles
  // the level array's memory (500 instruments at 128 levels: 2 MB to 4 MB).
  static constexpr std::size_t level_entry_bytes = narrow_totals ? 16 : 32;
  static constexpr std::size_t level_entry_alignment =
      narrow_totals ? alignof(u32) : level_entry_bytes;
  struct alignas(level_entry_alignment) level_entry {
    u32 head = nil, tail = nil, total = 0;
    cache_type cache = 0;
  };
  static_assert(sizeof(level_entry) == level_entry_bytes,
                "a level is 16 bytes (four to a cache line), as the policy "
                "comments say, or 32 bytes (two to a cache line) at 32 bits");
  static_assert(cache_line_bytes % sizeof(level_entry) == 0,
                "a level entry must not straddle two cache lines");

  [[nodiscard]] static std::size_t level_count(u32 instrument_count) noexcept {
    return static_cast<std::size_t>(layout::book_count(instrument_count)) *
           levels_per_book;
  }
  // The size of the engine's one allocation: every table of the member list
  // below.
  [[nodiscard]] static std::size_t total_table_bytes(
      u32 instrument_count) {
    return detail::occupancy<levels_per_book>::table_bytes(
               layout::book_count(instrument_count)) +
           detail::table_bytes_for<level_entry>(level_count(instrument_count)) +
           ticket_table_type::table_bytes() +
           detail::table_bytes_for<node_type>(node_capacity) +
           detail::table_bytes_for<row_entry>(node_capacity * slots_per_node);
  }

  [[nodiscard]] u32 own_level_index(u32 instrument, side book_side,
                                    u32 price) const noexcept {
    return layout::level_index(layout::book_index(instrument, book_side),
                               layout::ladder_index(book_side, price));
  }
  [[nodiscard]] u32 own_level_total(u32 instrument, side book_side,
                                    u32 price) const noexcept {
    return levels_[own_level_index(instrument, book_side, price)].total;
  }

  // Packing helpers. A location is (node number << tag bits) | tag (tag bits
  // are 4 at 16 slots, 3 at 8). A tail cache is (last total << total bits) |
  // free tags. They are a few instructions each, used
  // inside add, cancel and match, and forced inline so none can become a call
  // on those paths. Leaving the attribute off was not measured.
  [[gnu::always_inline]] static u32 pack_location(u32 node_idx,
                                                  u32 tag) noexcept {
    return (node_idx << tag_bits) | tag;
  }
  [[gnu::always_inline]] static u32 unpack_node(u32 packed) noexcept {
    return packed >> tag_bits;
  }
  [[gnu::always_inline]] static u32 unpack_tag(u32 packed) noexcept {
    return packed & tag_mask;
  }
  [[gnu::always_inline]] static cache_type pack_tail_cache(
      u32 last_total, u32 free_tags) noexcept {
    return static_cast<cache_type>(
        (static_cast<cache_type>(last_total) << tail_cache_shift) | free_tags);
  }
  [[gnu::always_inline]] static u32 unpack_tail_total(cache_type cache) noexcept {
    return static_cast<u32>(cache >> tail_cache_shift);
  }
  [[gnu::always_inline]] static u32 unpack_tail_free_tags(
      cache_type cache) noexcept {
    return static_cast<u32>(cache & all_tags_free);
  }

  // The id row of a node: one entry of {ticket, owner} per slot, indexed by tag.
  [[nodiscard]] std::span<row_entry, slots_per_node> id_row(
      u32 node_idx) noexcept {
    return std::span<row_entry, slots_per_node>(
        id_rows_.data() + (static_cast<std::size_t>(node_idx) * slots_per_node),
        slots_per_node);
  }
  // Reads the ticket and owner stored under a tag in a node's id row.
  [[nodiscard]] const row_entry& id_entry(u32 node_idx, u32 tag) const noexcept {
    return id_rows_[(static_cast<std::size_t>(node_idx) * slots_per_node) + tag];
  }

  // Decides whether an add that is going to trade must be refused for lack of
  // a ticket. It is asked only once every ticket has been handed out at least
  // once, and first looks for one that has come back. `level` is the best
  // level on the opposite side, the one the add trades with first. Returns
  // true to refuse.
  //
  // How it decides. The trade starts with the first resting order at that
  // level. If the add is no larger than that order, it fills inside it or
  // exactly fills it, and rests nothing, so it needs no ticket (a 100-lot add
  // against a 100-lot order is done in one fill). If it is larger, that order
  // fills whole and its ticket is freed, and the remainder can take it, unless
  // that ticket has used every generation. Only then is the add refused.
  //
  // This is cautious on purpose: a later order in the sweep might free a
  // usable ticket, or the sweep might leave no remainder at all.
  [[nodiscard, gnu::noinline]] bool refuse_for_ticket(
      u32 level, u32 qty) noexcept {
    if (tickets_.can_alloc()) {
      return false;
    }
    const u32 node_idx = levels_[level].head;
    const node_type& node = nodes_[node_idx];
    u32 first = 0;  // stays 0 only where is_wide() is always false (32 bits)
    u32 tag = first_tag;
    if (is_wide(node)) [[unlikely]] {
      if constexpr (has_wide_nodes) {
        first = node.wide_qty();
      }
    } else {
      first = node.slot_qty(0);
      tag = node.tags[0];
    }
    return qty > first && !tickets_.reusable(id_row(node_idx)[tag].ticket);
  }

  // Is there a node to take, either a freed one or one never used?
  [[nodiscard]] bool can_add_node() const noexcept {
    return free_head_ != nil || fresh_ < node_capacity;
  }

  // Gives back the ticket of an order that filled whole. `entry` is that
  // order's id-row entry.
  void release_filled(row_entry entry) noexcept {
    tickets_.release(entry.ticket);
  }

  // Records that the ticket's order now sits at (node_idx, tag), and returns
  // the order's handle.
  [[nodiscard]] handle make_handle(u32 node_idx, u32 tag, u32 ticket,
                                   u32 gen) noexcept {
    tickets_.set_location(ticket, pack_location(node_idx, tag));
    return ticket_table_type::make(ticket, gen);
  }

  // Tidies up a part-empty node, a few cancels after it emptied.
  //
  // The problem. Cancels leave gaps. A price level that once held 16 orders
  // in one node can end up as three nodes holding 2 orders each. A big trade
  // at that price must then read three cache lines to fill 6 orders, where
  // one line would have done.
  //
  // The cure. When a cancel leaves a node half empty, fold its orders into
  // the node beside it and free the empty one.
  //
  // Why not fold at once. The node beside it is probably not in the CPU
  // cache, so reading it would stall the cancel that found the gap. So that
  // cancel only asks the CPU to start loading the neighbour, and puts the
  // node on a short waiting list. Eight cancels later (merge_delay) the
  // neighbour has arrived, and this function does the fold cheaply.
  //
  // Why it runs first. Folding moves orders from one node to another, so an
  // order's recorded location can change here. Every cancel and amend of a
  // live order (at a price inside the book) calls this before looking up where
  // that order is, so it never acts on a location
  // that is about to go stale.
  //
  // When there is nothing to do. By the time its turn comes, the node may
  // have emptied completely, filled up again, or become a single large
  // order. Then it is left as it is.
  //
  // How the counters see it (collect_stats). The list holds node numbers, and
  // a freed node's number can be handed to a new node before its turn comes.
  // The check is made on whatever node holds that number now: if it is at half
  // or less and not wide, it is tidied like any other, and counts as folded or
  // failed. Only a node that is empty, wide, or above half counts as skipped.
  void merge_waiting_node() noexcept {
    const u32 slot = pend_cursor_ & (ring_size - 1);
    const u32 due = pend_[slot];
    pend_[slot] = nil;
    if (due != nil) {
      if constexpr (collect_stats) {
        ++stats_.merges_due;
      }
      node_type& due_node = nodes_[due];
      // The node went on the list when a cancel left it half full. By now
      // further cancels may have emptied it more, so the test is "at most
      // half full". The trigger is fixed at half; make it a policy setting
      // if another is measured.
      if (due_node.count != 0 && !is_wide(due_node) &&
          due_node.count <= merge_trigger_half) {
        merge_node(due, due_node, levels_[due_node.level]);
      } else if constexpr (collect_stats) {
        // A freed node has count 0 and a stale wide flag: it is "other", as
        // is a node that is now wide.
        if (due_node.count == 0 || is_wide(due_node)) {
          ++stats_.skipped_other;
        } else {
          ++stats_.skipped_refilled;
        }
      }
    }
  }
  // Looks up where a live ticket's order sits now, as (node, tag).
  [[nodiscard]] std::pair<u32, u32> resolve(u32 ticket) const noexcept {
    const u32 packed = tickets_.location(ticket);
    return {unpack_node(packed), unpack_tag(packed)};
  }

  // Takes a node: the most recently freed one, else one never used. The
  // caller has checked that one exists.
  [[nodiscard]] u32 alloc_node() noexcept {
    if (free_head_ != nil) [[likely]] {
      const u32 node_idx = free_head_;
      free_head_ = nodes_[node_idx].next;
      --free_count_;
      if constexpr (collect_stats) {
        ++stats_.node_from_free_list;
      }
      return node_idx;
    }
    LOB_INVARIANT(fresh_ < node_capacity);
    if constexpr (collect_stats) {
      ++stats_.node_from_fresh;
    }
    return static_cast<u32>(fresh_++);
  }

  // Takes a node out of its level's list and frees it. It also updates the
  // level's first and last node, clears the level's occupancy bit if the level
  // is now empty, and fixes the tail cache if the last node went.
  void drop_node(u32 idx, node_type& node, level_entry& level) noexcept {
    if constexpr (collect_stats) {
      ++stats_.nodes_freed_at[static_cast<std::size_t>(position_of(node))];
    }
    if (node.prev != nil) {
      nodes_[node.prev].next = node.next;
    } else {
      level.head = node.next;
    }
    if (node.next != nil) {
      nodes_[node.next].prev = node.prev;
    } else {
      level.tail = node.prev;
    }
    if (level.head == nil) {
      occ_.clear(node.level);
    }
    if (node.next == nil && node.prev != nil) {
      // The last node is leaving, so the one before it becomes last. The
      // level's cache still holds the old last node's numbers, so refill it
      // from the new one.
      const node_type& prev_node = nodes_[node.prev];
      level.cache = pack_tail_cache(prev_node.last_total(),
                                    prev_node.free_tags);
    }
    // A count of 0 marks a freed node. A freed node may still be on the
    // waiting list for tidy-ups, and this is how that is noticed.
    node.count = 0;
    node.next = free_head_;
    free_head_ = idx;
    ++free_count_;
    // The level's last node may be a different one now.
    LOB_CONTRACT_CALL(contract_check_tail(level, node.level));
  }

  // Rests `qty` lots at the back of the level `level_index` (its book number *
  // levels_per_book + its ladder position). Returns ok == false, having
  // changed nothing live, if there is no room.
  //
  // `reuse` is the handle to keep when an amend re-adds an order (its ticket
  // and generation stay), or the default handle to get a new ticket.
  //
  // The input must be as add() requires (valid instrument, side and tif,
  // quantity at least 1, level total not overflowing), and the price must
  // already have been found to be inside the book. A
  // level's total is 32 bits; widen it if quantities become base units rather
  // than lots. (A node's total is checked separately: an order that would
  // overflow it opens a new node.)
  [[nodiscard]] rest_outcome rest_order(u32 level_index, u32 qty,
                                        owner_id owner,
                                        handle reuse) noexcept {
    level_entry& level = levels_[level_index];
    const u32 node_idx = level.tail;

    // Does it fit in the level's last node? Decided from the copy of that
    // node's numbers kept in the level entry, so the node is not read.
    u32 count = 0;
    u32 last_total = 0;
    u32 free_tags = 0;
    bool fits_tail = false;
    if ((!has_wide_nodes || qty <= max_node_total) && node_idx != nil) {
      // A wide last node caches no free tags, so it counts as full.
      free_tags = unpack_tail_free_tags(level.cache);
      last_total = unpack_tail_total(level.cache);
      count = static_cast<u32>(slots_per_node) -
              static_cast<u32>(std::popcount(free_tags));
      fits_tail = count < slots_per_node &&
                  (has_wide_nodes ? last_total + qty <= max_node_total
                                  : qty <= max_node_total - last_total);
    }

    // Check for room before changing anything, so a refusal leaves no trace.
    // (Handing out a ticket may retire used-up ones; that is not live state.)
    if (!fits_tail && !can_add_node()) [[unlikely]] {
      if constexpr (collect_stats) {
        ++stats_.requests_rejected_no_node;
      }
      return {handle{}, false};
    }
    u32 ticket = ticket_table_type::ticket_of(reuse);
    u32 gen = ticket_table_type::gen_of(reuse);
    if (reuse == handle{}) {
      if (!tickets_.alloc(ticket, gen)) [[unlikely]] {
        if constexpr (collect_stats) {
          ++stats_.requests_rejected_no_ticket;
        }
        return {handle{}, false};
      }
    }

    level.total += qty;
    total_lots_ += qty;
    if constexpr (collect_stats) {
      // Why a new node was needed, in order: the order is too big for a shared
      // node; the level is empty; the last node is wide; the last node has no
      // free slot; or the totals would pass the largest a total can hold
      // (65,535 at 16 bits, 4,294,967,295 at 32).
      if (fits_tail) {
        ++stats_.add_joined_tail;
      } else if (has_wide_nodes && qty > max_node_total) {
        ++stats_.add_wide_order;
      } else if (node_idx == nil) {
        ++stats_.add_new_level;
      } else if (is_wide(nodes_[node_idx])) {
        // Read from the node itself: the level's cache is refilled from a
        // wide node's first total when the node after it is dropped, so it is
        // not always 0 for a wide tail.
        ++stats_.add_new_node_tail_wide;
      } else if (count == slots_per_node) {
        ++stats_.add_new_node_tail_full;
      } else {
        ++stats_.add_new_node_totals_overflow;
      }
      stats_.levels_created += static_cast<u64>(node_idx == nil);
    }
    if (fits_tail) {
      node_type& node = nodes_[node_idx];
      const u32 tag = static_cast<u32>(std::countr_zero(free_tags));
      free_tags &= free_tags - 1;
      node.totals[count] = static_cast<total_type>(last_total + qty);
      node.tags[count] = static_cast<u8>(tag);
      node.count = static_cast<u8>(count + 1);
      node.free_tags = static_cast<free_tags_type>(free_tags);
      id_row(node_idx)[tag] = row_entry{ticket, owner};
      level.cache = pack_tail_cache(last_total + qty, free_tags);
      // Placing an order, or putting an amended one back, takes a new place in
      // the queue (an order that a fold merely moves does not come here). The
      // number must exist before the node is checked: it checks queue order.
      // Debug builds only: write the ticket's location now, before the node is
      // checked, because the check reads it back (rule 15). make_handle()
      // below writes the same value again; the release code stays as it was.
      LOB_CONTRACT_CALL(
          tickets_.set_location(ticket, pack_location(node_idx, tag)));
      LOB_CONTRACT_CALL(tickets_.record_placed(
          ticket, layout::ladder_of(level_index), owner, qty));
      LOB_CONTRACT_CALL(contract_check_node(node_idx));
      return {make_handle(node_idx, tag, ticket, gen), true};
    }
    const u32 new_node_idx = alloc_node();
    node_type& node = nodes_[new_node_idx];
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (has_wide_nodes && qty > max_node_total) [[unlikely]] {
      // Too big for a 16-bit total: the order gets a wide node to itself.
      if constexpr (has_wide_nodes) {
        node.wide = 1;
        node.count = 1;
        node.tags[0] = first_tag;
        node.free_tags = 0;
        node.set_wide_qty(qty);
      }
    } else {
      node.wide = 0;
      node.totals[0] = static_cast<total_type>(qty);
      node.tags[0] = first_tag;
      node.count = 1;
      node.free_tags = all_tags_free_except_0;
    }
    if (node_idx != nil) {
      nodes_[node_idx].next = new_node_idx;
    } else {
      level.head = new_node_idx;
      occ_.set(level_index);
    }
    level.tail = new_node_idx;
    id_row(new_node_idx)[first_tag] = row_entry{ticket, owner};
    level.cache = is_wide(node)
                      ? cache_type{0}
                      : pack_tail_cache(qty, all_tags_free_except_0);
    LOB_CONTRACT_CALL(
        tickets_.set_location(ticket, pack_location(new_node_idx, first_tag)));
    LOB_CONTRACT_CALL(tickets_.record_placed(
        ticket, layout::ladder_of(level_index), owner, qty));
    LOB_CONTRACT_CALL(contract_check_node(new_node_idx));
    return {make_handle(new_node_idx, first_tag, ticket, gen), true};
  }

  // Removes the order at (node_idx, tag) from its node and level. The caller
  // has already run the due tidy-up, and decides what happens to the order's
  // ticket. Every path counts one cancel toward merge_delay.
  void cancel_located(u32 node_idx, u32 tag) noexcept {
    node_type& node = nodes_[node_idx];
    level_entry& level = levels_[node.level];
    if constexpr (has_wide_nodes) {
      if (node.wide) [[unlikely]] {
        // A wide node holds one order, so the whole node goes.
        const u32 qty = node.wide_qty();
        level.total -= qty;
        total_lots_ -= qty;
        drop_node(node_idx, node, level);
        if constexpr (collect_stats) {
          stats_.levels_emptied_by_cancel += static_cast<u64>(level.head == nil);
        }
        ++pend_cursor_;
        return;
      }
    }
    const u32 count = node.count;
    LOB_INVARIANT(count >= 1 && count <= slots_per_node);
    const u32 slot = node.find_tag_slot(tag);
    const u32 qty = node.slot_qty(slot);
    node.remove_totals_slot(slot, qty);
    node.remove_tag_slot(slot);
    node.count = static_cast<u8>(count - 1);
    node.free_tags = static_cast<free_tags_type>(node.free_tags | (1U << tag));
    level.total -= qty;
    total_lots_ -= qty;

    // Update the tail cache without a branch: a branch on "is this the last
    // node" is wrong about half the time. `count > 1` is in the mask because
    // when the node's only order leaves, the node is freed and the cache is
    // refilled from the node before it instead.
    const cache_type is_tail = static_cast<cache_type>(level.tail == node_idx) &
                               static_cast<cache_type>(count > 1);
    const cache_type updated =
        pack_tail_cache(unpack_tail_total(level.cache) - qty, node.free_tags);
    level.cache = (level.cache & (is_tail - 1)) |
                  (updated & (cache_type{0} - is_tail));

    if (count == 1) {
      drop_node(node_idx, node, level);
      if constexpr (collect_stats) {
        stats_.levels_emptied_by_cancel += static_cast<u64>(level.head == nil);
      }
      ++pend_cursor_;
      return;
    }
    LOB_CONTRACT_CALL(contract_check_node(node_idx));

    // Cancels leave nodes part empty. Folding a sparse node into its
    // neighbour keeps levels dense, so a sweep reads fewer cache lines and the
    // pool lasts longer. The fold is not done here, because the neighbours
    // are probably not in cache. Instead, ask the CPU to start loading them,
    // and the node's own id row (the fold copies its entries), and put the
    // node on the waiting list for the tidy-up that runs merge_delay cancels
    // from now. The trigger stays a branch: branch-free forms were measured
    // and rejected.
    if (node.count == merge_trigger_half) {
      if constexpr (collect_stats) {
        ++stats_.merge_triggers[static_cast<std::size_t>(position_of(node))];
      }
      if (node.next != nil) {
        _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.next]),
                     _MM_HINT_T0);
      }
      if (node.prev != nil) {
        _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.prev]),
                     _MM_HINT_T0);
      }
      _mm_prefetch(reinterpret_cast<const char*>(id_row(node_idx).data()),
                   _MM_HINT_T0);
      pend_[pend_cursor_ & (ring_size - 1)] = node_idx;
    }
    ++pend_cursor_;
  }

  // Folds this sparse node into a neighbour, then frees it.
  //
  // Where its orders go. Into the node before it if that has room, otherwise
  // into the node after it. Room means the orders fit in the node's slots (16,
  // or 8 at 32 bits) and the totals fit in a running total (16 or 32 bits); a
  // wide neighbour never has room. If neither has
  // room, nothing changes.
  //
  // What moves. Each moved order takes a fresh tag in the target, so its
  // id-row entry is copied and its ticket's recorded location is rewritten.
  // That is why every cancel and amend runs the tidy-up before looking up its
  // own order. Totals change too. Example: the node before has totals 5, 8
  // and this node has 2, 6. Joining the node before gives 5, 8, 10, 14: moved
  // totals gain the 8. Now say this node (2, 6) goes in front of a node after
  // it with totals 4, 9. That gives 2, 6, 10, 15: moved totals keep their
  // values, and the old ones gain this node's last total (6).
  //
  // The tail cache. Folding into the node before needs no update here: if this
  // node was the last node, freeing it refills the cache from the node before.
  // Folding into the node after must refresh the cache when that node is the
  // last, because its last total changed.
  void merge_node(u32 node_idx, node_type& node, level_entry& level) noexcept {
    // This node is never wide here: a cancel removes a wide node whole, and the
    // tidy-up skips wide nodes.
    LOB_INVARIANT(!is_wide(node));
    const u32 count_moving = node.count;
    const u32 last_moving = node.last_total();
    const u32 prev_idx = node.prev;
    // Why the node before refused (counters only).
    [[maybe_unused]] refusal before_refusal = refusal::none;
    if (prev_idx != nil && !is_wide(nodes_[prev_idx])) {
      node_type& prev_node = nodes_[prev_idx];
      const u32 count_prev = prev_node.count;
      const u32 last_prev = prev_node.last_total();
      if (count_prev + count_moving <= slots_per_node &&
          (has_wide_nodes ? last_prev + last_moving <= max_node_total
                          : last_moving <= max_node_total - last_prev)) {
        for (u32 slot = 0; slot < count_moving; ++slot) {
          prev_node.totals[count_prev + slot] =
              static_cast<total_type>(node.totals[slot] + last_prev);
          const u32 new_tag = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(prev_node.free_tags)));
          prev_node.free_tags &= prev_node.free_tags - 1;
          prev_node.tags[count_prev + slot] = static_cast<u8>(new_tag);
          const row_entry entry = id_row(node_idx)[node.tags[slot]];
          id_row(prev_idx)[new_tag] = entry;
          tickets_.set_location(entry.ticket,
                                pack_location(prev_idx, new_tag));
        }
        prev_node.count = static_cast<u8>(count_prev + count_moving);
        if constexpr (collect_stats) {
          // Before drop_node, which reuses the node's links.
          ++stats_.folded_before;
          ++stats_.due_folded_at[static_cast<std::size_t>(position_of(node))];
          stats_.orders_moved_in_folds += count_moving;
        }
        drop_node(node_idx, node, level);
        LOB_CONTRACT_CALL(contract_check_node(prev_idx));
        return;
      }
      if constexpr (collect_stats) {
        before_refusal = count_prev + count_moving > slots_per_node
                             ? refusal::too_full
                             : refusal::overflow;
      }
    } else if constexpr (collect_stats) {
      before_refusal =
          prev_idx == nil ? refusal::no_neighbour : refusal::wide;
    }
    const u32 next_idx = node.next;
    if (next_idx != nil && !is_wide(nodes_[next_idx])) {
      node_type& next_node = nodes_[next_idx];
      const u32 count_next = next_node.count;
      const u32 last_next = next_node.last_total();
      if (count_next + count_moving <= slots_per_node &&
          (has_wide_nodes ? last_next + last_moving <= max_node_total
                          : last_moving <= max_node_total - last_next)) {
        for (u32 slot = count_next; slot-- > 0;) {
          next_node.totals[slot + count_moving] =
              static_cast<total_type>(next_node.totals[slot] + last_moving);
        }
        std::copy_backward(next_node.tags, next_node.tags + count_next,
                           next_node.tags + count_next + count_moving);
        for (u32 slot = 0; slot < count_moving; ++slot) {
          next_node.totals[slot] = node.totals[slot];
          const u32 new_tag = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(next_node.free_tags)));
          next_node.free_tags &= next_node.free_tags - 1;
          next_node.tags[slot] = static_cast<u8>(new_tag);
          const row_entry entry = id_row(node_idx)[node.tags[slot]];
          id_row(next_idx)[new_tag] = entry;
          tickets_.set_location(entry.ticket,
                                pack_location(next_idx, new_tag));
        }
        next_node.count = static_cast<u8>(count_next + count_moving);
        // The orders went in at the front of the next node, so its last total
        // changed. If it is the last node, its cached copy is stale.
        if (level.tail == next_idx) {
          level.cache = pack_tail_cache(next_node.last_total(),
                                        next_node.free_tags);
        }
        if constexpr (collect_stats) {
          ++stats_.folded_after;
          ++stats_.due_folded_at[static_cast<std::size_t>(position_of(node))];
          stats_.orders_moved_in_folds += count_moving;
        }
        drop_node(node_idx, node, level);
        LOB_CONTRACT_CALL(contract_check_node(next_idx));
      } else if constexpr (collect_stats) {
        record_merge_failure(
            node, before_refusal,
            count_next + count_moving > slots_per_node ? refusal::too_full
                                                       : refusal::overflow);
      }
    } else if constexpr (collect_stats) {
      record_merge_failure(node, before_refusal,
                           next_idx == nil ? refusal::no_neighbour
                                           : refusal::wide);
    }
  }

  // A due node found no room on either side (counters only).
  void record_merge_failure(const node_type& node, refusal before_reason,
                            refusal after_reason) noexcept {
    ++stats_.failed;
    ++stats_.due_failed_at[static_cast<std::size_t>(position_of(node))];
    count_refusal(stats_.failed_before, before_reason);
    count_refusal(stats_.failed_after, after_reason);
  }

  // Trades up to `qty` lots against `book`, best price first and oldest
  // first, and stops at the first level worse than `limit_ladder` (a ladder
  // position, see book_layout). Calls fill for each resting order traded and
  // frees the ticket of each order that filled whole. Returns the quantity
  // traded.
  // clang-format off
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  // NOLINTNEXTLINE(bugprone-exception-escape): a throwing fill is fatal by design
  u32 match(u32 book, u32 qty, u32 limit_ladder, Fill&& fill) noexcept {
    // clang-format on
    LOB_INVARIANT(book < layout::book_count(instrument_count_));
    const side book_side = layout::side_of(book);
    const u32 book_base = layout::book_base(book);
    u32 remaining = qty;
    [[maybe_unused]] u32 nodes_read = 0;       // counters only
    [[maybe_unused]] u32 orders_traded = 0;    // counters only
    [[maybe_unused]] u32 levels_visited = 0;   // counters only
    [[maybe_unused]] u32 last_level = nil;     // counters only
    while (remaining != 0) {
      const u32 best_level = occ_.best_level(book);
      if (best_level == nil || (best_level - book_base) > limit_ladder) {
        break;
      }
      const u32 price = layout::ladder_index(book_side, best_level - book_base);
      level_entry& level = levels_[best_level];
      const u32 node_idx = level.head;
      node_type& node = nodes_[node_idx];
      if constexpr (collect_stats) {
        ++nodes_read;
        if (best_level != last_level) {
          ++levels_visited;
          last_level = best_level;
        }
      }
      if constexpr (has_wide_nodes) {
        if (node.wide) [[unlikely]] {
          // A wide node holds one order, so trade against it directly.
          if constexpr (collect_stats) {
            ++orders_traded;
          }
          const auto ids = id_row(node_idx);
          const u32 order_qty = node.wide_qty();
          const u32 taken = remaining < order_qty ? remaining : order_qty;
          fill(auto(ids[first_tag].ticket), auto(ids[first_tag].owner),
               auto(taken), auto(price), u32{order_qty - taken});
          level.total -= taken;
          total_lots_ -= taken;
          remaining -= taken;
          if (taken == order_qty) {
            release_filled(ids[first_tag]);
            drop_node(node_idx, node, level);
            if constexpr (collect_stats) {
              stats_.levels_emptied_by_match += static_cast<u64>(level.head == nil);
            }
          } else {
            // Stays wide even though what is left fits 16 bits.
            node.set_wide_qty(order_qty - taken);
            LOB_CONTRACT_CALL(contract_check_node(node_idx));
          }
          continue;
        }
      }
      const auto ids = id_row(node_idx);
      const u32 count = node.count;
      LOB_INVARIANT(count >= 1 && count <= slots_per_node);
      const u32 total = node.last_total();
      // The trade takes the whole node, so no search is needed: fill every
      // order, then free the node.
      if (remaining >= total) {
        u32 prev = 0;
        for (u32 slot = 0; slot < count; ++slot) {
          const u32 running_total = node.totals[slot];
          fill(auto(ids[node.tags[slot]].ticket),
               auto(ids[node.tags[slot]].owner), u32{running_total - prev},
               auto(price), u32{0});
          release_filled(ids[node.tags[slot]]);
          prev = running_total;
        }
        if constexpr (collect_stats) {
          orders_traded += count;
        }
        remaining -= total;
        level.total -= total;
        total_lots_ -= total;
        drop_node(node_idx, node, level);
        if constexpr (collect_stats) {
          stats_.levels_emptied_by_match += static_cast<u64>(level.head == nil);
        }
      } else {
        // The trade stops inside this node: whole_slots orders fill whole,
        // then the next fills in part if any quantity is left.
        const u32 whole_slots = node.count_at_or_below(remaining);
        u32 prev = 0;
        for (u32 slot = 0; slot < whole_slots; ++slot) {
          const u32 running_total = node.totals[slot];
          fill(auto(ids[node.tags[slot]].ticket),
               auto(ids[node.tags[slot]].owner), u32{running_total - prev},
               auto(price), u32{0});
          release_filled(ids[node.tags[slot]]);
          node.free_tags = static_cast<free_tags_type>(
              node.free_tags | (1U << node.tags[slot]));
          prev = running_total;
        }
        const u32 partial_qty = remaining - prev;
        if constexpr (collect_stats) {
          orders_traded += whole_slots + static_cast<u32>(partial_qty != 0);
        }
        if (partial_qty != 0) {
          const u32 leaves = (node.totals[whole_slots] - prev) - partial_qty;
          fill(auto(ids[node.tags[whole_slots]].ticket),
               auto(ids[node.tags[whole_slots]].owner), auto(partial_qty),
               auto(price), auto(leaves));
        }
        node.drop_first_k_slots(whole_slots, remaining);
        if (whole_slots != 0) {
          node.count = static_cast<u8>(count - whole_slots);
        }
        // The trade changed the numbers copied into the level's cache, so
        // refresh it if this is the last node.
        if (level.tail == node_idx) {
          level.cache = pack_tail_cache(total - remaining, node.free_tags);
        }
        level.total -= remaining;
        total_lots_ -= remaining;
        LOB_CONTRACT_CALL(contract_check_node(node_idx));
        remaining = 0;
      }
    }
    if constexpr (collect_stats) {
      if (nodes_read != 0) {
        ++stats_.matches;
        ++stats_.match_nodes_read[std::min<u32>(
            nodes_read, static_cast<u32>(stats_.match_nodes_read.size())) -
                                1];
        ++stats_.match_levels_swept[std::min<u32>(
            levels_visited,
            static_cast<u32>(stats_.match_levels_swept.size())) -
                                  1];
        stats_.orders_traded += orders_traded;
      }
    }
    return qty - remaining;
  }

  // The answer for an add or amend whose price is outside the book
  // (price >= levels_per_book): rejected, nothing traded, nothing changed.
  // Example with 128 levels: a price of 128, or 4,294,967,295, gets this.
  // A price outside the book. Nothing changed. For an amend, pass the
  // order's handle: the order is untouched and still rests, and `resting`
  // says so. For an add the default handle says nothing rests.
  [[nodiscard]] result refuse_bad_price(u32 qty,
                                        handle still_resting = handle{}) noexcept {
    if constexpr (collect_stats) {
      ++stats_.requests_rejected_bad_price;
    }
    return result{still_resting, 0, qty, true};
  }

  // The work of add() and of amend()'s re-add. `reuse` is the amended order's
  // handle, or the default handle for a plain add. If a reused order ends up
  // not resting, its ticket is freed here, so the old handle is dead.
  //
  // Forced inline. GCC inlines this into add() and amend() or not depending
  // on small changes elsewhere in the function. When it did not, every add in
  // the classic engine took about 6 ns longer (a call, and the result
  // returned through memory).
  template <class Fill>
  [[gnu::always_inline]] result add_impl(u32 instrument, side book_side,
                                         u32 price, u32 qty, owner_id owner,
                                         Fill&& fill, time_in_force tif,
                                         handle reuse) noexcept {
    LOB_INVARIANT(instrument < instrument_count_);
    LOB_INVARIANT(book_side == side::buy || book_side == side::sell);
    LOB_INVARIANT(tif == time_in_force::rest ||
                  tif == time_in_force::immediate_or_cancel);
    LOB_INVARIANT(price < levels_per_book);
    LOB_INVARIANT(qty >= 1);
    LOB_INVARIANT(tif == time_in_force::immediate_or_cancel ||
                  qty <= std::numeric_limits<u32>::max() -
                             own_level_total(instrument, book_side, price));
    const u32 own_book = layout::book_index(instrument, book_side);
    const side opp_side = opposite(book_side);
    const u32 opp_book = layout::book_index(instrument, opp_side);
    const u32 limit = layout::ladder_index(opp_side, price);
    // Does the order cross the book, so that it can trade at once? One look at
    // the occupancy bitmap answers it, and an order that does not cross never
    // enters the matching code. The best opposite level, less its book's first
    // level, is a ladder position, where 0 is the best price. `limit` is this
    // order's price on the same ladder, so any level at or below it trades,
    // whichever side this order is on. Example with 128 levels: a sell at 50
    // against bids (ladder position = 127 - price) has limit 77. A bid at 52
    // is position 75 and trades. A bid at 49 is position 78 and does not.
    const u32 best_opp = occ_.best_level(opp_book);
    u32 filled = 0;
    if (best_opp != nil && (best_opp - layout::book_base(opp_book)) <= limit) {
      // A refusal must come before the first fill, because a trade cannot be
      // undone. A trade that leaves a remainder has emptied a node, so only a
      // ticket can be missing. A new resting order is refused for that only
      // if no ticket can be handed out now (a full table is not enough: the
      // trade frees tickets) and the first order to be filled, whose ticket
      // the trade frees first, cannot supply one either.
      // While a never-used ticket remains there is nothing to check, and that
      // test is one compare. The full check is kept out of line so that it
      // adds no code to this function: inlined here, it made every add in
      // the classic engine about 6 ns slower.
      if (tif == time_in_force::rest && reuse == handle{} &&
          !tickets_.has_fresh() && refuse_for_ticket(best_opp, qty))
          [[unlikely]] {
        if constexpr (collect_stats) {
          ++stats_.requests_rejected_no_ticket;
        }
        return result{handle{}, 0, qty, true};
      }
      filled = match(opp_book, qty, limit, fill);
    }
    const u32 remaining = qty - filled;
    handle resting{};
    bool rejected = false;
    if (remaining != 0 && tif == time_in_force::rest) {
      const u32 own_ladder = layout::ladder_index(book_side, price);
      const rest_outcome out = rest_order(
          layout::level_index(own_book, own_ladder), remaining, owner, reuse);
      // After a fill, resting the remainder cannot fail: the trade freed a
      // node, and a ticket was checked above (or the order's own is reused).
      LOB_INVARIANT(out.ok || filled == 0);
      if (out.ok) {
        resting = out.order_handle;
      } else {
        rejected = true;
        // The amended order no longer rests, so its old handle must die.
        if (reuse != handle{}) {
          tickets_.release(ticket_table_type::ticket_of(reuse));
        }
      }
    } else if (reuse != handle{}) {
      // Filled in full, or immediate_or_cancel: the old handle must die.
      tickets_.release(ticket_table_type::ticket_of(reuse));
    }
    return result{resting, filled, remaining, rejected};
  }

  // ------------------------------------------------------------ contracts
  // What the contracts of the public operations measure. Used only inside
  // LOB_CAPTURE, LOB_PRE and LOB_CONTRACT_CALL, so a release build never
  // instantiates them. Every one reads a handful of counters or one level;
  // none walks a book. The postconditions themselves are written once for
  // both engines in lob/common/book_contracts.hpp.

  // The level an add at this price would rest at, or nil if the price is
  // outside the book (the add is refused and touches no level).
  [[nodiscard]] u32 contract_add_level(u32 instrument, side book_side,
                                       u32 price) const noexcept {
    return price >= levels_per_book
               ? nil
               : own_level_index(instrument, book_side, price);
  }
  // Lots in the book, live orders, and the total of one level (nil: none).
  [[nodiscard]] detail::book_state contract_state(
      u32 level_index) const noexcept {
    return detail::book_state{
        total_lots_, tickets_.live_count(),
        level_index == nil ? u64{0} : u64{levels_[level_index].total}};
  }
  // The order a handle names, found before an operation acts on it.
  [[nodiscard]] detail::order_info contract_order(
      handle order_handle) const noexcept {
    if (!tickets_.is_live(order_handle)) {
      return detail::order_info{false, 0, nil, 0, 0, 0};
    }
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    const auto [node_idx, tag] = resolve(ticket);
    const node_type& node = nodes_[node_idx];
    u32 qty = 0;
    if constexpr (has_wide_nodes) {
      qty = node.wide ? node.wide_qty()
                      : node.slot_qty(node.find_tag_slot(tag));
    } else {
      qty = node.slot_qty(node.find_tag_slot(tag));
    }
    return detail::order_info{
        true, qty, node.level, layout::instrument_of(layout::book_of(node.level)),
        tickets_.arrival_of(ticket), tickets_.records().owners[ticket]};
  }
  // Will this amend take the order out and put it back (so that it goes to the
  // back of the queue, and may trade)? Not if the handle is stale, the price
  // is outside the book, or the price stays and the size stays or shrinks
  // (reduced in place, or left alone).
  [[nodiscard]] bool contract_readds(const detail::order_info& order,
                                     u32 new_price,
                                     u32 new_qty) const noexcept {
    if (!order.live || new_price >= levels_per_book) {
      return false;
    }
    const u32 book = layout::book_of(order.level_index);
    const u32 current_price = layout::ladder_index(
        layout::side_of(book), layout::ladder_of(order.level_index));
    return !(new_price == current_price && new_qty <= order.qty);
  }
  // amend()'s precondition on the level total (see amend() "Requires").
  [[nodiscard]] bool contract_amend_fits(const detail::order_info& order,
                                         u32 new_price,
                                         u32 new_qty) const noexcept {
    if (!contract_readds(order, new_price, new_qty)) {
      return true;  // reduced or left as it is: nothing is added again
    }
    const u32 book = layout::book_of(order.level_index);
    const side book_side = layout::side_of(book);
    const u32 target =
        layout::level_index(book, layout::ladder_index(book_side, new_price));
    const u64 others = levels_[target].total -
                       (target == order.level_index ? u64{order.qty} : u64{0});
    return new_qty <= std::numeric_limits<u32>::max() - others;
  }
  // Is the amend's new price the order's own level (a price inside the book)?
  [[nodiscard]] bool contract_same_level(const detail::order_info& order,
                                         u32 new_price) const noexcept {
    if (!order.live || new_price >= levels_per_book) {
      return false;
    }
    const u32 book = layout::book_of(order.level_index);
    return layout::level_index(
               book, layout::ladder_index(layout::side_of(book), new_price)) ==
           order.level_index;
  }
  // The invariants of one instrument's two books, between operations: each
  // book's remembered best level is what the bitmap says and has an order;
  // and the best buy is below the best sell (the book never stays crossed).
  [[nodiscard]] bool contract_book_ok(u32 instrument) const noexcept {
    u32 best[2] = {nil, nil};
    for (const side book_side : {side::buy, side::sell}) {
      const u32 book = layout::book_index(instrument, book_side);
      const u32 remembered = occ_.best_level(book);
      if (remembered != occ_.recomputed_best(book)) {
        return false;
      }
      if (remembered != nil && levels_[remembered].head == nil) {
        return false;
      }
      best[static_cast<u32>(book_side)] = remembered;
    }
    if (best[0] == nil || best[1] == nil) {
      return true;
    }
    return layout::ladder_index(side::buy, layout::ladder_of(best[0])) <
           layout::ladder_index(side::sell, layout::ladder_of(best[1]));
  }
  // Every order a fill emptied (the first few are remembered) is gone from the
  // ticket table. The one exception: an add's own remainder may take the
  // ticket that was just freed (tickets are reused most recent first).
  [[nodiscard]] bool contract_emptied_free(const detail::fill_tally& tally,
                                           handle resting) const noexcept {
    const u32 checked = tally.emptied < detail::fill_tally::remembered
                            ? tally.emptied
                            : static_cast<u32>(detail::fill_tally::remembered);
    for (u32 index = 0; index < checked; ++index) {
      const u32 ticket = tally.emptied_tickets[index];
      const bool taken_again =
          resting != handle{} && ticket_table_type::ticket_of(resting) == ticket;
      if (!tickets_.is_free(ticket) && !taken_again) {
        return false;
      }
    }
    return true;
  }
  // One node's own invariants, between operations, for the node an operation
  // just changed. They read the node, its level entry and its two neighbours
  // (with their id rows, for the queue order), so the cost is up to three
  // nodes and their rows. A level's total is checked against the node only
  // when the node is the level's only one.
  //  - Rule 12, totals: strictly increasing over the first `count` slots.
  //  - Rule 13, tags: those in use are all different, and free_tags is exactly
  //    the rest. A wide node holds one order with tag 0 and has no free tags
  //    at all, so that nothing is ever added behind it.
  //  - Rule 14, the tail cache: if this is its level's last node, the level's
  //    copy equals the node's last total and free tags. For a wide last node
  //    only the free-tags half is specified (0, so nothing fits behind it):
  //    the total half is 0 when the node was added last, and the low 16 bits
  //    of its size when it became last by the node AFTER it leaving; that
  //    copy can go stale when the wide order is later part filled or reduced.
  //  - Rule 15, the back-pointers: every slot's ticket is live and its
  //    location entry names this node and that slot's tag. The ticket
  //    locations must be written before the node is checked (rest_order and
  //    both merge folds do).
  //  Rule 16 is not a node check: cancel_unchecked() runs
  //  contract_check_cancelled() right after the removal (see there).
  // Example, a node of orders 5, 3, 10 with tags 2, 7, 5 as the last node of
  // its level: totals 5, 8, 18 increase; free tags are all but 2, 5, 7; and
  // the level's cache says last total 18 and those free tags.
  void contract_check_node(u32 node_idx) const noexcept {
    const node_type& node = nodes_[node_idx];
    const level_entry& level = levels_[node.level];
    LOB_INVARIANT(node.count >= 1 && node.count <= slots_per_node);
    const bool wide = is_wide(node);
    // Rule 11: a level that holds orders is marked occupied, and a level of
    // one node totals what that node holds.
    LOB_INVARIANT(occ_.is_set(node.level) &&
                  "a level that holds orders is marked occupied");
    LOB_INVARIANT((node.prev != nil || node.next != nil ||
                   level.total == contract_node_lots(node)) &&
                  "a level of one node totals what that node holds");
    if constexpr (has_wide_nodes) {
      LOB_INVARIANT(!wide || (node.count == 1 && node.tags[0] == first_tag &&
                              node.free_tags == 0 && node.wide_qty() >= 1));
    }
    LOB_INVARIANT((wide || node.totals_strictly_increase()) &&
                  "running totals strictly increase over the first count slots");
    LOB_INVARIANT((wide || node.tags_match_free_tags()) &&
                  "tags in use are distinct and free_tags is exactly the rest");
    const bool cache_agrees =
        wide ? unpack_tail_free_tags(level.cache) == 0
             : level.cache ==
                   pack_tail_cache(node.last_total(), node.free_tags);
    // Rule 9, the queue itself: arrival numbers strictly increase over this
    // node's slots, are above the previous node's last and below the next
    // node's first. Example: node one holds arrivals 4, 7 and node two holds 9,
    // 12: 4 < 7 < 9 < 12. A node holding 9, 7 or one that starts below the
    // previous node's last (7) has orders out of arrival order. Wide nodes
    // hold one order, so their one slot is the first and last.
    bool queue_in_order = true;
    u64 previous_arrival =
        node.prev == nil
            ? u64{0}
            : contract_arrival_at(node.prev, nodes_[node.prev].count - 1U);
    for (u32 slot = 0; slot < node.count; ++slot) {
      const u64 arrival = contract_arrival_at(node_idx, slot);
      queue_in_order = queue_in_order && arrival > previous_arrival;
      previous_arrival = arrival;
    }
    queue_in_order =
        queue_in_order &&
        (node.next == nil || contract_arrival_at(node.next, 0) > previous_arrival);
    LOB_INVARIANT(queue_in_order &&
                  "oldest first: orders sit in a level in the order they arrived");
    // Rule 15, the back-pointers: every slot holds a ticket that is live and
    // whose own location entry names this node and this slot's tag.
    // Example: slot 2 of node 9 has tag 5 and holds ticket 41. Ticket 41 must
    // be live, and its location must say (node 9, tag 5). A ticket that was
    // freed, or that says (node 9, tag 6), means the node and the ticket
    // table disagree about who sits there.
    bool slots_backed = true;
    for (u32 slot = 0; slot < node.count; ++slot) {
      slots_backed = slots_backed && contract_slot_is_backed(node_idx, slot);
    }
    LOB_INVARIANT(slots_backed &&
                  "every slot holds a live ticket whose location points back "
                  "to that node and tag");
    LOB_INVARIANT((level.tail != node_idx || cache_agrees) &&
                  "the level's tail cache equals its last node's last total "
                  "and free tags");
  }
  // Rule 15 for one slot: its ticket was issued, is live, and its location is
  // (node, tag). (The issued test comes first: a corrupt id row could name a
  // ticket past the table, and its location must not be read.)
  [[nodiscard]] bool contract_slot_is_backed(u32 node_idx,
                                             u32 slot) const noexcept {
    const u32 tag = nodes_[node_idx].tags[slot];
    const u32 ticket = id_entry(node_idx, tag).ticket;
    return static_cast<std::size_t>(ticket) < tickets_.issued() &&
           !tickets_.is_free(ticket) &&
           tickets_.location(ticket) == pack_location(node_idx, tag);
  }
  // Rule 16, right after a cancel has taken an order out of its node and
  // before its ticket is released. `named_location` is where the ticket table
  // said the named order sat before the removal. If that node still exists,
  // the named order's tag must now be free and in no slot: the order that left
  // is the one that was named. Example: A (tag 3) and B (tag 4), both 2 lots,
  // sit side by side; cancelling A must leave tag 3 free and tag 4 in use.
  // Taking B's lots out instead leaves everything else, even the lot counts,
  // looking right, but tag 3 is still in use. A node of count 0 was freed
  // because the named order was its only one, so nothing is left to confuse.
  void contract_check_cancelled(u32 named_location) const noexcept {
    const node_type& node = nodes_[unpack_node(named_location)];
    if (node.count == 0) {
      return;
    }
    const u32 tag = unpack_tag(named_location);
    bool tag_gone = ((static_cast<u32>(node.free_tags) >> tag) & 1U) != 0;
    for (u32 slot = 0; slot < node.count; ++slot) {
      tag_gone = tag_gone && node.tags[slot] != tag;
    }
    LOB_INVARIANT(tag_gone &&
                  "a cancel removes the order it was asked to: its tag is "
                  "free and in no slot");
  }
  // The arrival number of the order in a slot of a node.
  [[nodiscard]] u64 contract_arrival_at(u32 node_idx, u32 slot) const noexcept {
    return tickets_.arrival_of(
        id_entry(node_idx, nodes_[node_idx].tags[slot]).ticket);
  }
  // The lots a node holds: a wide node's one order, or its last running total.
  [[nodiscard]] static u32 contract_node_lots(const node_type& node) noexcept {
    if constexpr (has_wide_nodes) {
      return node.wide ? node.wide_qty() : node.last_total();
    } else {
      return node.last_total();
    }
  }
  // The same checks on a level's last node, if it has one; a level with none
  // has no orders, so its total is 0 and it is not marked occupied (rule 11).
  void contract_check_tail(const level_entry& level,
                           u32 level_index) const noexcept {
    if (level.tail != nil) {
      contract_check_node(level.tail);
    } else {
      LOB_INVARIANT(level.head == nil && level.total == 0 &&
                    !occ_.is_set(level_index) &&
                    "a level with no orders has a total of 0 and is not marked occupied");
    }
  }
  // The ticket of the oldest order at a level: the first order of its first
  // node (a wide node's one order).
  [[nodiscard]] u32 contract_oldest_ticket(u32 level_index) const noexcept {
    const u32 node_idx = levels_[level_index].head;
    const node_type& node = nodes_[node_idx];
    const u32 tag = is_wide(node) ? first_tag : node.tags[0];
    return id_entry(node_idx, tag).ticket;
  }
  // What an aggressing order may do, found before it runs (an add, or the
  // re-add of an amend): see detail::aggressor_facts.
  [[nodiscard]] detail::aggressor_facts contract_aggressor(
      u32 instrument, side aggressor_side, u32 price) const noexcept {
    return detail::aggressor_facts_for<levels_per_book>(
        occ_, tickets_.records(), instrument, aggressor_side, price,
        [this](u32 level_index) { return contract_oldest_ticket(level_index); });
  }
  // The same for an amend: nothing may trade unless the order is put back.
  [[nodiscard]] detail::aggressor_facts contract_amend_aggressor(
      const detail::order_info& order, u32 new_price,
      u32 new_qty) const noexcept {
    if (!contract_readds(order, new_price, new_qty)) {
      return detail::aggressor_facts{};
    }
    return contract_aggressor(
        order.instrument, layout::side_of(layout::book_of(order.level_index)),
        new_price);
  }
#ifndef NDEBUG  // the postcondition checks exist only when contracts are on
  // Rule 10. Does the resting order sit at the level that was asked for, with
  // the owner and size that were asked for? The level, owner and size are read
  // from the engine's own storage, and the debug record (which is written from
  // what the engine did) must agree with them and with the request.
  [[nodiscard]] bool contract_rests_as_asked(handle resting, u32 level_index,
                                             owner_id owner,
                                             u32 qty) const noexcept {
    const u32 ticket = ticket_table_type::ticket_of(resting);
    const detail::order_info actual = contract_order(resting);
    const detail::order_record_view record = tickets_.records();
    return actual.live && actual.level_index == level_index && actual.qty == qty &&
           contract_owner(ticket) == owner &&
           record.ladders[ticket] == layout::ladder_of(level_index) &&
           record.owners[ticket] == owner && record.quantities[ticket] == qty;
  }
  // Read the owner from the live ticket's node and tag.
  [[nodiscard]] owner_id contract_owner(u32 ticket) const noexcept {
    const auto [node_idx, tag] = resolve(ticket);
    return id_entry(node_idx, tag).owner;
  }
  void contract_check_add(u32 level_before, const detail::book_state& before,
                          u32 qty, time_in_force tif, const result& outcome,
                          const detail::fill_tally& tally, u32 instrument,
                          side book_side, owner_id owner) const noexcept {
    // Rule 10: compare what rests with what was asked for.
    if (outcome.resting != handle{}) {
      LOB_POST(contract_rests_as_asked(outcome.resting, level_before, owner,
                                       outcome.remaining) &&
               "rests as asked: the order is at the price, for the owner and "
               "with the size that was asked for");
    }
    const bool resting_is_live =
        outcome.resting != handle{} && tickets_.is_live(outcome.resting);
    detail::check_add(
        before, contract_state(level_before), qty, tif, outcome, tally,
        resting_is_live, contract_emptied_free(tally, outcome.resting),
        detail::settled_facts_for(
            occ_, tickets_, instrument, book_side, outcome.resting, false,
            [this](u32 level_index) { return contract_oldest_ticket(level_index); }));
    LOB_INVARIANT(contract_book_ok(instrument));
  }
  void contract_check_cancel(const detail::book_state& before,
                             const detail::order_info& order, bool cancelled,
                             handle order_handle) const noexcept {
    detail::check_cancel(before, contract_state(order.level_index), order,
                         cancelled, tickets_.is_live(order_handle));
    if (order.live) {
      LOB_INVARIANT(contract_book_ok(order.instrument));
    }
  }
  void contract_check_amend(const detail::book_state& before,
                            const detail::order_info& order,
                            handle order_handle, u32 new_price, u32 new_qty,
                            const result& outcome,
                            const detail::fill_tally& tally) const noexcept {
    const bool readded = contract_readds(order, new_price, new_qty);
    detail::check_amend(
        before, contract_state(order.level_index), order, order_handle, new_qty,
        outcome, tally, tickets_.is_live(order_handle),
        contract_emptied_free(tally, handle{}),
        contract_same_level(order, new_price),
        order.live ? detail::settled_facts_for(
                         occ_, tickets_, order.instrument,
                         layout::side_of(layout::book_of(order.level_index)),
                         outcome.resting, readded,
                         [this](u32 level_index) {
                           return contract_oldest_ticket(level_index);
                         })
                   : detail::settled_facts{});
    // An order reduced in place holds its new size from now on.
    if (order.live && !outcome.rejected && outcome.resting == order_handle &&
        !readded) {
      tickets_.note_quantity(ticket_table_type::ticket_of(order_handle),
                             new_qty);
    }
    // Rule 10, for an order put back: the price asked for, the owner it had.
    if (readded && !outcome.rejected && outcome.resting != handle{}) {
      const u32 own_book = layout::book_of(order.level_index);
      LOB_POST(contract_rests_as_asked(
                   outcome.resting,
                   layout::level_index(
                       own_book, layout::ladder_index(layout::side_of(own_book),
                                                      new_price)),
                   order.owner, outcome.remaining) &&
               "rests as asked: the amended order is at the price asked for, "
               "for the same owner, with what was left");
    }
    if (order.live) {
      LOB_INVARIANT(contract_book_ok(order.instrument));
    }
  }
#endif  // NDEBUG

  // The tables, all in one block, in this order: the small hot ones first, the
  // big pools last. tables_ comes before them, so it outlives them.
  detail::table_block tables_;
  detail::occupancy<levels_per_book> occ_;
  std::pmr::vector<level_entry> levels_;  // every level of every book
  ticket_table_type tickets_;
  std::pmr::vector<node_type> nodes_;  // the pool of nodes
  std::pmr::vector<row_entry> id_rows_;  // one entry per tag, node by node
  u32 free_head_ = nil;  // the most recently freed node (chained by next)
  std::size_t free_count_ = 0;  // how many nodes are on that chain
  std::size_t fresh_ = 0;  // nodes taken from the never-used part so far
  u32 instrument_count_;
  u64 total_lots_ = 0;  // lots resting across all books
  // The waiting list for tidy-ups: merge_delay places, each holding a node
  // number or nil (empty). A cancel that trips a trigger writes its node into
  // the place at (cancels so far) mod merge_delay. The tidy-up reads that
  // same place merge_delay cancels later, when the neighbours it asked the
  // CPU to load have arrived, and empties it. The list's length is a power
  // of two, so wrapping round is a mask.
  std::array<u32, ring_size> pend_{};
  // How many cancels there have been. It counts cancels, not requests: it
  // goes up once per cancel (an amend's cancel and re-add counts; an
  // in-place amend does not).
  u32 pend_cursor_ = 0;
  // Last, and empty when the counters are off, so the engine is the same
  // size and layout as one without the feature. Written only when
  // Policy::collect_stats is true.
  [[no_unique_address]] std::conditional_t<collect_stats, rt_stats,
                                           rt_no_stats>
      stats_{};
};

// The two widths by name. rt_engine is the one class; these are the same class
// with the matching default policy, so lob::rt16_engine<> is the 16-bit engine
// (the primary one) and lob::rt32_engine<> the 32-bit one (8 orders per node,
// no wide nodes), an experiment for markets whose order sizes pass 65,535 lots;
// docs/next-steps.md, "rt32".
template <rt_policy Policy = rt16_default_policy>
  requires(Policy::total_bits == 16)
using rt16_engine = rt_engine<Policy>;

template <rt_policy Policy = rt32_default_policy>
  requires(Policy::total_bits == 32)
using rt32_engine = rt_engine<Policy>;

}  // namespace lob
