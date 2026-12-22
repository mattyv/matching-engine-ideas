// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/ticket_table.hpp -- what a client holds to name its order (`handle`),
// what an add or amend reports back (`result`), and the table that tells a
// live order from a dead one (`ticket_table`). Both rt_engine and
// classic_engine use it. Needs C++20 or later.
#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <memory_resource>
#include <utility>
#include <vector>

#include "lob/common/contract.hpp"
#include "lob/common/request.hpp"

namespace lob {

// The exchange order id. add() gives one back; the client sends it later to
// cancel or amend that order.
//
// What is in it. Two numbers in one 64-bit value: the generation in the top
// 32 bits and the ticket in the bottom 32. A ticket is a number the engine
// gives each resting order and takes back when the order is gone. The
// generation counts how many times that ticket has been handed out.
//
// Why a generation. Tickets are reused. Say ticket 7 goes to order A, whose
// handle is generation 1, ticket 7. A is cancelled and ticket 7 goes to a new
// order B, with generation 2. A late cancel that still carries A's handle
// says generation 1, finds generation 2, and is refused. Without the
// generation it would cancel B.
//
// Generations start at 1, so a default handle (0) never names a live order.
//
// The sizes behind that layout, named once for the engines and the table. The
// ticket is the low 32 bits of a handle and the generation the high 32. A
// ticket itself is 31 bits: the top bit of its table entry marks it free (the
// engines also keep a node's location in the low bits of the same entry), and
// the all-ones value below that bit ends the free list, so there can be at
// most 2^31 - 1 of them.
inline constexpr unsigned handle_ticket_bits = 32;
inline constexpr unsigned ticket_index_bits = 31;
inline constexpr std::size_t max_tickets =
    (std::size_t{1} << ticket_index_bits) - 1;
// The most generation bits a policy may ask for: they must fit the high half.
inline constexpr std::uint32_t max_generation_bits = 32;

class handle {
 public:
  constexpr handle() noexcept = default;
  explicit constexpr handle(std::uint64_t raw) noexcept : value_(raw) {}
  [[nodiscard]] constexpr std::uint64_t value() const noexcept {
    return value_;
  }
  [[nodiscard]] friend constexpr bool operator==(
      const handle& lhs, const handle& rhs) noexcept = default;

 private:
  std::uint64_t value_ = 0;
};

// What the engine reports for one add, amend or request in a block.
struct result {
  // The handle of the order that rests in the book now: if this is not the
  // default handle, that handle names a live order. For an add it is the new
  // order. For an amend it is the amended order, unchanged, including when
  // the amend is refused for a price outside the book and the order keeps
  // its place. It is the
  // default handle when nothing rests: an immediate_or_cancel order, an order
  // filled in full, a refused add, and an amended order that was filled in
  // full or lost its place to a refusal for want of room (its old handle is
  // dead).
  handle resting;
  // Lots traded by this call.
  std::uint32_t filled = 0;
  // Lots asked for and not traded by this call (0 for a cancel and for a
  // stale request).
  std::uint32_t remaining = 0;
  // The request was refused. Two causes. (1) A price outside the book's
  // levels (price >= levels_per_book): nothing changed at all, and an amended
  // order keeps its place and its handle (reported in `resting`). (2) The
  // order should have rested but there was no room: no free node (no free
  // order, in classic_engine) or no free ticket. No fills were made and
  // nothing changed, with one exception: an order that rt_engine was moving
  // has already left the book, and its handle is dead (see amend(); in
  // classic_engine a moved order always finds room). The engine checks before
  // it trades anything. A full ticket table alone does not refuse an order
  // that can trade, because the trade frees tickets.
  bool rejected = false;
  // Cancel or amend only: the handle did not name a live order. Nothing
  // changed.
  bool stale = false;
};

// What happened to an order after amend(), read from the `result` it returned.
// `result` holds everything needed; this names the five cases so a caller does
// not have to decode `stale`, `rejected` and `resting` together.
//  - stale:           the handle named no live order. Nothing changed.
//  - refused_kept:    the amend was refused and the order is untouched, still
//                     resting under the same handle. Example: the new price
//                     is outside the book.
//  - refused_removed: the amend was refused and the order is gone, its old
//                     handle dead. Example: rt_engine took the order out to
//                     re-add it at the new price and found no free node.
//  - filled:          the amended order traded and nothing of it rests now.
//                     Example: a new price that crosses the book, for a size
//                     the opposite side can take whole.
//  - resting:         the order rests in the book under `result::resting`.
//                     Example: a size reduced in place, or a re-add that
//                     found nothing to trade against.
enum class amend_outcome {
  stale,
  refused_kept,
  refused_removed,
  filled,
  resting
};

// The outcome of an amend, from the result amend() (or a block's done)
// returned. Meaningless for the result of an add or a cancel.
[[nodiscard]] constexpr amend_outcome amend_outcome_of(
    const result& amended) noexcept {
  if (amended.stale) {
    return amend_outcome::stale;
  }
  const bool order_rests = amended.resting != handle{};
  if (amended.rejected) {
    return order_rests ? amend_outcome::refused_kept
                       : amend_outcome::refused_removed;
  }
  return order_rests ? amend_outcome::resting : amend_outcome::filled;
}

namespace detail {

// A policy number that the engine stores in `Stored` (say a std::uint32_t
// look-ahead distance) must survive the conversion. Example: a 64-bit
// look-ahead of 2^32 + 4 would be stored as 4, so the policy is refused. A
// value that is not an integer, or is a bool, is refused too. (The + turns a
// character type, which in_range does not take, into an integer.)
template <class Stored, class Value>
[[nodiscard]] constexpr bool policy_value_fits(Value value) noexcept {
  if constexpr (std::integral<Value> && !std::same_as<Value, bool>) {
    return std::in_range<Stored>(+value);
  } else {
    return false;
  }
}

// What the debug-only record holds about each resting order, as it stands now,
// by ticket (see ticket_table::record_placed):
//  - numbers: the arrival number, and `newest`, the highest number given out;
//  - ladders: the order's own price, as a ladder position;
//  - owners: the owner it was placed with;
//  - quantities: the lots it holds now (the fill check updates it, so it is
//    the one writable view).
struct order_record_view {
  const std::uint64_t* numbers = nullptr;
  const std::uint32_t* ladders = nullptr;
  const std::uint32_t* owners = nullptr;
  std::uint32_t* quantities = nullptr;
  std::uint64_t newest = 0;
};

// Hands out tickets, remembers where each live order sits, and answers "does
// this handle name a live order?". Each ticket has one entry holding the
// order's location (stored by the engine; this table does not read its
// meaning) and the ticket's latest generation.
template <std::size_t MaxLiveOrders, std::uint32_t GenerationBits>
class ticket_table {
 private:
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;

 public:
  explicit ticket_table(std::pmr::memory_resource& memory)
      : loc_(MaxLiveOrders, &memory) {
    if constexpr (detail::contracts_enabled) {
      records_.numbers.assign(MaxLiveOrders, 0);
      records_.ladders.assign(MaxLiveOrders, 0);
      records_.owners.assign(MaxLiveOrders, 0);
      records_.quantities.assign(MaxLiveOrders, 0);
    }
  }
  // The room the entries take in an engine's table_block. The contract records
  // (debug builds only) stay on the heap.
  [[nodiscard]] static constexpr std::size_t table_bytes() {
    return table_bytes_for<ticket_entry>(MaxLiveOrders);
  }

  [[nodiscard]] static u32 ticket_of(handle order_handle) noexcept {
    return static_cast<u32>(order_handle.value());
  }
  [[nodiscard]] static u32 gen_of(handle order_handle) noexcept {
    return static_cast<u32>(order_handle.value() >> handle_ticket_bits);
  }
  [[nodiscard]] static handle make(u32 ticket, u32 gen) noexcept {
    return handle{(static_cast<u64>(gen) << handle_ticket_bits) | ticket};
  }

  // Hands out a ticket for a new order and reports its generation. Returns
  // false, having changed nothing live, if no ticket is available.
  //
  // Which ticket. The one freed most recently, because its entry is the one
  // most likely still in the CPU cache. If none was freed, a ticket never
  // used before (generation 1).
  //
  // Where the free list lives. Free tickets are chained through the table
  // itself: a free entry holds the next free ticket where a live entry holds
  // its order's location. The chain costs no memory beyond the table.
  //
  // When the generation is raised. Here, as the ticket is handed out, and not
  // when it is freed. That keeps freeing a single write with no read, which
  // matters because it happens once for every order filled in a sweep.
  //
  // Retiring. A ticket that has used every generation is left off the list
  // for good, not wrapped round, so no future order can ever match an old
  // handle.
  [[nodiscard]] bool alloc(u32& ticket, u32& gen) noexcept {
    while (ticket_free_head_ != list_end) [[likely]] {
      const u32 free_ticket = ticket_free_head_;
      // Read the two fields separately. A freed entry was just written with
      // a 4-byte store, and the CPU cannot pass that store's data to a single
      // 8-byte read, which would stall.
      const ticket_entry& entry = loc_[free_ticket];
      const u32 link = entry.location;
      const u32 last_gen = entry.gen;
      ticket_free_head_ = link & link_mask;
      if (last_gen < gen_max) [[likely]] {
        loc_[free_ticket].gen = last_gen + 1;
        ticket = free_ticket;
        gen = last_gen + 1;
        count_live(1);
        return true;
      }
    }
    if (fresh_tickets_ < MaxLiveOrders) {
      const u32 fresh_ticket = static_cast<u32>(fresh_tickets_++);
      loc_[fresh_ticket].gen = 1;
      ticket = fresh_ticket;
      gen = 1;
      count_live(1);
      return true;
    }
    return false;
  }
  // True while a ticket that was never used remains. alloc() cannot fail
  // then, so the engine uses this as a cheap first test before can_alloc().
  [[nodiscard]] bool has_fresh() const noexcept {
    return fresh_tickets_ < MaxLiveOrders;
  }
  // Says whether alloc() would succeed now, without taking a ticket. False
  // means no ticket can be handed out, including when every ticket is in use.
  // It drops used-up tickets from the front of the free list exactly as
  // alloc() would. That is not live state, so alloc() afterwards sees the same
  // table. The engine asks this before a marketable order trades, because a
  // refusal must come before any fill.
  [[nodiscard]] bool can_alloc() noexcept {
    while (ticket_free_head_ != list_end) [[likely]] {
      const ticket_entry& entry = loc_[ticket_free_head_];
      // Two separate 4-byte reads, as in alloc().
      const u32 link = entry.location;
      const u32 last_gen = entry.gen;
      if (last_gen < gen_max) [[likely]] {
        return true;
      }
      ticket_free_head_ = link & link_mask;
    }
    return fresh_tickets_ < MaxLiveOrders;
  }
  // Says whether this ticket could be handed out again once freed: true
  // unless it has used every generation. The engine asks this of the first
  // order a sweep will fill, because the sweep frees that order's ticket.
  [[nodiscard]] bool reusable(u32 ticket) const noexcept {
    return loc_[ticket].gen < gen_max;
  }
  // Takes a ticket back. One 4-byte write and no read of the entry, because
  // this runs once for every order a sweep fills.
  void release(u32 ticket) noexcept {
    loc_[ticket].location = free_bit | ticket_free_head_;
    ticket_free_head_ = ticket;
    count_live(-1);
  }

  // Says whether the handle names a live order. Safe for any 64-bit value a
  // client can send. True only if the ticket has been handed out, is not now
  // free, and carries the same generation as the handle.
  [[nodiscard]] bool is_live(handle order_handle) const noexcept {
    const u32 ticket = ticket_of(order_handle);
    if (static_cast<std::size_t>(ticket) >= fresh_tickets_) [[unlikely]] {
      return false;
    }
    // Two 4-byte reads, as in alloc().
    const ticket_entry& entry = loc_[ticket];
    const u32 location = entry.location;
    const u32 gen = entry.gen;
    return (location & free_bit) == 0 && gen == gen_of(order_handle);
  }

  // Says whether the ticket has been handed out before and is free now. Only
  // in builds that check contracts, like live_count().
  [[nodiscard]] bool is_free(u32 ticket) const noexcept
    requires(detail::contracts_enabled)
  {
    return static_cast<std::size_t>(ticket) < fresh_tickets_ &&
           (loc_[ticket].location & free_bit) != 0;
  }
  // How many tickets are in use: handed out and not yet released. Kept only
  // in builds that check contracts (no -DNDEBUG), so that a postcondition can
  // say "one more order is live now" without a walk over the books. The
  // release table has no such member and no such store.
  [[nodiscard]] std::size_t live_count() const noexcept
    requires(detail::contracts_enabled)
  {
    return live_;
  }

  // Arrival numbers, for the fairness contracts (lob/common/book_contracts.hpp).
  // Only in builds that check contracts (no -DNDEBUG): a release table has no
  // such members, no storage and no store.
  //
  // What a number is. Every time an order is placed to rest, whether by an add
  // or by an amend that takes the order out and puts it back, the engine
  // calls record_placed() and the ticket gets the next number: 1, 2, 3 ...
  // The numbers only grow, so a bigger number means "joined the queue later".
  // Example: A rests (number 1), B rests (2), A is amended to a larger size
  // and goes to the back (A is now 3). An order that only moves inside the
  // book keeps its number: a merge that folds a node into its neighbour moves
  // an order to a new slot or node, but it is the same place in the queue.
  // A freed ticket keeps its old number until it is stamped again.
  //
  // The same call records what the fill checks compare each fill with: the
  // order's own price (`ladder`, a ladder position), its owner and its size.
  // Example: an order of 5 lots for owner 7 at ladder position 3 rests; a
  // fill of 2 must then be at ladder position 3, report owner 7 and leave 3.
  void record_placed(u32 ticket, u32 ladder, u32 owner, u32 qty) noexcept
    requires(detail::contracts_enabled)
  {
    const auto at = static_cast<std::size_t>(ticket);
    records_.numbers[at] = ++records_.newest;
    records_.ladders[at] = ladder;
    records_.owners[at] = owner;
    records_.quantities[at] = qty;
  }
  // The order's size changed without leaving its place (an in-place amend).
  void note_quantity(u32 ticket, u32 qty) const noexcept
    requires(detail::contracts_enabled)
  {
    records_.quantities[static_cast<std::size_t>(ticket)] = qty;
  }
  // The arrival number a ticket was last stamped with (0: never stamped).
  [[nodiscard]] u64 arrival_of(u32 ticket) const noexcept
    requires(detail::contracts_enabled)
  {
    return records_.numbers[static_cast<std::size_t>(ticket)];
  }
  // The record by ticket (arrival number, ladder position, owner, size), and
  // the newest arrival number given out. A fill callback reads a ticket's
  // record from the view while the engine is half way through a trade, so the
  // view is made of plain pointers that stay valid.
  [[nodiscard]] order_record_view records() const noexcept
    requires(detail::contracts_enabled)
  {
    return order_record_view{records_.numbers.data(), records_.ladders.data(),
                             records_.owners.data(), records_.quantities.data(),
                             records_.newest};
  }

  // Where a live ticket's order sits, as the engine last stored it.
  [[nodiscard]] u32 location(u32 ticket) const noexcept {
    const u32 packed = loc_[static_cast<std::size_t>(ticket)].location;
    LOB_INVARIANT((packed & free_bit) == 0);
    return packed;
  }
  // Records where the ticket's order now sits. Leaves the generation alone:
  // that was set when the ticket was handed out.
  void set_location(u32 ticket, u32 location) noexcept {
    loc_[static_cast<std::size_t>(ticket)].location = location;
  }

  // Look-ahead helpers. While the engine works through a block of requests,
  // it looks at a cancel or amend a few places further on and asks the CPU
  // to start loading that order's ticket entry and node, so they are in
  // cache by the time the request is reached. These three functions find
  // what to load. They only pick addresses to load early; nothing they
  // return is ever trusted or acted on.

  // Which ticket entry to load for a handle that has not been checked yet.
  //
  // The problem. A handle is whatever the client sent. Its low half names a
  // ticket, but it may be any number, say 3,000,000,000 when the table holds
  // about 4 million entries. Loading that entry would read past the end of
  // the table.
  //
  // The cure. A ticket that was never handed out is replaced by ticket 0,
  // whose entry always exists. Loading the wrong entry costs a wasted load;
  // when the request is applied its handle is checked properly and refused.
  [[nodiscard]] u32 ticket_to_preload(u64 raw_handle) const noexcept {
    const u32 ticket = static_cast<u32>(raw_handle);
    return static_cast<std::size_t>(ticket) < fresh_tickets_ ? ticket : 0U;
  }
  // The address of a ticket's entry, for the CPU to start loading.
  [[nodiscard]] const char* entry_address(u32 ticket) const noexcept {
    return reinterpret_cast<const char*>(&loc_[ticket]);
  }
  // Where a ticket's order sits, read without checking that the order still
  // exists, so the engine can start loading that node too.
  //
  // Why it may be wrong. If the order has gone, the entry no longer holds a
  // place in the book; it holds the number of the next free ticket. The
  // engine then loads some unrelated node, which wastes one load and does no
  // harm.
  [[nodiscard]] u32 location_unchecked(u32 ticket) const noexcept {
    return loc_[ticket].location;
  }

  // Tickets ever handed out (each entry from 0 up to this has been used).
  [[nodiscard]] std::size_t issued() const noexcept { return fresh_tickets_; }
  // Tickets that have used every generation and are free again, so can never
  // be handed out. Found by scanning the table, because counting them as they
  // retire slowed the hand-out path (the compiler moved the count into it).
  // Linear in the tickets issued: for reports, not for the request path. A
  // ticket on its last generation that is still in use counts once it is freed.
  [[nodiscard, gnu::cold]] std::size_t retired() const noexcept {
    std::size_t total = 0;
    for (std::size_t ticket = 0; ticket < fresh_tickets_; ++ticket) {
      const ticket_entry& entry = loc_[ticket];
      total += static_cast<std::size_t>((entry.location & free_bit) != 0 &&
                                        entry.gen >= gen_max);
    }
    return total;
  }

  [[nodiscard]] std::size_t bytes() const noexcept {
    return loc_.size() * sizeof(ticket_entry);
  }

 private:
  // One entry per ticket. A live ticket's location has its top bit clear. A
  // free ticket's has the top bit set, and the rest names the next free
  // ticket (all ones below the top bit ends the list). gen is the ticket's
  // latest generation. It survives freeing, so the next hand-out can add one.
  struct ticket_entry {
    u32 location;
    u32 gen;
  };
  static constexpr u32 free_bit = u32{1} << ticket_index_bits;
  static constexpr u32 link_mask = free_bit - 1;
  static constexpr u32 list_end = link_mask;
  static constexpr u32 gen_max =
      GenerationBits >= 32 ? std::numeric_limits<u32>::max()
                           : (u32{1} << GenerationBits) - 1;

  // Adds `change` to the count of tickets in use. Does nothing, and costs
  // nothing, when contracts are not checked.
  void count_live([[maybe_unused]] int change) noexcept {
    if constexpr (detail::contracts_enabled) {
      live_ = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(live_) +
                                       change);
    }
  }

  struct no_count {};

  // The arrival numbers (see record_placed). In a release build this is an
  // empty type with no state.
  struct record_book {
    std::vector<u64> numbers;
    std::vector<u32> ladders;
    std::vector<u32> owners;
    // Written through a const table: the fill check keeps it up to date.
    mutable std::vector<u32> quantities;
    u64 newest = 0;
  };
  struct no_record_book {};

  std::pmr::vector<ticket_entry> loc_;
  [[no_unique_address]] std::conditional_t<detail::contracts_enabled,
                                           std::size_t, no_count>
      live_{};
  [[no_unique_address]] std::conditional_t<detail::contracts_enabled,
                                           record_book, no_record_book>
      records_{};
  u32 ticket_free_head_ = list_end;  // the most recently freed ticket
  std::size_t fresh_tickets_ = 0;  // tickets ever issued: entries 0 up to here
};

}  // namespace detail

}  // namespace lob
