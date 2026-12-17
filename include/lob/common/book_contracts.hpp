// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/book_contracts.hpp -- the postconditions that both engines make
// about add, cancel, amend and process, written once. rt_engine and
// classic_engine each measure the book around an operation with their own
// small accessors and hand the numbers to the checks here. Release builds
// (-DNDEBUG) never call any of this: see lob/common/contract.hpp.
//
// What the checks look at is cheap by design: the total lots, the number of
// live orders, the one price level the operation touched, the first few
// orders that a trade emptied, and the best opposing price (the book's
// remembered best level, one load). Never a walk over a whole book.
//
// Two groups of rules. The first, "no lots lost", says the numbers add up:
// lots and orders are conserved, and a refusal changes nothing (but when
// rt_engine refuses an amend for want of a node, the order has already left
// the book). The second, "fair trading", says the engine
// trades the way an exchange must: only at prices the order allows, best
// price first, oldest first, and without leaving a trade undone. An
// engine that conserved every lot but filled the youngest order first would
// pass the first group and fail the second.
//
// ---- No lots lost
//
// A worked example, an add of 10 lots that meets a resting order of 4 and
// rests the other 6:
//
//   before: lots 20, live 5, own level 0         tally: 1 fill, 4 lots, 1 emptied
//   after:  lots 22, live 5, own level 6         result: filled 4, remaining 6, resting h
//
//   filled + rested + discarded = 4 + 6 + 0 = 10 = the quantity sent
//   lots:   22 + 4 filled = 20 + 6 rested        live: 5 + 1 emptied = 5 + 1 new
//   own level: 0 + 6 rested = 6                  the new order h is live, the emptied
//                                                order's ticket is free
//
// ---- Fair trading
//
// The examples use one instrument. Sells rest at 101 (orders A, then B) and
// 102 (order C); in each fill below the numbers are (order, lots, price).
//
//   price 101:  A 3 lots (arrived first), B 5 lots     price 102:  C 4 lots
//
// Prices are compared as ladder positions (see book_layout), where a smaller
// position is a better price on both sides, so one comparison serves buys and
// sells. Rules 1 to 4 and 7 are judged on every fill as it arrives, by the
// tally that wraps the caller's fill callback. The tally reads the engine's
// debug record and keeps one part of it up to date (the lots each order holds
// as fills use them); it never changes what the caller's callback is told or
// the order of its calls. The rest are judged on the book left after the call.
//
// 1. Price limit. No fill is worse than the order's limit price. A buy of 10
//    at limit 101 may fill A and B at 101. A fill at 102 (C) would break it.
//
// 2. Best price first. The first fill is at the best opposing price as it was
//    before the call, and a later fill never goes back to a better price. A
//    buy of 10 at limit 102 fills A (101), B (101), then C (102): 101, 101,
//    102. Filling C first, or A, C, B, breaks it.
//
// 3. Oldest first. Fills at one price follow arrival order, and the first
//    fill is the oldest order at the best price. Every order that rests gets
//    an arrival number from the ticket table (1, 2, 3 ...), only in debug
//    builds. A is 1, B is 2, C is 3. A buy of 4 fills A (number 1) for 3 and
//    then B (number 2) for 1. Filling B first breaks it. An order that merely
//    moves (a node folded into its neighbour) keeps its number. Placing or
//    re-adding an order gives it a number bigger than every number before it.
//
// 4. Finish before moving on. Every fill of a call but the last empties its
//    order (leaves 0). A buy of 6 against A (3) and B (5) fills A whole (3,
//    leaves 0) and B in part (3, leaves 2): fine, B is last. A fill that
//    leaves A with 1 lot and then moves on to B breaks it.
//
// 5. No missed trades. After an add, or an amend that takes the order out and
//    puts it back, if part of the order rests or an immediate_or_cancel
//    remainder is dropped, nothing on the other side is still tradeable at
//    the order's limit. A buy of 10 at 101 that fills A and B and rests 2
//    leaves C at 102, which is above 101: nothing tradeable, fine. If the
//    engine had stopped after A and rested 7 at 101 with B still there, B is
//    tradeable and the rule is broken. The check reads the opposing book's
//    remembered best level after the call. An amend whose re-add is refused
//    for room is checked too: the order is gone and it must have crossed
//    nothing.
//
// 6. Keeping your place. An amend that shrinks the order in place (same
//    price, smaller size), or changes nothing, or is refused for a price
//    outside the book, keeps the order's arrival number. An amend that takes
//    the order out and puts it back (a new price, or the same price and a
//    bigger size) gets a new, bigger number, because the order goes to the
//    back of the queue. Example: B (number 2) amended from 5 to 3 lots at
//    101 keeps number 2. B amended from 5 to 9 lots at 101 gets number 4.
//    If the re-add is refused for want of room the order is gone (its handle
//    is dead and its lots are out of the book), so there is no number to
//    compare: the checks for that case are the lot and live-order counts and
//    rule 5.
//
// 7. The fill is the resting order's own. At each fill the tally compares
//    price, owner and leaves with the ticket table's debug record of the
//    order: its ladder position, its owner, and its size as last changed by a
//    reduction or a fill. Example: A
//    rests 5 lots for owner 7 at 101. A fill of 2 for A must say 101, owner 7,
//    leaves 3. A fill that says 102, owner 9, or leaves 4 breaks it.
//
// 8. Nothing is passed over. After a call that filled, the best opposing
//    price left must be no better than the last fill's price, and if the last
//    fill left lots, exactly that price. Example: sells A 3 @101, B 5 @102,
//    C 10 @103 and a buy of 10 @103 that fills A and then C: the best price
//    left is 102, better than the last fill's 103, so B was passed over. And
//    if that price is still the best, its oldest order must be newer than the
//    order last filled (or be that order, if it was part filled). This holds
//    for an add, a re-adding amend, IOC and fully filled orders alike.
//
// 9. The queue is in arrival order, checked locally after each change.
//    rt (both widths) checks the node just changed: arrival numbers increase over its
//    slots, above the previous node's last and below the next node's first
//    (wide nodes and both merge folds included). classic checks an order
//    against the two it sits between, also after an in-place reduction.
//    Example: a level holding arrival numbers 4, 7 | 9, 12 is in order; 4, 9 |
//    7, 12 is not. This catches orders linked in the wrong order even when
//    every arrival number is right.
//
// 10. Rests as asked. After an add, or a re-adding amend, that rests, the
//    order is compared with what was asked: its actual level against the
//    requested price, its owner against the one passed in (add) or held
//    before the call (amend), its size against the remainder. Example: an add
//    of 4 lots at 101 for owner 7 that rests at 102, or for owner 8, or with 3
//    lots, breaks it, although the debug record agrees with the engine's
//    mistake, because it is written from what the engine did.
//
// 11. Levels are bookkept truthfully. Wherever a level's node or order links
//    are checked, the level must be marked occupied in the occupancy map that
//    every "best price" fact is read from (a level with orders hidden from
//    that map could never be traded with). A level with no orders has a total
//    of 0 and is not marked. A level of one node (rt) or one order
//    (classic) has a total equal to what that node or order holds.
//
// Node checks (rt, both widths, after each change to a node):
//
// 12. Running totals strictly increase over the node's first `count` slots,
//    and a wide node's size is at least 1. Example: sizes 5, 3, 10 give 5, 8,
//    18; totals 5, 5, 18 mean an order of 0 lots.
//
// 13. Tags in use are distinct and free_tags is exactly the rest (a wide node
//    holds one order with tag 0 and has no free tags, so nothing joins it).
//
// 14. The level's tail cache equals its last node's last total and free tags.
//    For a wide last node only the free-tags half is checked (0, so nothing
//    fits behind it): its total half is 0 when the node was added last, and
//    the low 16 bits of its size when it became last by the node after it
//    leaving, and can go stale.
//
// 15. Every slot of a checked node holds a ticket that is live and whose own
//    location entry points back to that node and that slot's tag. Example:
//    slot 2 of node 9 has tag 5 and holds ticket 41; ticket 41 must be live
//    and say (node 9, tag 5), and must be below the number of tickets issued
//    (so a corrupt row cannot send the check past the table). A freed ticket, or one that says (node 9, tag
//    6), means the node and the ticket table disagree about who sits there.
//    (The engine writes a ticket's location before checking the node it
//    went into, and both merge folds rewrite the moved tickets' locations
//    before the check.)
//
// 16. A cancel removes the order it was asked to cancel, not another of the
//    same size (rt, both widths, and a re-adding amend's take-out too). Before
//    the removal the id row at the named order's location must hold the named
//    ticket. Right after it, if the named order's node still exists, the
//    order's tag is free and in no slot.
//    Example: A (tag 3) and B (tag 4) rest side by side with 2 lots each;
//    cancelling A must free tag 3. A cancel that took B's 2 lots instead
//    keeps every lot count, live count and level total right, and passes
//    rule 15 at that moment (A's ticket is still live until the cancel ends),
//    but leaves tag 3 in use. (Planted, rule 15 alone caught it only when a
//    later change happened to check that node again.)
//
// classic also checks an order's links with its neighbours and its level's
// ends after each change, and that a cancel frees the pool slot of the order
// it was asked to cancel, not another's (rt does that with rule 16).
//
// What is not checked, plainly:
//  - A level's total against the sum of its contents when it holds more than
//    one node or order (that is a walk of the level), and the opposing
//    level's total after a trade against the fills (it needs a before-total
//    for every level a trade touched). Lots and live orders are conserved
//    overall, and each node's own totals are checked, but a level total that
//    is wrong while every node and the global counts are right is not caught.
//  - The owner in an engine's row against the record, except on a fill
//    and when an order is placed to rest.
//
// An amend that rests again is also an aggressor: its re-add may trade, so
// rules 1 to 5 apply to it as to an add, with the amended order's side and
// the new price as its limit.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "lob/common/contract.hpp"
#include "lob/common/price_ladder.hpp"
#include "lob/common/request.hpp"
#include "lob/common/ticket_table.hpp"

namespace lob::detail {

// What an engine's counters say, at one moment: lots resting in all books, live
// orders, and the lots at one price level (the one the operation touches).
struct book_state {
  std::uint64_t lots = 0;
  std::size_t live_orders = 0;
  std::uint64_t level_total = 0;
  [[nodiscard]] friend constexpr bool operator==(const book_state&,
                                                 const book_state&) = default;
};

// What a cancel or amend is about to act on, found before it acts.
struct order_info {
  bool live = false;
  std::uint32_t qty = 0;
  // The order's level, as the engine numbers its levels. Meaningful when live.
  std::uint32_t level_index = 0;
  std::uint32_t instrument = 0;
  // The order's arrival number (see ticket_table::record_placed), 0 if not live.
  std::uint64_t arrival = 0;
  // The order's owner on record (see ticket_table::record_placed), 0 if not live.
  std::uint32_t owner = 0;
};

// "No ladder position": a book with no orders.
inline constexpr std::uint32_t no_ladder_position =
    std::numeric_limits<std::uint32_t>::max();

// Turns a price into a ladder position (book_layout::ladder_index), where 0 is
// the best price on either side. Held as a pointer so the tally need not know
// how many levels a book has.
using ladder_position_fn = std::uint32_t (*)(side, std::uint32_t) noexcept;

// What an aggressing order (an add, or an amend that puts its order back)
// needs to be judged fairly, taken before it runs. Prices here are ladder
// positions on the ladder of the resting side, so "better" is always "smaller".
struct aggressor_facts {
  // False when the call cannot trade (a refused price, an amend that stays
  // in place): any fill then is a failure.
  bool active = false;
  ladder_position_fn ladder_of_price = nullptr;
  side opposing = side::buy;  // the side of the orders it trades with
  std::uint32_t limit = 0;    // the order's limit, as a ladder position
  // The best opposing level before the call, and the ticket of the oldest
  // order resting there.
  std::uint32_t best_before = no_ladder_position;
  std::uint32_t oldest_ticket = 0;
  // The ticket table's arrival numbers: by ticket, and the newest number
  // given out before the call.
  const std::uint64_t* arrivals = nullptr;
  std::uint64_t newest_before = 0;
  // What each resting order was placed with, by ticket: its own price (a
  // ladder position), its owner, and the lots it holds now (updated by each
  // fill, so it stays right across the fills of a call).
  const std::uint32_t* resting_ladders = nullptr;
  const std::uint32_t* resting_owners = nullptr;
  std::uint32_t* resting_quantities = nullptr;
};

// What is true after the call, for the rules that look back at the book.
struct settled_facts {
  // The best opposing level after the call (a ladder position).
  std::uint32_t best_after = no_ladder_position;
  // The arrival number of the order that rests now (0: none rests).
  std::uint64_t resting_arrival = 0;
  // The arrival number of the oldest order at the best opposing level after
  // the call (0: the book is empty).
  std::uint64_t oldest_after = 0;
  // An amend only: the order was taken out and put back (not reduced in place
  // or left alone, and not refused for its price).
  bool readded = false;
};

// What the fill callback was told during one call, and rules 1 to 4 and 7,
// judged on every fill as it arrives (see the top of this file). It records
// each order's new size in the debug record, and never changes what the
// caller's callback is told or the order of its calls.
struct fill_tally {
  static constexpr std::size_t remembered = 4;
  std::uint64_t lots = 0;
  std::uint32_t calls = 0;
  std::uint32_t emptied = 0;  // fills that left the resting order with 0
  // The tickets of the first few emptied orders. After the call each is free,
  // or held by what the incoming order left resting.
  std::array<std::uint32_t, remembered> emptied_tickets{};

  // The facts the fills are judged against: set by expect() before the call.
  aggressor_facts facts;
  // The previous fill of this call.
  std::uint32_t previous_ladder = 0;
  std::uint32_t previous_leaves = 0;
  std::uint64_t previous_arrival = 0;

  // Sets what the aggressing order may do. Called once, before the call.
  void expect(const aggressor_facts& allowed) noexcept { facts = allowed; }

  void note(std::uint32_t ticket, owner_id owner, std::uint32_t qty,
            std::uint32_t price, std::uint32_t leaves) noexcept {
    LOB_POST(facts.active && "a fill needs an order that may trade");
    const std::uint32_t ladder = facts.ladder_of_price(facts.opposing, price);
    const std::uint64_t arrival = facts.arrivals[ticket];
    // Rule 7. What the resting order really is: its own price, its owner, and the
    // lots it held. Example: an order of 5 lots for owner 7 at ladder 3,
    // filled for 2: the fill must say ladder 3, owner 7, leaves 3.
    LOB_POST(ladder == facts.resting_ladders[ticket] &&
             "fill price: a fill is at the resting order's own price");
    LOB_POST(owner == facts.resting_owners[ticket] &&
             "fill owner: a fill reports the resting order's own owner");
    LOB_POST(qty >= 1 && facts.resting_quantities[ticket] >= qty &&
             leaves == facts.resting_quantities[ticket] - qty &&
             "fill leaves: leaves is what the resting order held less the fill");
    facts.resting_quantities[ticket] = leaves;
    // Rule 1.
    LOB_POST(ladder <= facts.limit &&
             "price limit: no fill is worse than the order's limit price");
    if (calls == 0) {
      // Rules 2 and 3: the first fill is the oldest order at the best price.
      LOB_POST(ladder == facts.best_before &&
               "best price first: the first fill is at the best opposing price");
      LOB_POST(ticket == facts.oldest_ticket &&
               "oldest first: the first fill is the oldest order at the best price");
    } else {
      LOB_POST(ladder >= previous_ladder &&
               "best price first: a later fill never returns to a better price");
      // Rule 4.
      LOB_POST(previous_leaves == 0 &&
               "finish before moving on: a fill that is not the last empties its order");
      // Rule 3.
      LOB_POST((ladder != previous_ladder || arrival > previous_arrival) &&
               "oldest first: fills at one price follow arrival order");
    }
    previous_ladder = ladder;
    previous_leaves = leaves;
    previous_arrival = arrival;
    ++calls;
    lots += qty;
    if (leaves == 0) {
      if (emptied < remembered) {
        emptied_tickets[emptied] = ticket;
      }
      ++emptied;
    }
  }
};

// The engine's fill callback, wrapped so that the tally sees every fill.
template <class Fill>
[[nodiscard]] inline auto tallied(Fill& fill, fill_tally& tally) {
  return [&fill, &tally](std::uint32_t ticket, owner_id owner,
                         std::uint32_t qty, std::uint32_t price,
                         std::uint32_t leaves) {
    tally.note(ticket, owner, qty, price, leaves);
    fill(auto(ticket), auto(owner), auto(qty), auto(price), auto(leaves));
  };
}

// The facts about an aggressing order, taken before it runs, for any engine
// that uses occupancy and book_layout. The engine supplies the one thing that
// is its own: `oldest_ticket_at(level_index)`, the ticket of the oldest order
// resting at a level.
template <std::uint32_t LevelsPerBook, class OldestTicketAt>
[[nodiscard]] inline aggressor_facts aggressor_facts_for(
    const occupancy<LevelsPerBook>& occupancy_map, const order_record_view& records,
    std::uint32_t instrument, side aggressor_side, std::uint32_t price,
    OldestTicketAt&& oldest_ticket_at) {
  using layout = book_layout<LevelsPerBook>;
  aggressor_facts facts;
  if (price >= LevelsPerBook) {
    return facts;  // refused before it can trade
  }
  const side opposing = opposite(aggressor_side);
  facts.active = true;
  facts.ladder_of_price = &layout::ladder_index;
  facts.opposing = opposing;
  facts.limit = layout::ladder_index(opposing, price);
  const std::uint32_t best = occupancy_map.best_level(
      layout::book_index(instrument, opposing));
  if (best != occupancy<LevelsPerBook>::none) {
    facts.best_before = layout::ladder_of(best);
    facts.oldest_ticket = oldest_ticket_at(best);
  }
  facts.arrivals = records.numbers;
  facts.newest_before = records.newest;
  facts.resting_ladders = records.ladders;
  facts.resting_owners = records.owners;
  facts.resting_quantities = records.quantities;
  return facts;
}

// What is true after an aggressing call. `resting`: the handle of the order
// that rests now (default if none).
template <std::uint32_t LevelsPerBook, class Table, class OldestTicketAt>
[[nodiscard]] inline settled_facts settled_facts_for(
    const occupancy<LevelsPerBook>& occupancy_map, const Table& tickets,
    std::uint32_t instrument, side aggressor_side, handle resting,
    bool readded, OldestTicketAt&& oldest_ticket_at) {
  using layout = book_layout<LevelsPerBook>;
  settled_facts settled;
  const std::uint32_t best = occupancy_map.best_level(
      layout::book_index(instrument, opposite(aggressor_side)));
  if (best != occupancy<LevelsPerBook>::none) {
    settled.best_after = layout::ladder_of(best);
    settled.oldest_after = tickets.arrival_of(oldest_ticket_at(best));
  }
  if (resting != handle{}) {
    settled.resting_arrival = tickets.arrival_of(Table::ticket_of(resting));
  }
  settled.readded = readded;
  return settled;
}

// The engine's done callback, wrapped to check that it is called for request
// 0, 1, 2 ... in order, and to count the calls.
template <class Done>
[[nodiscard]] inline auto ordered(Done& done, std::size_t& calls) {
  return [&done, &calls](std::size_t index, const result& outcome) {
    LOB_POST(index == calls);
    ++calls;
    done(auto(index), outcome);
  };
}

// Declares what a public operation needs to watch its callbacks. A release
// build declares nothing and passes the callback through untouched.
#ifdef NDEBUG
#define LOB_WATCH_FILLS(watched, tally, fill) auto&& watched = (fill)
#define LOB_WATCH_DONE(watched, calls, done) auto&& watched = (done)
#else
#define LOB_WATCH_FILLS(watched, tally, fill)  \
  ::lob::detail::fill_tally tally;             \
  auto watched = ::lob::detail::tallied((fill), tally)
#define LOB_WATCH_DONE(watched, calls, done) \
  std::size_t calls = 0;                     \
  auto watched = ::lob::detail::ordered((done), calls)
#endif

#ifndef NDEBUG  // the checks exist only in builds that check contracts

// An add of `qty` lots. `resting_is_live`: the handle in the result names a
// live order. `emptied_are_free`: every remembered emptied ticket is
// free, or held by what the order left resting.
inline void check_add(const book_state& before, const book_state& after,
                      std::uint32_t qty, time_in_force tif,
                      const result& outcome, const fill_tally& tally,
                      bool resting_is_live, bool emptied_are_free,
                      const settled_facts& settled) {
  [[maybe_unused]] const bool immediate = tif == time_in_force::immediate_or_cancel;
  [[maybe_unused]] const bool rests = outcome.resting != handle{};
  LOB_POST(!outcome.stale);
  LOB_POST(std::uint64_t{outcome.filled} + outcome.remaining == qty);
  LOB_POST(outcome.filled == tally.lots);
  if (outcome.rejected) {
    // Refused: nothing traded, nothing rests, nothing changed.
    LOB_POST(outcome.filled == 0 && tally.calls == 0);
    LOB_POST(!rests);
    LOB_POST(after == before);
    return;
  }
  [[maybe_unused]] const std::uint64_t rested = rests ? outcome.remaining : 0;
  [[maybe_unused]] const std::uint64_t discarded = outcome.remaining - rested;
  LOB_POST(outcome.filled + rested + discarded == qty);
  LOB_POST(discarded == 0 || immediate);        // only an IOC remainder is dropped
  LOB_POST(!immediate || !rests);               // and an IOC order never rests
  LOB_POST(immediate || outcome.remaining == 0 || rests);  // else it rests
  LOB_POST(after.lots + outcome.filled == before.lots + rested);
  LOB_POST(after.live_orders + tally.emptied ==
           before.live_orders + (rests ? 1U : 0U));
  LOB_POST(after.level_total == before.level_total + rested);
  LOB_POST(!rests || resting_is_live);
  LOB_POST(emptied_are_free);
  // Fair trading. Rules 1 to 4 were judged fill by fill (fill_tally::note).
  LOB_POST(tally.facts.active);
  // Rule 5: a remainder that rests, or an IOC remainder that is dropped,
  // means nothing on the other side can still trade at the limit.
  LOB_POST((outcome.remaining == 0 || settled.best_after > tally.facts.limit) &&
           "no missed trades: nothing tradeable is left opposite a remainder");
  // After a call that traded, the level the last fill was at (rules 2 to 4,
  // judged on the book that is left). Example: sells A 3 @101, B 5 @102, C 10
  // @103, a buy of 10 @103 that filled A and then C passed over B: the best
  // opposing price left is 102, better than the last fill's 103.
  //  - no level with orders was passed over: the best price left is no better
  //    than the last fill's;
  //  - a part-filled last order is still there: if the last fill left lots,
  //    the best price left is exactly the last fill's;
  //  - no older order was passed over at that price: if the last fill's level
  //    is still the best, its oldest order is newer than the order last filled
  //    (or is that order, if the fill left lots).
  LOB_POST((tally.calls == 0 || settled.best_after >= tally.previous_ladder) &&
           "best price first: no level with orders was passed over");
  LOB_POST((tally.calls == 0 || tally.previous_leaves == 0 ||
            settled.best_after == tally.previous_ladder) &&
           "finish before moving on: a part-filled order is still at the best price");
  LOB_POST((tally.calls == 0 || settled.best_after != tally.previous_ladder ||
            (tally.previous_leaves == 0
                 ? settled.oldest_after > tally.previous_arrival
                 : settled.oldest_after == tally.previous_arrival)) &&
           "oldest first: no older order was passed over at the last price");
  // Rule 3: a new resting order is the newest in the queue.
  LOB_POST((!rests || settled.resting_arrival > tally.facts.newest_before) &&
           "oldest first: a new resting order gets a new, bigger arrival number");
}

// A cancel. `order` was found before it ran; the states are of the book and
// of the order's own level.
inline void check_cancel(const book_state& before, const book_state& after,
                         const order_info& order, bool cancelled,
                         bool still_live) {
  LOB_POST(cancelled == order.live);
  LOB_POST(!still_live);
  if (cancelled) {
    LOB_POST(after.lots + order.qty == before.lots);
    LOB_POST(after.live_orders + 1 == before.live_orders);
    LOB_POST(after.level_total + order.qty == before.level_total);
  } else {
    LOB_POST(after == before);
  }
}

// An amend of the order `order_handle`, to `new_qty` lots. `same_level`: the new
// price is the order's own level (so the states' level totals are that level
// before and after, and the order may be put back into it).
inline void check_amend(const book_state& before, const book_state& after,
                        const order_info& order, handle order_handle,
                        std::uint32_t new_qty, const result& outcome,
                        const fill_tally& tally, bool still_live,
                        bool emptied_are_free, bool same_level,
                        const settled_facts& settled) {
  [[maybe_unused]] const bool rests = outcome.resting != handle{};
  LOB_POST(!(outcome.stale && outcome.rejected));
  LOB_POST(outcome.stale == !order.live);
  LOB_POST(outcome.filled == tally.lots);
  if (outcome.stale) {
    LOB_POST(outcome.filled == 0 && outcome.remaining == 0 && !rests &&
             tally.calls == 0);
    LOB_POST(after == before);
    return;
  }
  if (outcome.rejected) {
    LOB_POST(outcome.filled == 0 && tally.calls == 0 &&
             outcome.remaining == new_qty);
    if (rests) {
      // Refused for bad input: the order is untouched and still live.
      LOB_POST(outcome.resting == order_handle && still_live);
      LOB_POST(after == before);
      LOB_POST(settled.resting_arrival == order.arrival &&
               "keeping your place: an order refused for its price keeps its arrival number");
    } else {
      // Its re-add found no room: the order is gone, its lots with it.
      LOB_POST(!still_live);
      // It may have crossed nothing only: nothing tradeable is left.
      LOB_POST(settled.best_after > tally.facts.limit &&
               "no missed trades: a re-add refused for room crossed nothing");
      LOB_POST(after.lots + order.qty == before.lots);
      LOB_POST(after.live_orders + 1 == before.live_orders);
      LOB_POST(after.level_total + order.qty == before.level_total);
    }
    return;
  }
  LOB_POST(std::uint64_t{outcome.filled} + outcome.remaining == new_qty);
  LOB_POST(!rests || outcome.resting == order_handle);  // the handle is kept
  LOB_POST(rests == still_live);
  [[maybe_unused]] const std::uint64_t rested = rests ? outcome.remaining : 0;
  LOB_POST(after.lots + outcome.filled + order.qty == before.lots + rested);
  LOB_POST(after.live_orders + tally.emptied + (rests ? 0U : 1U) ==
           before.live_orders);
  // The order's own level loses the order's old size, and gets back what now
  // rests if the new price is that same level. Example: a level of 10 holding
  // this order's 4 lots, amended to 3 lots at the same price: 10 - 4 + 3 = 9
  // (in place); amended to 7 at the same price (moved to the back): 10 - 4 + 7
  // = 13; amended to another price: 10 - 4 = 6 (the new level is not looked at
  // here, so it is only the old one that is checked).
  LOB_POST(after.level_total + order.qty ==
           before.level_total + (same_level ? rested : 0));
  LOB_POST(emptied_are_free);
  // Fair trading. Rules 1 to 4 were judged fill by fill (fill_tally::note); an
  // amend that stays in place cannot trade at all.
  if (!settled.readded) {
    // Rule 6: reduced in place, or unchanged: the same place in the queue.
    LOB_POST(rests && tally.calls == 0 &&
             settled.resting_arrival == order.arrival &&
             "keeping your place: an order reduced in place keeps its arrival number");
    return;
  }
  // Taken out and put back: it may have traded (rules 1 to 5 as for an add).
  LOB_POST((outcome.remaining == 0 || settled.best_after > tally.facts.limit) &&
           "no missed trades: nothing tradeable is left opposite a remainder");
  // After a call that traded, the level the last fill was at (rules 2 to 4,
  // judged on the book that is left). Example: sells A 3 @101, B 5 @102, C 10
  // @103, a buy of 10 @103 that filled A and then C passed over B: the best
  // opposing price left is 102, better than the last fill's 103.
  //  - no level with orders was passed over: the best price left is no better
  //    than the last fill's;
  //  - a part-filled last order is still there: if the last fill left lots,
  //    the best price left is exactly the last fill's;
  //  - no older order was passed over at that price: if the last fill's level
  //    is still the best, its oldest order is newer than the order last filled
  //    (or is that order, if the fill left lots).
  LOB_POST((tally.calls == 0 || settled.best_after >= tally.previous_ladder) &&
           "best price first: no level with orders was passed over");
  LOB_POST((tally.calls == 0 || tally.previous_leaves == 0 ||
            settled.best_after == tally.previous_ladder) &&
           "finish before moving on: a part-filled order is still at the best price");
  LOB_POST((tally.calls == 0 || settled.best_after != tally.previous_ladder ||
            (tally.previous_leaves == 0
                 ? settled.oldest_after > tally.previous_arrival
                 : settled.oldest_after == tally.previous_arrival)) &&
           "oldest first: no older order was passed over at the last price");
  // Rule 6: back of the queue, with a new, bigger number.
  LOB_POST((!rests || settled.resting_arrival > tally.facts.newest_before) &&
           "keeping your place: a re-added order gets a new, bigger arrival number");
}

#endif  // NDEBUG

}  // namespace lob::detail
