// lob/rt16_engine.hpp -- rt16_engine: a limit order book for a set of
// instruments. It adds, cancels and amends orders, and trades an incoming
// order against the book when it crosses. All instruments share one pool of
// nodes and one ticket table. Background: archive/docs/design.md section 3;
// archive/docs/findings.md runs 9, 10, 12, 14.
//
// How a price level is stored. The orders at one price sit in a list of
// nodes. A node is a 64-byte block, exactly one CPU cache line, holding up to
// 16 orders. An order's position inside its node is its slot (1st, 2nd, ...).
// A node does not store each order's size. It stores running totals: entry i
// is the total size of the orders in slots 0 to i. Example: sizes 5, 3, 10
// are stored as 5, 8, 18.
//
// Why running totals. A trade for 6 lots must find where it stops. One
// compare of the whole row against 6 shows that the first entry of at least 6
// is the second (8). So order 1 fills, order 2 fills 1 of its 3, and the node
// is left holding orders of 2 and 10. A cancel is one subtract from every
// later entry. Neither loops over the orders. (They use AVX-512, so each is a
// few instructions.)
//
// Tags. When an order joins a node it gets a tag, a small fixed number that
// it keeps while it stays in that node. A second row holds each slot's tag.
// An order is found by (node, tag), never by slot. When a cancel or a fill
// closes a gap, the orders behind shuffle down a slot, but their tags do not
// change. So nothing else has to be told that they moved.
//
// Wide nodes. The totals are 16-bit, so one order above 65,535 lots cannot
// share a node. It gets a node to itself, called wide, which keeps the
// order's size as one 32-bit number across the first two entries.
// Example: a 100,000-lot order gets a node with count 1, tag 0, and 100,000
// stored across totals[0] and totals[1]. Every path that reads sizes checks
// the node's wide flag first, because the running-total arithmetic would
// misread that number as two 16-bit totals.
//
// Why keep them. Measured 9 Dec 2026 (results/wide_local), 500 books:
// with no wide orders, a build with the wide checks compiled out showed no
// difference that held across all five seeds. The flag sits on a line
// already loaded, and the branch always goes the same way. With 1% of orders and matches at 65,536 to
// 262,143 lots (lob_bench wide=0.01), throughput was unchanged, matches
// stayed about 1.8x faster than classic, and memory rose 89 to 102 MB.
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
// Owners and fills. The owner is the client's own account or trader id. Next
// to each node sits an id row holding {ticket, owner} for each of its orders,
// so a fill reports who traded from one place: one cache miss per order
// filled, not two. Fills report the ticket, not the whole handle, for the
// same reason: the generation lives in the ticket table, and reading it would
// add a second cache miss per order swept.
//
// Running out of room. An order that finds no free node or ticket is not
// rested. It gets result::rejected, with no fills and nothing changed. A trade
// cannot be undone afterwards, so before a marketable order trades, the engine
// checks that its remainder will find a ticket (see add()). It needs no check
// for a node: a remainder exists only if the trade emptied one.
//
// process() applies a block of requests in order and loads data ahead of
// itself while it does. One thread only. Needs AVX-512 BW, VL and VBMI2 and
// C++23 or later. Checks are plain assert.
#pragma once

#if !defined(__AVX512BW__) || !defined(__AVX512VL__) || \
    !defined(__AVX512VBMI2__)
#error \
    "lob/rt16_engine.hpp requires AVX-512 BW, VL and VBMI2 -- compile with " \
       "-mavx512bw -mavx512vl -mavx512vbmi2 (or an -march= that implies them, e.g. icelake-server)"
#endif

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
#include <type_traits>
#include <utility>
#include <vector>

#include "lob/book_layout.hpp"
#include "lob/request.hpp"
#include "lob/ticket_table.hpp"

namespace lob {

namespace detail {

// A node holds up to 16 orders.
//
// An order's location is stored as one u32: (node number << 4) | tag. The top
// bit must stay clear, because the ticket table uses it to mark a free
// ticket. That caps the node count at 2^27.
inline constexpr std::size_t rt16_slots_per_node = 16;
inline constexpr std::size_t rt16_max_nodes =
    std::size_t{1} << (std::numeric_limits<std::uint32_t>::digits - 1 -
                       static_cast<std::uint32_t>(
                           std::countr_zero(rt16_slots_per_node)));
// Tickets are 31 bits. The marker that ends the free list is 0x7FFFFFFF, so
// the most tickets is one fewer than 2^31.
inline constexpr std::size_t rt16_max_tickets =
    (std::size_t{1} << 31) - 1;

}  // namespace detail

// What a policy struct must provide, and the limits on its numbers. Each
// setting is explained on rt16_default_policy below. A policy that breaks a
// limit fails to compile, with the clause that failed in the message.
template <class Policy>
concept rt16_policy =
    requires {
      { Policy::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { Policy::merge_delay } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { Policy::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { Policy::node_capacity } -> std::convertible_to<std::size_t>;
      { Policy::max_live_orders } -> std::convertible_to<std::size_t>;
      { Policy::generation_bits } -> std::convertible_to<std::uint32_t>;
    } && Policy::levels_per_book > 0 &&
    // The waiting list for tidy-ups is indexed with a mask, not a modulo.
    Policy::merge_delay >= 1 &&
    std::has_single_bit(static_cast<std::uint32_t>(Policy::merge_delay)) &&
    // A ticket entry is read lookahead_node requests early, so it must have
    // been asked for earlier still.
    Policy::lookahead_node > 0 &&
    Policy::lookahead_table > Policy::lookahead_node &&
    // A location packs (node << 4) | tag into 31 bits.
    Policy::node_capacity > 0 &&
    Policy::node_capacity <= detail::rt16_max_nodes &&
    // Tickets are 31 bits, with one value kept to end the free list.
    Policy::max_live_orders > 0 &&
    Policy::max_live_orders <= detail::rt16_max_tickets &&
    // The generation is the top half of a 64-bit handle.
    Policy::generation_bits >= 1 && Policy::generation_bits <= 32;

// The engine's settings. They are fixed at compile time, because nobody
// changes them at startup and constants let the compiler fold arithmetic.
// To change one, derive from this struct, override the setting, and pass
// the result as the engine's template argument:
//
//   struct my_policy : lob::rt16_default_policy {
//     static constexpr std::uint32_t levels_per_book = 1024;
//   };
//   lob::rt16_engine<my_policy> engine(500);
struct rt16_default_policy {
  // Price levels in each book. A price is a whole number of ticks from 0 up
  // to levels_per_book - 1; mapping a real price to ticks is the caller's job.
  //
  // Raising it widens the range of prices a book can hold. Cost: 16 bytes
  // per level for each side of each instrument (500 instruments at 128
  // levels is 2 MB), and a longer scan of the occupancy bitmap when a level
  // empties and the engine looks for the next best price.
  //
  // A price outside the range is a caller bug, caught by an assert only.
  static constexpr std::uint32_t levels_per_book = 128;

  // How many cancels and amends pass between a node asking to be tidied up
  // and the tidy-up running (see merge_waiting_node()).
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
  // each block's tail (its last lookahead_table requests) gets less or no
  // look-ahead. Only process() uses these; add(), cancel() and amend()
  // called one at a time get none. 8 and 4 are not tuned.
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;

  // The number of 64-byte nodes in the shared pool. Each node also has a
  // 128-byte id row, so memory is 192 bytes per node (2^20 nodes is
  // 192 MB). Nodes hold 5 to 9 live orders on average, not 16, because
  // cancels leave gaps; size for that. When the pool is empty an add that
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
};
static_assert(rt16_policy<rt16_default_policy>);

// The order book. The file's header comment says how orders are stored.
template <rt16_policy Policy = rt16_default_policy>
class rt16_engine {
 private:
  using u8 = std::uint8_t;
  using u16 = std::uint16_t;
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;

 public:
  using policy = Policy;

  static constexpr u32 levels_per_book = Policy::levels_per_book;
  static constexpr u32 merge_delay = Policy::merge_delay;
  static constexpr u32 lookahead_table = Policy::lookahead_table;
  static constexpr u32 lookahead_node = Policy::lookahead_node;
  static constexpr std::size_t node_capacity = Policy::node_capacity;
  static constexpr std::size_t max_live_orders = Policy::max_live_orders;
  static constexpr u32 generation_bits = Policy::generation_bits;
  static_assert(node_capacity <= (std::size_t{1} << 27),
                "rt16_engine: a packed location needs its top bit clear");
  static_assert(max_live_orders <= (std::size_t{1} << 31) - 1,
                "rt16_engine: tickets are 31 bits");
  static constexpr std::size_t slots_per_node = detail::rt16_slots_per_node;
  using side = lob::side;
  using time_in_force = lob::time_in_force;

  using handle = lob::handle;
  using result = lob::result;

  // instrument_count: how many instruments to serve, each with a buy book and
  // a sell book. The pool sizes come from the policy. `memory` supplies the
  // pools; the default asks for huge pages.
  explicit rt16_engine(u32 instrument_count,
                       std::pmr::memory_resource& memory = huge_page_resource())
      : nodes_(node_capacity, &memory),
        id_rows_(node_capacity * slots_per_node, &memory),
        tickets_(memory),
        occ_(instrument_count * 2),
        instrument_count_(instrument_count) {
    assert(instrument_count > 0);
    assert(instrument_count <=
           std::numeric_limits<u32>::max() / 2 / levels_per_book);
    const u32 book_count = instrument_count * 2;
    levels_.assign(static_cast<std::size_t>(book_count) * levels_per_book,
                   level_entry{});
    pend_.fill(nil);
  }

  // Not copyable or movable: the engine's counters and free lists point into
  // its own pools, so a copy or move would leave them pointing at the wrong
  // memory.
  rt16_engine(const rt16_engine&) = delete;
  rt16_engine& operator=(const rt16_engine&) = delete;
  rt16_engine(rt16_engine&&) = delete;
  rt16_engine& operator=(rt16_engine&&) = delete;
  ~rt16_engine() = default;

  // Adds an order. It trades against the opposite side as far as `price`
  // allows, best price first and oldest first at each price. Then it rests
  // whatever is left at `price`, unless tif is immediate_or_cancel, in which
  // case the rest is dropped.
  //
  // The fill callback. fill(ticket, owner, quantity, resting_price, leaves)
  // is called once for each resting order traded. `ticket` is the low half of
  // that order's handle (the full handle would cost an extra read of the
  // ticket table for every order swept). `leaves` is what remains of that
  // order: 0 means it is gone and its handle is dead. fill must not call back
  // into the engine, and if it throws, std::terminate runs.
  //
  // When there is no room. A full node pool or ticket table gives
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
    return add_impl(instrument, book_side, price, qty, owner, fill, tif,
                    handle{});
  }

  // Cancels the live resting order the handle names, a handle from add() or
  // amend(). Returns true if it cancelled the order. Returns false, having
  // changed nothing (not even the waiting list of nodes to tidy up), if the
  // handle names no live order. Any 64-bit value may be passed.
  //
  // Forced inline because GCC stopped inlining it into process() once it
  // gained the live check (whole run, results/gen_local: 100.3G instructions
  // without the forced inline, 94.5G with it).
  [[gnu::always_inline]] bool cancel(handle order_handle) noexcept {
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      return false;
    }
    // Tidy up first: it can move orders, so look this one up only afterwards.
    merge_waiting_node();
    const u32 ticket = ticket_table_type::ticket_of(order_handle);
    const auto [node_idx, tag] = resolve(ticket);
    cancel_located(node_idx, tag);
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
    assert(new_price < levels_per_book);
    assert(new_qty >= 1);
    if (!tickets_.is_live(order_handle)) [[unlikely]] {
      return result{handle{}, 0, 0, false, true};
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

    // A wide node holds exactly one order, and its tag is 0.
    const bool wide = node.wide;
    assert(!wide || tag == 0);
    u32 slot = 0;
    u32 current_qty;
    if (wide) [[unlikely]] {
      current_qty = node.wide_qty();
    } else {
      assert(node.count >= 1 && node.count <= slots_per_node);
      slot = node.find_tag_slot(tag);
      current_qty = node.slot_qty(slot);
    }
    if (new_price == current_price) {
      if (new_qty == current_qty) {
        return result{order_handle, 0, new_qty};
      }
      if (new_qty < current_qty) {
        const u32 diff = current_qty - new_qty;
        level_entry& level = levels_[node.level];
        level.total -= diff;
        total_lots_ -= diff;
        if (wide) [[unlikely]] {
          node.set_wide_qty(new_qty);
          return result{order_handle, 0, new_qty};
        }
        node.reduce_totals_slot(slot, diff);
        // Update the tail cache without a branch, as a cancel does. Here the
        // node keeps all its orders, so the special case for a node that has
        // just emptied does not arise.
        const u32 is_tail = static_cast<u32>(level.tail == node_idx);
        const u32 updated = pack_tail_cache(
            unpack_tail_total(level.cache) - diff, node.free_tags);
        level.cache =
            (level.cache & (is_tail - 1)) | (updated & (0U - is_tail));
        return result{order_handle, 0, new_qty};
      }
    }
    const owner_id owner = id_row(node_idx)[tag].owner;
    cancel_located(node_idx, tag);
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
  // What is trusted. The block is trusted, checked by assert only (off with
  // NDEBUG): the type; for an add, the side, tif, instrument, price and
  // quantity; for an amend, the price and quantity. With asserts off, a
  // request of unknown type is skipped and done is not called for it. Handles
  // are not trusted: any 64-bit value is safe. Safe is not authorised:
  // whether the sender may touch that order is the gateway's job. A cancel's
  // or amend's instrument and side are hints for the look-ahead only, and may
  // hold any value.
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
      const u32 tail_node = tail != nil ? tail : 0U;
      _mm_prefetch(reinterpret_cast<const char*>(
                       reinterpret_cast<std::uintptr_t>(nodes_.data()) +
                       (static_cast<std::size_t>(tail_node) *
                        sizeof(node_type))),
                   _MM_HINT_T0);
      const char* row = reinterpret_cast<const char*>(id_rows_.data()) +
                        (static_cast<std::size_t>(tail_node) * slots_per_node *
                         sizeof(row_entry));
      _mm_prefetch(row, _MM_HINT_T0);
      if constexpr (sizeof(row_entry) * slots_per_node > 64) {
        _mm_prefetch(row + 64, _MM_HINT_T0);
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

  // Lots resting across all books.
  [[nodiscard]] u64 resting_lots() const noexcept { return total_lots_; }
  // Lots resting at one price level. add() asserts that the level will not
  // overflow 32 bits, so check this first to avoid tripping it.
  [[nodiscard]] u64 level_total(u32 instrument, side book_side,
                                u32 price) const noexcept {
    assert(instrument < instrument_count_);
    assert(price < levels_per_book);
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

 private:
  static constexpr u32 tag_bits =
      static_cast<u32>(std::countr_zero(slots_per_node));
  static constexpr u32 tag_mask = static_cast<u32>(slots_per_node) - 1;
  static constexpr u32 max_node_total = std::numeric_limits<u16>::max();
  // A node's free_tags has one bit per tag, set while no order holds that
  // tag. A new node's first order takes tag 0.
  static constexpr u16 all_tags_free =
      static_cast<u16>((u32{1} << slots_per_node) - 1);
  static constexpr u16 all_tags_free_except_0 =
      static_cast<u16>(all_tags_free & ~u16{1});
  // The tail cache (see level_entry) is one u32: the last total in the top 16
  // bits, the free tags in the bottom 16.
  static constexpr u32 tail_cache_shift = std::numeric_limits<u16>::digits;
  using layout = detail::book_layout<levels_per_book>;
  using ticket_table_type =
      detail::ticket_table<max_live_orders, generation_bits>;
  // A cancel that leaves a node exactly half full (8 orders of 16) asks for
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

  static constexpr std::size_t cache_line_bytes = 64;

  // A node: up to 16 orders at one price, in exactly one cache line, so the
  // totals, tags and counts of a run of orders arrive together in one read.
  //  - next, prev: the neighbouring nodes in this price level's list.
  //  - level: the level this node belongs to.
  //  - count: how many orders it holds.
  //  - totals[slot]: the running total up to and including that slot.
  //  - tags[slot]: the tag of the order in that slot.
  //  - free_tags: one bit per tag, set while no order holds that tag.
  //  - wide: 1 if this is a wide node, which keeps its one order's size as a
  //    single u32 across totals[0] and totals[1].
  // Example: orders of 5, 3 and 10 give count 3 and totals 5, 8, 18.
  //
  // The member functions that touch a row are a few instructions each, used
  // inside add, cancel and match. They are forced inline so that none can
  // become a call on those paths. Leaving the attribute off was not measured.
  struct alignas(cache_line_bytes) node_type {
    u32 next, prev, level;
    u16 free_tags;
    u8 count, wide;
    u16 totals[slots_per_node];
    u8 tags[slots_per_node];

    // The running total of the last order, which is the size of the whole
    // node.
    [[nodiscard]] u32 last_total() const noexcept { return totals[count - 1]; }
    // The size of the order in a slot: its running total less the one before.
    [[nodiscard]] u32 slot_qty(u32 slot) const noexcept {
      return static_cast<u32>(totals[slot]) -
             ((slot != 0U) ? static_cast<u32>(totals[slot - 1]) : 0U);
    }
    // Finds the slot (0 up to count - 1) that holds `tag`. An order is known
    // by its tag, not its slot, so every cancel and amend looks the slot up
    // here.
    //
    // How: compare all 16 tags with `tag` at once, one bit per slot that
    // matches, and take the lowest. Example, looking for tag 7 with count 4:
    //
    //   slot     0  1  2  3 | 4  5 ...
    //   tags     2  0  7  5 | 7  .      slots 4 on are empty but can still
    //   == 7?    0  0  1  0 | 1  0      hold an old tag, like this 7
    //   & count  0  0  1  0 | 0  0      so keep only the first `count` bits
    //   answer   slot 2
    //
    // Without the count mask a stale 7 in an empty slot could be found first.
    [[gnu::always_inline]] u32 find_tag_slot(u32 tag) const noexcept {
      const __m128i tag_row =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
      const u32 hits = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(
                           tag_row, _mm_set1_epi8(static_cast<char>(tag))))) &
                       ((1U << count) - 1);
      // The caller looked up a live ticket, so its tag is here.
      assert(hits != 0);
      return static_cast<u32>(std::countr_zero(hits));
    }
    // Takes the order in `slot` out of the running totals: every later total
    // drops by its size, then the row closes the gap. Two instructions, no
    // loop over the orders.
    //
    // Example: orders of 5, 3, 10 and 2; cancel the 3 in slot 1 (qty 3).
    //
    //   slot           0   1   2   3
    //   totals         5   8  18  20
    //   step 1: subtract 3 from slots after 1 (mask 0011...)
    //                  5   8  15  17
    //   step 2: compress, keeping every slot but 1 (mask 1011...)
    //                  5  15  17   0
    //
    // Step 2 packs the kept entries to the front in order and fills the end
    // with zeros. The tag row needs the same compress (remove_tag_slot).
    // Entries past count are junk and never read; step 1 may wrap them.
    [[gnu::always_inline]] void remove_totals_slot(u32 slot, u32 qty) noexcept {
      __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
      row = _mm256_mask_sub_epi16(
          row,
          static_cast<__mmask16>(static_cast<u32>(all_tags_free) << (slot + 1)),
          row, _mm256_set1_epi16(static_cast<short>(qty)));
      _mm256_storeu_si256(
          reinterpret_cast<__m256i*>(totals),
          _mm256_maskz_compress_epi16(static_cast<__mmask16>(~(1U << slot)), row));
    }
    // Makes the order in `slot` smaller by `diff`: subtracts it from that
    // slot's total and every later total. No gap to close. This is amend()'s
    // in-place size reduction, which keeps the order's place in the queue.
    //
    // Example: orders of 5, 3, 10 and 2; the 10 in slot 2 becomes 6 (diff 4).
    //
    //   slot           0   1   2   3
    //   totals         5   8  18  20
    //   subtract 4 from slot 2 on (mask 0011...)
    //                  5   8  14  16     sizes now 5, 3, 6, 2
    [[gnu::always_inline]] void reduce_totals_slot(u32 slot, u32 diff) noexcept {
      __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
      row = _mm256_mask_sub_epi16(
          row, static_cast<__mmask16>(static_cast<u32>(all_tags_free) << slot),
          row, _mm256_set1_epi16(static_cast<short>(diff)));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
    }
    // Closes the gap that removing `slot` leaves in the tag row, the same
    // compress as step 2 of remove_totals_slot but on 16 bytes.
    //
    // Example: remove slot 1.
    //
    //   tags     2  0  7  5    ->    2  7  5  0
    [[gnu::always_inline]] void remove_tag_slot(u32 slot) noexcept {
      const __m128i tag_row =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
      _mm_storeu_si128(
          reinterpret_cast<__m128i*>(tags),
          _mm_maskz_compress_epi8(static_cast<__mmask16>(~(1U << slot)),
                                  tag_row));
    }
    // How many whole orders a trade of `qty` lots fills. Because the totals
    // run upwards, the orders it fills whole are exactly those whose total
    // is at or below qty, so one compare of the row answers it.
    //
    // Example: orders of 5, 3, 10 and 2, and a trade of 12.
    //
    //   slot           0   1   2   3 | 4 ...
    //   totals         5   8  18  20 | 0      junk past count
    //   <= 12?         1   1   0   0 | 1
    //   & count        1   1   0   0 | 0
    //   count bits     2  -> the 5 and the 3 fill whole; the 10 fills 4 of 10
    //
    // Without the count mask the junk 0 past the end would be counted.
    [[gnu::always_inline]] u32 count_at_or_below(u32 qty) const noexcept {
      const __m256i row =
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
      const __m256i qty_row = _mm256_set1_epi16(static_cast<short>(qty));
      return static_cast<u32>(
          std::popcount(
              static_cast<u32>(_mm256_cmple_epu16_mask(row, qty_row)) &
              ((1U << count) - 1)));
    }
    // After a trade of `qty` lots that stops part way through the node:
    // removes the whole_slots slots that filled whole (count_at_or_below gave
    // it) and takes qty off the totals that remain.
    //
    // Example: orders of 5, 3, 10 and 2, a trade of 12, so whole_slots = 2.
    //
    //   slot           0   1   2   3
    //   totals         5   8  18  20
    //   step 1: subtract 12 from every slot, stopping at 0
    //                  0   0   6   8
    //   step 2: compress, dropping the first 2 slots (mask 0011...)
    //                  6   8   0   0     sizes now 6 and 2
    //   tags     2  0  7  5   ->   7  5  0  0   (same compress)
    //
    // The 10 that filled in part keeps its place at the front with 6 left.
    // Step 1 stops at 0 (a saturating subtract) only to keep the junk tidy:
    // the slots it clamps are the ones step 2 drops. When whole_slots is 0
    // there is nothing to drop, so only step 1 is stored.
    [[gnu::always_inline]] void drop_first_k_slots(u32 whole_slots,
                                                  u32 qty) noexcept {
      __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
      row = _mm256_subs_epu16(row, _mm256_set1_epi16(static_cast<short>(qty)));
      if (whole_slots != 0) {
        const auto keep =
            static_cast<__mmask16>(static_cast<u32>(all_tags_free)
                                   << whole_slots);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals),
                            _mm256_maskz_compress_epi16(keep, row));
        const __m128i tag_row =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(tags),
                         _mm_maskz_compress_epi8(keep, tag_row));
      } else {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
      }
    }
    // A wide node holds one order, whose size is one u32 stored across totals[0]
    // and totals[1].
    [[nodiscard]] u32 wide_qty() const noexcept {
      return std::bit_cast<u32>(std::array<u16, 2>{totals[0], totals[1]});
    }
    void set_wide_qty(u32 qty) noexcept {
      const auto halves = std::bit_cast<std::array<u16, 2>>(qty);
      totals[0] = halves[0];
      totals[1] = halves[1];
    }
  };
  static_assert(sizeof(node_type) == cache_line_bytes,
                "rt16_engine: node must be exactly one 64-byte cache line");
  static_assert(alignof(node_type) == cache_line_bytes,
                "rt16_engine: node must be cache-line aligned");
  static_assert(std::has_single_bit(slots_per_node),
                "rt16_engine: slots_per_node must be a power of two");
  static_assert(slots_per_node ==
                    static_cast<std::size_t>(std::numeric_limits<u16>::digits),
                "rt16_engine: slots_per_node must equal the free-tag mask's "
                "bit width (u16 free_tags, one bit per slot)");

  // One entry of an id row: an order's ticket and owner, side by side. A node
  // has a row of 16 entries (128 bytes), indexed by tag. A fill reads both
  // numbers from here, one cache miss per order filled, where reading the
  // owner elsewhere would cost a second (sweeps of 8+ orders went 735 ->
  // 485 ns).
  struct row_entry {
    u32 ticket;
    owner_id owner;
  };

  // What resting an order gives back: the new handle, and whether there was
  // room.
  struct rest_outcome {
    handle order_handle;
    bool ok;
  };

  // "No node" in a link, and "empty" in the waiting list for tidy-ups.
  static constexpr u32 nil = std::numeric_limits<u32>::max();
  // Places in the waiting list for tidy-ups (see pend_).
  static constexpr u32 ring_size = merge_delay;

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
  struct level_entry {
    u32 head = nil, tail = nil, total = 0;
    u32 cache = 0;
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

  // Packing helpers. A location is (node number << 4) | tag. A tail cache is
  // (last total << 16) | free tags. They are a few instructions each, used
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
  [[gnu::always_inline]] static u32 pack_tail_cache(u32 last_total,
                                                    u32 free_tags) noexcept {
    return (last_total << tail_cache_shift) | free_tags;
  }
  [[gnu::always_inline]] static u32 unpack_tail_total(u32 cache) noexcept {
    return cache >> tail_cache_shift;
  }
  [[gnu::always_inline]] static u32 unpack_tail_free_tags(u32 cache) noexcept {
    return cache & all_tags_free;
  }

  // The id row of a node: 16 entries of {ticket, owner}, indexed by tag.
  [[nodiscard]] std::span<row_entry, slots_per_node> id_row(
      u32 node_idx) noexcept {
    return std::span<row_entry, slots_per_node>(
        id_rows_.data() + (static_cast<std::size_t>(node_idx) * slots_per_node),
        slots_per_node);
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
    const u32 node_idx = levels_[level].head;
    const node_type& node = nodes_[node_idx];
    u32 first;
    u32 tag = 0;
    if (node.wide) [[unlikely]] {
      first = node.wide_qty();
    } else {
      first = node.totals[0];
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
  // order's recorded location can change here. Every cancel and amend calls
  // this before looking up its own order, so it never acts on a location
  // that is about to go stale.
  //
  // When there is nothing to do. By the time its turn comes, the node may
  // have emptied completely, filled up again, or become a single large
  // order. Then it is left as it is.
  void merge_waiting_node() noexcept {
    const u32 slot = pend_cursor_ & (ring_size - 1);
    const u32 due = pend_[slot];
    pend_[slot] = nil;
    if (due != nil) {
      node_type& due_node = nodes_[due];
      // The node went on the list when a cancel left it half full. By now
      // further cancels may have emptied it more, so the test is "at most
      // half full". The trigger is fixed at half; make it a policy setting
      // if another is measured.
      if (due_node.count != 0 && !due_node.wide &&
          due_node.count <= merge_trigger_half) {
        merge_node(due, due_node, levels_[due_node.level]);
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
      return node_idx;
    }
    assert(fresh_ < node_capacity);
    return static_cast<u32>(fresh_++);
  }

  // Takes a node out of its level's list and frees it. It also updates the
  // level's first and last node, clears the level's occupancy bit if the level
  // is now empty, and fixes the tail cache if the last node went.
  void drop_node(u32 idx, node_type& node, level_entry& level) noexcept {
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
  }

  // Rests `qty` lots at the back of the level `level_index` (its book number *
  // levels_per_book + its ladder position). Returns ok == false, having
  // changed nothing live, if there is no room.
  //
  // `reuse` is the handle to keep when an amend re-adds an order (its ticket
  // and generation stay), or the default handle to get a new ticket.
  //
  // The input must pass the checks add() asserts: valid instrument, side and
  // tif, price in range, quantity at least 1, level total not overflowing. A
  // level's total is 32 bits; widen it if quantities become base units rather
  // than lots.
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
    if (qty <= max_node_total && node_idx != nil) {
      // A wide last node caches no free tags, so it counts as full.
      free_tags = unpack_tail_free_tags(level.cache);
      last_total = unpack_tail_total(level.cache);
      count = static_cast<u32>(slots_per_node) -
              static_cast<u32>(std::popcount(free_tags));
      fits_tail = count < slots_per_node && last_total + qty <= max_node_total;
    }

    // Check for room before changing anything, so a refusal leaves no trace.
    // (Handing out a ticket may retire used-up ones; that is not live state.)
    if (!fits_tail && !can_add_node()) [[unlikely]] {
      return {handle{}, false};
    }
    u32 ticket = ticket_table_type::ticket_of(reuse);
    u32 gen = ticket_table_type::gen_of(reuse);
    if (reuse == handle{}) {
      if (!tickets_.alloc(ticket, gen)) [[unlikely]] {
        return {handle{}, false};
      }
    }

    level.total += qty;
    total_lots_ += qty;
    if (fits_tail) {
      node_type& node = nodes_[node_idx];
      const u32 tag = static_cast<u32>(std::countr_zero(free_tags));
      free_tags &= free_tags - 1;
      node.totals[count] = static_cast<u16>(last_total + qty);
      node.tags[count] = static_cast<u8>(tag);
      node.count = static_cast<u8>(count + 1);
      node.free_tags = static_cast<u16>(free_tags);
      id_row(node_idx)[tag] = row_entry{ticket, owner};
      level.cache = pack_tail_cache(last_total + qty, free_tags);
      return {make_handle(node_idx, tag, ticket, gen), true};
    }
    const u32 new_node_idx = alloc_node();
    node_type& node = nodes_[new_node_idx];
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (qty > max_node_total) [[unlikely]] {
      // Too big for a 16-bit total: the order gets a wide node to itself.
      node.wide = 1;
      node.count = 1;
      node.tags[0] = 0;
      node.free_tags = 0;
      node.set_wide_qty(qty);
    } else {
      node.wide = 0;
      node.totals[0] = static_cast<u16>(qty);
      node.tags[0] = 0;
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
    id_row(new_node_idx)[0] = row_entry{ticket, owner};
    level.cache =
        node.wide ? 0U : pack_tail_cache(qty, all_tags_free_except_0);
    return {make_handle(new_node_idx, 0, ticket, gen), true};
  }

  // Removes the order at (node_idx, tag) from its node and level. The caller
  // has already run the due tidy-up, and decides what happens to the order's
  // ticket. Every path counts one cancel toward merge_delay.
  void cancel_located(u32 node_idx, u32 tag) noexcept {
    node_type& node = nodes_[node_idx];
    level_entry& level = levels_[node.level];
    if (node.wide) [[unlikely]] {
      // A wide node holds one order, so the whole node goes.
      const u32 qty = node.wide_qty();
      level.total -= qty;
      total_lots_ -= qty;
      drop_node(node_idx, node, level);
      ++pend_cursor_;
      return;
    }
    const u32 count = node.count;
    assert(count >= 1 && count <= slots_per_node);
    const u32 slot = node.find_tag_slot(tag);
    const u32 qty = node.slot_qty(slot);
    node.remove_totals_slot(slot, qty);
    node.remove_tag_slot(slot);
    node.count = static_cast<u8>(count - 1);
    node.free_tags = static_cast<u16>(node.free_tags | (1U << tag));
    level.total -= qty;
    total_lots_ -= qty;

    // Update the tail cache without a branch: a branch on "is this the last
    // node" is wrong about half the time. `count > 1` is in the mask because
    // when the node's only order leaves, the node is freed and the cache is
    // refilled from the node before it instead.
    const u32 is_tail = static_cast<u32>(level.tail == node_idx) &
                        static_cast<u32>(count > 1);
    const u32 updated =
        pack_tail_cache(unpack_tail_total(level.cache) - qty, node.free_tags);
    level.cache = (level.cache & (is_tail - 1)) | (updated & (0U - is_tail));

    if (count == 1) {
      drop_node(node_idx, node, level);
      ++pend_cursor_;
      return;
    }

    // Cancels leave nodes part empty. Folding a sparse node into its
    // neighbour keeps levels dense, so a sweep reads fewer cache lines and the
    // pool lasts longer. The fold is not done here, because the neighbours
    // are probably not in cache. Instead, ask the CPU to start loading them,
    // and the node's own id row (the fold copies its entries), and put the
    // node on the waiting list for the tidy-up that runs merge_delay cancels
    // from now. The trigger stays a branch: branch-free forms were measured
    // and rejected.
    if (node.count == merge_trigger_half) {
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
  // into the node after it. Room means the orders fit in 16 slots and the
  // totals fit in 16 bits; a wide neighbour never has room. If neither has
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
    assert(!node.wide);
    const u32 count_moving = node.count;
    const u32 last_moving = node.last_total();
    const u32 prev_idx = node.prev;
    if (prev_idx != nil && !nodes_[prev_idx].wide) {
      node_type& prev_node = nodes_[prev_idx];
      const u32 count_prev = prev_node.count;
      const u32 last_prev = prev_node.last_total();
      if (count_prev + count_moving <= slots_per_node &&
          last_prev + last_moving <= max_node_total) {
        for (u32 slot = 0; slot < count_moving; ++slot) {
          prev_node.totals[count_prev + slot] =
              static_cast<u16>(node.totals[slot] + last_prev);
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
        drop_node(node_idx, node, level);
        return;
      }
    }
    const u32 next_idx = node.next;
    if (next_idx != nil && !nodes_[next_idx].wide) {
      node_type& next_node = nodes_[next_idx];
      const u32 count_next = next_node.count;
      const u32 last_next = next_node.last_total();
      if (count_next + count_moving <= slots_per_node &&
          last_next + last_moving <= max_node_total) {
        for (u32 slot = count_next; slot-- > 0;) {
          next_node.totals[slot + count_moving] =
              static_cast<u16>(next_node.totals[slot] + last_moving);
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
        drop_node(node_idx, node, level);
      }
    }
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
      const u32 node_idx = level.head;
      node_type& node = nodes_[node_idx];
      if (node.wide) [[unlikely]] {
        // A wide node holds one order, so trade against it directly.
        const auto ids = id_row(node_idx);
        const u32 order_qty = node.wide_qty();
        const u32 taken = remaining < order_qty ? remaining : order_qty;
        fill(ids[0].ticket, ids[0].owner, taken, price, order_qty - taken);
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken == order_qty) {
          release_filled(ids[0]);
          drop_node(node_idx, node, level);
        } else {
          // Stays wide even though what is left fits 16 bits.
          node.set_wide_qty(order_qty - taken);
        }
        continue;
      }
      const auto ids = id_row(node_idx);
      const u32 count = node.count;
      assert(count >= 1 && count <= slots_per_node);
      const u32 total = node.last_total();
      // The trade takes the whole node, so no search is needed: fill every
      // order, then free the node.
      if (remaining >= total) {
        u32 prev = 0;
        for (u32 slot = 0; slot < count; ++slot) {
          const u32 running_total = node.totals[slot];
          fill(ids[node.tags[slot]].ticket, ids[node.tags[slot]].owner,
               running_total - prev, price, 0);
          release_filled(ids[node.tags[slot]]);
          prev = running_total;
        }
        remaining -= total;
        level.total -= total;
        total_lots_ -= total;
        drop_node(node_idx, node, level);
      } else {
        // The trade stops inside this node: whole_slots orders fill whole,
        // then one order fills in part.
        const u32 whole_slots = node.count_at_or_below(remaining);
        u32 prev = 0;
        for (u32 slot = 0; slot < whole_slots; ++slot) {
          const u32 running_total = node.totals[slot];
          fill(ids[node.tags[slot]].ticket, ids[node.tags[slot]].owner,
               running_total - prev, price, 0);
          release_filled(ids[node.tags[slot]]);
          node.free_tags =
              static_cast<u16>(node.free_tags | (1U << node.tags[slot]));
          prev = running_total;
        }
        const u32 partial_qty = remaining - prev;
        if (partial_qty != 0) {
          const u32 leaves = (node.totals[whole_slots] - prev) - partial_qty;
          fill(ids[node.tags[whole_slots]].ticket,
               ids[node.tags[whole_slots]].owner, partial_qty, price, leaves);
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
        remaining = 0;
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

  std::pmr::vector<node_type> nodes_;  // the pool of nodes
  std::pmr::vector<row_entry> id_rows_;  // 16 entries per node, same order
  ticket_table_type tickets_;
  std::vector<level_entry> levels_;  // every level of every book
  detail::occupancy<levels_per_book> occ_;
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
};

}  // namespace lob
