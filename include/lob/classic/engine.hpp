// lob/classic/engine.hpp -- classic_engine: the baseline order book. It is the
// textbook layout (a ladder of price levels, and at each price a linked list
// of orders) given exactly the same contract as rt16_engine, so that
// comparing the two measures the layout and nothing else.
//
// How orders are stored. An order is one 32-byte record, {next, prev, qty,
// level, ticket, owner}, in one pool, so a fill reads one cache line per
// order. Each price level is a doubly linked list of these records. Each side
// of each instrument has its own ladder of levels.
//
// The same contract. Handles are (generation << 32 | ticket), as in
// rt16_engine. The ticket table maps a ticket to where the order sits in the
// pool, plus the ticket's generation (8 bytes). A cancel or amend with a
// handle that names no live order is refused (stale). Free orders and free
// tickets are chained through the pool and the ticket table. Both hand out
// the most recently freed entry first, then never-used ones, and tickets get
// the same generation raising and retirement as rt16_engine's. So the two
// engines return identical handle values and results on identical input,
// stale refusals included.
//
// Running out of room. An order that finds no free pool entry or ticket is
// not rested. It gets result::rejected, with no fills and nothing changed. A
// trade cannot be undone afterwards, so before a marketable order trades, the
// engine checks that its remainder will find a ticket (see add()). It needs no
// check for a pool entry: a remainder exists only if the trade freed one.
//
// What differs from rt16_engine, by design.
//  - No node packing: one order, one cache line.
//  - No tail cache and no tidy-up merging. Adding to a list needs the level's
//    last order, which process() loads ahead of time.
//  - The pool is counted in orders (node_capacity), where rt16_engine counts
//    64-byte nodes.
// The occupancy bitmap, the crossing check, the shape of the matching loop,
// the amend and cancel rules, and process()'s look-ahead are the same as
// rt16_engine's. One thread only. Checks are plain assert.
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
    } && Policy::levels_per_book > 0 && Policy::lookahead_node > 0 &&
    Policy::lookahead_table > Policy::lookahead_node &&
    Policy::node_capacity > 0 &&
    Policy::node_capacity <= (std::size_t{1} << 31) - 1 &&
    Policy::max_live_orders > 0 &&
    Policy::max_live_orders <= (std::size_t{1} << 31) - 1 &&
    Policy::generation_bits >= 1 && Policy::generation_bits <= 32;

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
// stored. Its public functions mean the same as rt16_engine's.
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

  // instrument_count: how many instruments to serve, each with a buy book and
  // a sell book. The pool sizes come from the policy. `memory` supplies the
  // pools; the default asks for huge pages.
  explicit classic_engine(
      u32 instrument_count,
      std::pmr::memory_resource& memory = huge_page_resource())
      : orders_(node_capacity, &memory),
        tickets_(memory),
        occ_(instrument_count * 2),
        instrument_count_(instrument_count) {
    assert(instrument_count > 0);
    assert(instrument_count <=
           std::numeric_limits<u32>::max() / 2 / levels_per_book);
    const u32 book_count = instrument_count * 2;
    levels_.assign(static_cast<std::size_t>(book_count) * levels_per_book,
                   level_entry{});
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
  // that order's handle, as in rt16_engine, so both engines report fills the
  // same way. `leaves` is what remains of that order: 0 means it is gone and
  // its handle is dead. fill must not call back into the engine, and if it
  // throws, std::terminate runs.
  //
  // When there is no room. A full pool or ticket table gives
  // result::rejected, not an assert, with no fills and nothing changed. A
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
    if (price >= levels_per_book) [[unlikely]] {
      return result{handle{}, 0, qty, true};  // outside the book: refused
    }
    return add_impl(instrument, book_side, price, qty, owner, fill, tif,
                    handle{});
  }

  // Cancels the live resting order the handle names, a handle from add() or
  // amend(). Returns true if it cancelled the order. Returns false, having
  // changed nothing, if the handle names no live order. Any 64-bit value may
  // be passed.
  bool cancel(handle order_handle) noexcept {
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      return false;
    }
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    unlink_order(tickets_.location(ticket));
    tickets_.release(ticket);
    return true;
  }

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
  // in full, or is rejected, the handle is dead afterwards. A rejected re-add
  // made no fills. It can only be a re-add that crossed nothing, because after
  // a fill the amend's own ticket and a freed order guarantee the rest.
  //
  // A handle that names no live order gives result::stale and changes
  // nothing.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result amend(handle order_handle, u32 new_price, u32 new_qty,
               Fill&& fill) noexcept {
    assert(new_qty >= 1);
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

  // Applies block[0..block_size) strictly in order, each request as add(),
  // cancel() or amend() would handle it. `fill` is add()'s.
  //
  // When results come out. done(req_index, result) runs right after request
  // req_index and before request req_index+1 is touched, never at the end of
  // the block, so the first request in a burst does not wait for the rest. A
  // cancel reports a default handle and zero filled and remaining, with
  // `stale` set if the handle named no live order. An amend's result is
  // amend()'s.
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
  // order is the gateway's job. A cancel's or amend's instrument, side and
  // price are hints for the look-ahead only, and may hold any value.
  template <std::ranges::random_access_range Block, class Fill, class Done>
    requires std::ranges::sized_range<Block> &&
             std::same_as<std::ranges::range_value_t<Block>, request> &&
             std::invocable<Fill&, u32, owner_id, u32, u32, u32> &&
             std::invocable<Done&, std::size_t, const result&>
  void process(Block&& block, Fill&& fill, Done&& done) noexcept {
    const std::size_t block_size = std::ranges::size(block);
    const auto first = std::ranges::begin(block);
    const auto apply = [&](std::size_t req_index) noexcept {
      const request& req = first[static_cast<std::ptrdiff_t>(req_index)];
      switch (static_cast<request_type>(req.type)) {
        case request_type::add:
          done(req_index,
               add(req.instrument, static_cast<side>(req.side), req.price,
                   req.qty, req.owner, fill,
                   static_cast<time_in_force>(req.tif)));
          break;
        case request_type::cancel:
          done(req_index,
               result{handle{}, 0, 0, false, !cancel(handle{req.handle})});
          break;
        case request_type::amend:
          done(req_index, amend(handle{req.handle}, req.price, req.qty, fill));
          break;
        default:
          assert(false && "unknown request type");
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
      return own_level_index(instrument, static_cast<side>(req.side & 1U),
                             price);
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
      const u32 tail_order = tail != nil ? tail : 0U;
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

  // Lots resting across all books.
  [[nodiscard]] u64 resting_lots() const noexcept { return total_lots_; }
  // Lots resting at one price level. The caller passes an instrument below
  // the configured count and a price below levels_per_book.
  [[nodiscard]] u64 level_total(u32 instrument, side book_side,
                                u32 price) const noexcept {
    assert(instrument < instrument_count_);
    assert(price < levels_per_book);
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
  struct alignas(32) order_type {
    u32 next, prev, qty, level;
    u32 ticket;
    owner_id owner;
  };

  static_assert(sizeof(order_type) == 32 && alignof(order_type) == 32,
                "classic_engine: order must be exactly 32 bytes");

  // One price level: its first and last order, and the lots resting there.
  // 16 bytes aligned to 16 (as rt16_engine's level entry), so a level never
  // straddles a cache line.
  struct alignas(16) level_entry {
    u32 head = nil, tail = nil, total = 0;
  };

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
  // a ticket. It is asked only when no ticket can be handed out now. `level`
  // is the best level on the opposite side, the one the add trades with
  // first. Returns true to refuse.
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
    assert(fresh_ < node_capacity);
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
    }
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
    assert(book < instrument_count_ * 2);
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
        fill(order.ticket, order.owner, taken, price, order_qty - taken);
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
      } else {
        level.tail = nil;
        occ_.clear(best_level);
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
    assert(instrument < instrument_count_);
    assert(book_side == side::buy || book_side == side::sell);
    assert(tif == time_in_force::rest ||
           tif == time_in_force::immediate_or_cancel);
    assert(price < levels_per_book);
    assert(qty >= 1);
    assert(tif == time_in_force::immediate_or_cancel ||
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
      assert(out.ok || filled == 0);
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

  std::pmr::vector<order_type> orders_;  // the pool of orders
  ticket_table_type tickets_;  // ticket -> order's pool position + generation
  std::vector<level_entry> levels_;  // every level of every book
  detail::occupancy<levels_per_book> occ_;
  u32 free_head_ = nil;  // the most recently freed order (chained by next)
  std::size_t free_count_ = 0;  // how many orders are on that chain
  std::size_t fresh_ = 0;  // orders taken from the never-used part so far
  u32 instrument_count_;
  u64 total_lots_ = 0;  // lots resting across all books
};

}  // namespace lob
