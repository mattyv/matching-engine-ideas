// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/classic/engine.hpp -- classic_engine: the baseline order book. It is the
// textbook layout (a ladder of price levels, and at each price a linked list
// of orders) given exactly the same contract as rt_engine, so that
// comparing the two measures the layout and nothing else.
//
// How orders are stored. An order is one 32-byte record, {next, prev, qty,
// level, ticket, owner}, in one pool, so a fill reads one cache line per
// order. Each price level is a doubly linked list of these records. Each side
// of each instrument has its own ladder of levels.
//
// The same contract. Handles are (generation << 32 | ticket), as in
// rt_engine. The ticket table maps a ticket to where the order sits in the
// pool, plus the ticket's generation (8 bytes). A cancel or amend with a
// handle that names no live order is refused (stale). Free orders and free
// tickets are chained through the pool and the ticket table. Both hand out
// the most recently freed entry first, then never-used ones, and tickets get
// the same generation raising and retirement as rt_engine's. So the two
// engines return identical handle values and results on identical input,
// stale refusals included, as long as neither runs out of room. When one does
// they can differ, because rt_engine's pool is counted in nodes: an amend to
// an empty price needs a new node there, and is refused (and the order lost)
// if none is free, while here it reuses the order's own slot.
//
// Running out of room. An order that finds no free pool entry or ticket is
// not rested. It gets result::rejected, with no fills and nothing changed. A
// trade cannot be undone afterwards, so before a marketable order trades, the
// engine checks that its remainder will find a ticket (see add()). It needs no
// check for a pool entry: a remainder exists only if the trade freed one.
//
// What differs from rt_engine, by design.
//  - No node packing: each order has its own 32 bytes, so filling one reads
//    one cache line.
//  - No tail cache and no tidy-up merging. Adding to a list needs the level's
//    last order, which process() loads ahead of time.
//  - The pool is counted in orders (node_capacity), where rt_engine counts
//    64-byte nodes.
// The occupancy bitmap, the crossing check, the shape of the matching loop,
// the amend and cancel rules, and process()'s look-ahead are the same as
// rt_engine's. One thread only. Each public operation states what it
// requires and ensures as contracts (lob/common/contract.hpp), checked in
// builds without -DNDEBUG; the rest of the checks are LOB_INVARIANT.
#pragma once

#include <immintrin.h>

#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <ranges>
#include <type_traits>
#include <vector>

#include "lob/common/book_contracts.hpp"
#include "lob/common/contract.hpp"
#include "lob/common/price_ladder.hpp"
#include "lob/common/request.hpp"
#include "lob/common/ticket_table.hpp"

namespace lob {

// What a policy struct must provide, and the limits on its numbers. For
// example lookahead_table must exceed lookahead_node.
template <class Policy>
concept classic_policy =
    requires {
      { Policy::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { Policy::node_capacity } -> std::convertible_to<std::size_t>;
      { Policy::max_live_orders } -> std::convertible_to<std::size_t>;
      { Policy::generation_bits } -> std::convertible_to<std::uint32_t>;
    } &&
    // The engine stores these four as 32-bit numbers, so a larger value (a
    // 64-bit look-ahead of 2^32 + 4 would become 4) or a negative one is
    // refused here instead of being silently changed.
    detail::policy_value_fits<std::uint32_t>(Policy::levels_per_book) &&
    detail::policy_value_fits<std::uint32_t>(Policy::lookahead_table) &&
    detail::policy_value_fits<std::uint32_t>(Policy::lookahead_node) &&
    detail::policy_value_fits<std::uint32_t>(Policy::generation_bits) &&
    Policy::levels_per_book > 0 && Policy::lookahead_node > 0 &&
    Policy::lookahead_table > Policy::lookahead_node &&
    Policy::node_capacity > 0 &&
    Policy::node_capacity <= max_tickets &&
    Policy::max_live_orders > 0 &&
    Policy::max_live_orders <= max_tickets &&
    Policy::generation_bits >= 1 &&
    Policy::generation_bits <= max_generation_bits;

// The engine's settings. They are fixed at compile time, because nobody
// changes them at startup and constants let the compiler fold arithmetic.
struct classic_default_policy {
  // Price levels in each book. A price is a whole number from 0 up to
  // levels_per_book - 1; a price at or above it is refused (result::rejected).
  static constexpr std::uint32_t levels_per_book = 128;
  // How far ahead of the request being applied process() looks, counted in
  // requests. It asks the CPU to load a request's table entry
  // lookahead_table requests early. It reads that entry lookahead_node
  // requests early, to find the order to load. The entry must have arrived by
  // then, so lookahead_table must be larger than lookahead_node.
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;
  // The size of the pools: node_capacity is the number of orders in the pool
  // (32 bytes each), and max_live_orders is the number of tickets (8 bytes
  // each).
  static constexpr std::size_t node_capacity = std::size_t{1} << 22;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 22;
  // How many bits of a ticket's generation count. A ticket that has used
  // every generation is retired for good, not wrapped round.
  static constexpr std::uint32_t generation_bits = 32;
};
static_assert(classic_policy<classic_default_policy>);

// The baseline order book. The file's header comment says how orders are
// stored. Its public functions mean the same as rt_engine's. The memory
// resource given to the constructor must outlive the engine. An engine cannot
// be moved or copied.
template <classic_policy Policy = classic_default_policy>
class classic_engine {
 private:
  using u8 = std::uint8_t;
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;

 public:
  using policy = Policy;

  static constexpr u32 levels_per_book = Policy::levels_per_book;
  static constexpr u32 lookahead_table = Policy::lookahead_table;
  static constexpr u32 lookahead_node = Policy::lookahead_node;
  static constexpr std::size_t node_capacity = Policy::node_capacity;
  static constexpr std::size_t max_live_orders = Policy::max_live_orders;
  static constexpr u32 generation_bits = Policy::generation_bits;
  using side = lob::side;
  using time_in_force = lob::time_in_force;

  using handle = lob::handle;
  using result = lob::result;

  // Requires: 0 < instrument_count <= (2^32 - 1) / 2 / levels_per_book, so
  //   that every level has a u32 index below 2^32 - 1, the value that means
  //   "none".
  // Ensures: every book is empty and every order slot is free.
  // On refusal: there is none; a caller that breaks the first line has a bug.
  //
  // instrument_count: how many instruments to serve, each with a buy book and
  // a sell book. The pool sizes come from the policy. `memory` supplies every
  // table the engine matches with (best prices, bitmap, levels, tickets and
  // orders) as one allocation, made here; the default asks for huge pages.
  explicit classic_engine(
      u32 instrument_count,
      std::pmr::memory_resource& memory = huge_page_resource())
      : tables_(total_table_bytes(instrument_count), memory),
        occ_(layout::book_count(instrument_count), tables_),
        levels_(level_count(instrument_count), &tables_),
        tickets_(tables_),
        orders_(node_capacity, &tables_),
        instrument_count_(instrument_count) {
    LOB_PRE(instrument_count > 0);
    LOB_PRE(instrument_count <=
            std::numeric_limits<u32>::max() / layout::books_per_instrument /
                levels_per_book);
    LOB_POST(tables_.full() && "every table is in the engine's one block");
    LOB_POST(total_lots_ == 0 && free_nodes() == node_capacity);
  }

  // Not copyable or movable: the engine's counters and free lists point into
  // its own pools, so a copy or move would leave them pointing at the wrong
  // memory.
  classic_engine(const classic_engine&) = delete;
  classic_engine& operator=(const classic_engine&) = delete;
  classic_engine(classic_engine&&) = delete;
  classic_engine& operator=(classic_engine&&) = delete;
  ~classic_engine() = default;

  // Adds an order. It trades against the opposite side as far as `price`
  // allows, best price first and oldest first at each price. Then it rests
  // whatever is left at `price`, unless tif is immediate_or_cancel, in which
  // case the rest is dropped.
  //
  // The fill callback. fill(ticket, owner, quantity, resting_price, leaves)
  // is called once for each resting order traded. `ticket` is the low half of
  // that order's handle, as in rt_engine, so both engines report fills the
  // same way. `leaves` is what remains of that order: 0 means it is gone and
  // its handle is dead. fill cannot change the book through its arguments, and
  // must not call back into the engine. If it throws, std::terminate runs.
  //
  // When there is no room. An order that should rest but finds no order slot
  // or no ticket gets result::rejected, not an assert, with no fills and
  // nothing changed. A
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
    if (price >= levels_per_book) [[unlikely]] {
      return result{handle{}, 0, qty, true};  // outside the book: refused
    }
    return add_impl(instrument, book_side, price, qty, owner, fill, tif,
                    handle{});
  }

 public:
  // Requires: nothing of the handle: any 64-bit value is safe (safe is not
  //   authorised; that is the gateway's job). One thread.
  // Ensures: true exactly when the handle named a live order; then that
  //   order's lots left its level and the book, the live count fell by one
  //   and the handle is dead. false: nothing changed. Either way the
  //   instrument's best buy stays below its best sell and the remembered best
  //   prices match the bitmap.
  // On refusal: false, for a handle that names no live order.
  //
  // Cancels the live resting order the handle names, a handle from add() or
  // amend(). Returns true if it cancelled the order. Returns false, having
  // changed nothing, if the handle names no live order. Any 64-bit value may
  // be passed.
  bool cancel(handle order_handle) noexcept {
    LOB_CAPTURE(order, contract_order(order_handle));
    LOB_CAPTURE(before, contract_state(order.level_index));
    LOB_CAPTURE(slot, order.live ? tickets_.location(ticket_table_type::ticket_of(
                                       order_handle))
                                 : nil);
    const bool cancelled = cancel_unchecked(order_handle);
    LOB_CONTRACT_CALL(
        contract_check_cancel(before, order, cancelled, order_handle, slot));
    return cancelled;
  }

 private:
  [[gnu::always_inline]] bool cancel_unchecked(handle order_handle) noexcept {
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      return false;
    }
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    unlink_order(tickets_.location(ticket));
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
  //   (resting is its handle), or done: the order rests under the same handle with new_qty less
  //   what it traded, or it traded in full and its handle is dead. The lots
  //   in the book, the live orders and the order's old level change by exactly
  //   that, the fills add up to `filled`, and the instrument's best buy stays
  //   below its best sell with its remembered best prices matching the bitmap.
  // On refusal: result::stale for a handle that names no live order; and
  //   result::rejected for a price at or above levels_per_book (the order
  //   stays live). A re-add always finds room: the order's own slot and
  //   ticket are free for it.
  //
  // Changes the price or size of the resting order the handle names.
  // Instrument and side come from the resting order.
  //
  // Keeping its place. Same price and a smaller size: the order is reduced in
  // place and keeps its place in the queue. Same price and same size changes
  // nothing. Any other change loses the place: the order is cancelled and
  // added again at the back of the queue at the new price, and that re-add
  // may trade.
  //
  // A price outside the book is refused with result::rejected before
  // anything changes: the order keeps its place, and result::resting is its
  // handle, which is still live.
  //
  // The handle. It stays the same while the order rests. If the re-add fills
  // in full, the handle is dead afterwards.
  //
  // A handle that names no live order gives result::stale and changes
  // nothing.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result amend(handle order_handle, u32 new_price, u32 new_qty,
               Fill&& fill) noexcept {
    LOB_PRE(new_qty >= 1);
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
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      return result{handle{}, 0, 0, false, true};
    }
    // A price outside the book is refused before anything is touched, so the
    // order keeps its place and its handle.
    if (new_price >= levels_per_book) [[unlikely]] {
      return result{order_handle, 0, new_qty, true};  // still resting
    }
    const u32 idx =
        tickets_.location(ticket_table_type::ticket_of(order_handle));
    order_type& order = orders_[idx];
    const u32 book = layout::book_of(order.level);
    const u32 instrument = layout::instrument_of(book);
    const side book_side = layout::side_of(book);
    const u32 ladder = layout::ladder_of(order.level);
    const u32 current_price = layout::ladder_index(book_side, ladder);

    const u32 current_qty = order.qty;
    if (new_price == current_price) {
      if (new_qty == current_qty) {
        return result{order_handle, 0, new_qty};
      }
      if (new_qty < current_qty) {
        const u32 diff = current_qty - new_qty;
        levels_[order.level].total -= diff;
        total_lots_ -= diff;
        order.qty = new_qty;
        return result{order_handle, 0, new_qty};
      }
    }
    const owner_id owner = order.owner;
    unlink_order(idx);
    return add_impl(instrument, book_side, new_price, new_qty, owner, fill,
                    time_in_force::rest, order_handle);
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
  // On refusal: as each operation (a price outside the book, no order slot, no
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
    //  - By handle (cancel, amend): the ticket-table entry, then the order.
    //  - By price (add, or an amend's re-add): the level's entry, then its
    //    last order.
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
    // now, so read it to find the order, and start loading that order.
    const auto node_ahead = [&](std::size_t req_index) noexcept {
      const request& req = first[static_cast<std::ptrdiff_t>(req_index)];
      const u32 idx =
          tickets_.location_unchecked(tickets_.ticket_to_preload(req.handle));
      // A dead ticket's entry holds a link, not a location, so this address
      // may lie outside the pool. It is built as a plain number and never
      // dereferenced.
      _mm_prefetch(reinterpret_cast<const char*>(
                       reinterpret_cast<std::uintptr_t>(orders_.data()) +
                       (static_cast<std::size_t>(idx) * sizeof(order_type))),
                   _MM_HINT_T0);
      // By price: the level entry was requested lookahead_table -
      // lookahead_node requests ago, so it has arrived. A level with no
      // orders has no last order; order 0 stands in.
      const u32 tail = levels_[level_ahead(req)].tail;
      // Written as arithmetic, which leaves the compiler nothing to turn
      // into a jump: nil is all ones, so adding 1 to it wraps to 0, and any
      // other value gets 0 added. GCC 16.2 turned the same test, written
      // "tail != nil ? tail : 0U", into a jump in some builds of rt16. The
      // jump waits on the level entry asked for only a few requests ago,
      // and whether a level is empty is close to random, so it was
      // mispredicted about once every two requests: 4 ns per message on
      // the ES replay. A jump forced here costs this engine the same.
      static_assert(nil == std::numeric_limits<u32>::max());
      const u32 tail_order = tail + static_cast<u32>(tail == nil);
      _mm_prefetch(reinterpret_cast<const char*>(
                       reinterpret_cast<std::uintptr_t>(orders_.data()) +
                       (static_cast<std::size_t>(tail_order) *
                        sizeof(order_type))),
                   _MM_HINT_T0);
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
  // How many orders have ever been taken from the never-used part of the
  // pool.
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  // Orders an add could still take: never used, plus freed ones.
  [[nodiscard]] std::size_t free_nodes() const noexcept {
    return (node_capacity - fresh_) + free_count_;
  }
  // Bytes of orders ever used, plus the whole ticket table. It counts what
  // was used, not what is in use now, because the pools are allocated and
  // zeroed up front. It leaves out the level table and the occupancy bitmap.
  [[nodiscard]] std::size_t high_water_bytes() const noexcept {
    return (fresh_ * sizeof(order_type)) + tickets_.bytes();
  }

 private:
  using layout = detail::book_layout<levels_per_book>;
  using ticket_table_type =
      detail::ticket_table<max_live_orders, generation_bits>;
  static constexpr u32 nil = std::numeric_limits<u32>::max();

  // One order: 32 bytes, aligned to 32, so it never straddles a cache line
  // and a fill reads one line. `level` is the level it rests in; next and prev
  // link it to its neighbours there. With a u32 owner, 8 bytes are spare.
  static constexpr std::size_t order_bytes = 32;
  // A level: 16 bytes aligned to 16.
  static constexpr std::size_t level_bytes = 16;
  struct alignas(order_bytes) order_type {
    u32 next, prev, qty, level;
    u32 ticket;
    owner_id owner;
  };

  static_assert(sizeof(order_type) == order_bytes &&
                    alignof(order_type) == order_bytes,
                "classic_engine: order must be exactly 32 bytes");

  // One price level: its first and last order, and the lots resting there.
  // 16 bytes aligned to 16 (as rt_engine's level entry), so a level never
  // straddles a cache line.
  struct alignas(level_bytes) level_entry {
    u32 head = nil, tail = nil, total = 0;
  };
  static_assert(sizeof(level_entry) == level_bytes,
                "classic_engine: level must be exactly 16 bytes");
  static_assert(nil == detail::occupancy<levels_per_book>::none);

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
           detail::table_bytes_for<order_type>(node_capacity);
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
    const order_type& head = orders_[levels_[level].head];
    return qty > head.qty && !tickets_.reusable(head.ticket);
  }

  // Is there an order to take, either a freed one or one never used?
  [[nodiscard]] bool can_add_order() const noexcept {
    return free_head_ != nil || fresh_ < node_capacity;
  }

  // Takes an order: the most recently freed one, else one never used. The
  // caller has checked that one exists.
  [[nodiscard]] u32 alloc_order() noexcept {
    if (free_head_ != nil) [[likely]] {
      const u32 idx = free_head_;
      free_head_ = orders_[idx].next;
      --free_count_;
      return idx;
    }
    LOB_INVARIANT(fresh_ < node_capacity);
    return static_cast<u32>(fresh_++);
  }
  void free_order(u32 idx) noexcept {
    orders_[idx].next = free_head_;
    free_head_ = idx;
    ++free_count_;
  }

  // Takes the live order at pool position `idx` out of its level and frees
  // it. Also clears the level's occupancy bit if the level is now empty. The
  // caller decides what happens to the order's ticket.
  void unlink_order(u32 idx) noexcept {
    const order_type& order = orders_[idx];
    level_entry& level = levels_[order.level];
    level.total -= order.qty;
    total_lots_ -= order.qty;
    if (order.prev != nil) {
      orders_[order.prev].next = order.next;
    } else {
      level.head = order.next;
    }
    if (order.next != nil) {
      orders_[order.next].prev = order.prev;
    } else {
      level.tail = order.prev;
    }
    if (level.head == nil) {
      occ_.clear(order.level);
      LOB_CONTRACT_CALL(contract_check_empty_level(order.level));
    }
    LOB_CONTRACT_CALL(contract_check_neighbours(order.prev, order.next));
    free_order(idx);
  }

  // Rests `qty` lots at the back of the level `level_index` (its book number *
  // levels_per_book + its ladder position). Returns ok == false, having
  // changed nothing live, if there is no room.
  //
  // `reuse` is the handle to keep when an amend re-adds an order (its ticket
  // and generation stay), or the default handle to get a new ticket.
  //
  // The input must pass the checks add() asserts.
  struct rest_outcome {
    handle order_handle;
    bool ok;
  };
  [[nodiscard]] rest_outcome rest_order(u32 level_index, u32 qty,
                                        owner_id owner, handle reuse) noexcept {
    // Check for room before changing anything, so a refusal leaves no trace.
    // (Handing out a ticket may retire used-up ones; that is not live state.)
    if (!can_add_order()) [[unlikely]] {
      return {handle{}, false};
    }
    u32 ticket = ticket_table_type::ticket_of(reuse);
    u32 gen = ticket_table_type::gen_of(reuse);
    if (reuse == handle{}) {
      if (!tickets_.alloc(ticket, gen)) [[unlikely]] {
        return {handle{}, false};
      }
    }
    level_entry& level = levels_[level_index];
    level.total += qty;
    total_lots_ += qty;
    const u32 idx = alloc_order();
    const u32 tail = level.tail;
    order_type& order = orders_[idx];
    order.next = nil;
    order.prev = tail;
    order.qty = qty;
    order.level = level_index;
    order.ticket = ticket;
    order.owner = owner;
    if (tail != nil) {
      orders_[tail].next = idx;
    } else {
      level.head = idx;
      occ_.set(level_index);
    }
    level.tail = idx;
    tickets_.set_location(ticket, idx);
    // Placing an order, or putting an amended one back, takes a new place in
    // the queue.
    LOB_CONTRACT_CALL(tickets_.record_placed(
        ticket, layout::ladder_of(level_index), owner, qty));
    LOB_CONTRACT_CALL(contract_check_links(idx));
    return {ticket_table_type::make(ticket, gen), true};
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
    while (remaining != 0) {
      const u32 best_level = occ_.best_level(book);
      if (best_level == nil || (best_level - book_base) > limit_ladder) {
        break;
      }
      const u32 price = layout::ladder_index(book_side, best_level - book_base);
      level_entry& level = levels_[best_level];
      u32 order_idx = level.head;
      do {
        order_type& order = orders_[order_idx];
        const u32 order_qty = order.qty;
        const u32 taken = remaining < order_qty ? remaining : order_qty;
        fill(auto(order.ticket), auto(order.owner), auto(taken), auto(price),
             u32{order_qty - taken});
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken != order_qty) {
          order.qty = order_qty - taken;
          break;
        }
        tickets_.release(order.ticket);
        const u32 next = order.next;
        free_order(order_idx);
        order_idx = next;
      } while (remaining != 0 && order_idx != nil);
      level.head = order_idx;
      if (order_idx != nil) {
        orders_[order_idx].prev = nil;
        LOB_CONTRACT_CALL(contract_check_links(order_idx));
      } else {
        level.tail = nil;
        occ_.clear(best_level);
        LOB_CONTRACT_CALL(contract_check_empty_level(best_level));
      }
    }
    return qty - remaining;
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
      // undone. A trade that leaves a remainder has freed an order, so only a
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
      // After a fill, resting the remainder cannot fail: the trade freed an
      // order, and a ticket was checked above (or the order's own is reused).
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
  // What the contracts of the public operations measure; see the same block
  // in rt/engine.hpp. Used only inside LOB_CAPTURE, LOB_PRE and
  // LOB_CONTRACT_CALL, so a release build never instantiates them.

  [[nodiscard]] u32 contract_add_level(u32 instrument, side book_side,
                                       u32 price) const noexcept {
    return price >= levels_per_book
               ? nil
               : own_level_index(instrument, book_side, price);
  }
  [[nodiscard]] detail::book_state contract_state(
      u32 level_index) const noexcept {
    return detail::book_state{
        total_lots_, tickets_.live_count(),
        level_index == nil ? u64{0} : u64{levels_[level_index].total}};
  }
  [[nodiscard]] detail::order_info contract_order(
      handle order_handle) const noexcept {
    if (!tickets_.is_live(order_handle)) {
      return detail::order_info{false, 0, nil, 0, 0, 0};
    }
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    const order_type& order = orders_[tickets_.location(ticket)];
    return detail::order_info{
        true, order.qty, order.level,
        layout::instrument_of(layout::book_of(order.level)),
        tickets_.arrival_of(ticket), tickets_.records().owners[ticket]};
  }
  // Will this amend take the order out and put it back (so that it goes to the
  // back of the queue, and may trade)? See rt_engine::contract_readds.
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
  [[nodiscard]] bool contract_amend_fits(const detail::order_info& order,
                                         u32 new_price,
                                         u32 new_qty) const noexcept {
    if (!contract_readds(order, new_price, new_qty)) {
      return true;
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
  // The ticket of the oldest order at a level: its first order.
  [[nodiscard]] u32 contract_oldest_ticket(u32 level_index) const noexcept {
    return orders_[levels_[level_index].head].ticket;
  }
  // What an aggressing order may do, found before it runs; see rt_engine.
  [[nodiscard]] detail::aggressor_facts contract_aggressor(
      u32 instrument, side aggressor_side, u32 price) const noexcept {
    return detail::aggressor_facts_for<levels_per_book>(
        occ_, tickets_.records(), instrument, aggressor_side, price,
        [this](u32 level_index) { return contract_oldest_ticket(level_index); });
  }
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
  // One order's links agree with its neighbours' and with its level's ends:
  // the one before it points to it (or it is the level's first), the one
  // after it points back (or it is the level's last), and they share its
  // level. The classic engine's counterpart of rt's node checks: local, one
  // order and its two neighbours.
  // Example: level list A, B, C. Checking B: A.next is B, C.prev is B, all in
  // the same level. Checking A: it has no one before it, so the level's head
  // must be A.
  void contract_check_links(u32 order_idx) const noexcept {
    const order_type& order = orders_[order_idx];
    const level_entry& level = levels_[order.level];
    const bool before_agrees =
        order.prev == nil ? level.head == order_idx
                          : orders_[order.prev].next == order_idx &&
                                orders_[order.prev].level == order.level;
    const bool after_agrees =
        order.next == nil ? level.tail == order_idx
                          : orders_[order.next].prev == order_idx &&
                                orders_[order.next].level == order.level;
    // The queue itself: this order arrived after the one before it and before
    // the one after it. Example: A (arrival 3), B (5), C (8) in one level: 3 <
    // 5 < 8. B swapped with C, or a new order linked in at the front, breaks it.
    const bool queue_in_order =
        (order.prev == nil || tickets_.arrival_of(orders_[order.prev].ticket) <
                                  tickets_.arrival_of(order.ticket)) &&
        (order.next == nil || tickets_.arrival_of(order.ticket) <
                                  tickets_.arrival_of(orders_[order.next].ticket));
    // Rule 11: a level that holds orders is marked occupied, and a level of
    // one order totals that order's lots.
    LOB_INVARIANT(occ_.is_set(order.level) &&
                  "a level that holds orders is marked occupied");
    LOB_INVARIANT((level.head != level.tail ||
                   level.total == orders_[level.head].qty) &&
                  "a level of one order totals that order's lots");
    LOB_INVARIANT(queue_in_order &&
                  "oldest first: an order arrived after the one before it and before the one after it");
    LOB_INVARIANT(before_agrees &&
                  "the order before it points to it, or it is the level's first");
    LOB_INVARIANT(after_agrees &&
                  "the order after it points back, or it is the level's last");
  }
  // A level with no orders has a total of 0 and is not marked occupied
  // (rule 11).
  void contract_check_empty_level(u32 level_index) const noexcept {
    LOB_INVARIANT(levels_[level_index].head == nil &&
                  levels_[level_index].total == 0 &&
                  !occ_.is_set(level_index) &&
                  "a level with no orders has a total of 0 and is not marked occupied");
  }
  // After an order was taken out, the two it was between (nil: none).
  void contract_check_neighbours(u32 before_idx, u32 after_idx) const noexcept {
    if (before_idx != nil) {
      contract_check_links(before_idx);
    }
    if (after_idx != nil) {
      contract_check_links(after_idx);
    }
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
    return actual.live && actual.level_index == level_index &&
           actual.qty == qty && orders_[tickets_.location(ticket)].owner == owner &&
           record.ladders[ticket] == layout::ladder_of(level_index) &&
           record.owners[ticket] == owner && record.quantities[ticket] == qty;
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
                             handle order_handle,
                             u32 slot) const noexcept {
    detail::check_cancel(before, contract_state(order.level_index), order,
                         cancelled, tickets_.is_live(order_handle));
    if (order.live) {
      // The order that was named is the one taken out: its pool slot is the
      // one just freed. Example: A, B and C rest at 2 lots each and B is
      // cancelled; if A's slot was freed instead, A is gone and B still rests,
      // although the lots add up.
      LOB_POST(free_head_ == slot &&
               "cancel removes the order that was named, not another");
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
    // An order reduced in place holds its new size from now on, and still sits
    // between its neighbours in arrival order.
    if (order.live && !outcome.rejected && outcome.resting == order_handle &&
        !readded) {
      const u32 ticket = ticket_table_type::ticket_of(order_handle);
      tickets_.note_quantity(ticket, new_qty);
      contract_check_links(tickets_.location(ticket));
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
  ticket_table_type tickets_;  // ticket -> order's pool position + generation
  std::pmr::vector<order_type> orders_;  // the pool of orders
  u32 free_head_ = nil;  // the most recently freed order (chained by next)
  std::size_t free_count_ = 0;  // how many orders are on that chain
  std::size_t fresh_ = 0;  // orders taken from the never-used part so far
  u32 instrument_count_;
  u64 total_lots_ = 0;  // lots resting across all books
};

}  // namespace lob
