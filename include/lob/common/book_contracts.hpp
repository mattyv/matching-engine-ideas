// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/book_contracts.hpp -- the postconditions that both engines make
// about add, cancel, amend and process, written once. rt16_engine and
// classic_engine each measure the book around an operation with their own
// small accessors and hand the numbers to the checks here. Release builds
// (-DNDEBUG) never call any of this: see lob/common/contract.hpp.
//
// What the checks look at is cheap by design: the total lots, the number of
// live orders, the one price level the operation touched, and the first few
// orders that a trade emptied. Never a walk over a whole book.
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
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "lob/common/contract.hpp"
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
};

// What the fill callback was told during one call.
struct fill_tally {
  static constexpr std::size_t remembered = 4;
  std::uint64_t lots = 0;
  std::uint32_t calls = 0;
  std::uint32_t emptied = 0;  // fills that left the resting order with 0
  // The tickets of the first few emptied orders. After the call each is free.
  std::array<std::uint32_t, remembered> emptied_tickets{};

  void note(std::uint32_t ticket, std::uint32_t qty,
            std::uint32_t leaves) noexcept {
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
    tally.note(ticket, qty, leaves);
    fill(ticket, owner, qty, price, leaves);
  };
}

// The engine's done callback, wrapped to check that it is called for request
// 0, 1, 2 ... in order, and to count the calls.
template <class Done>
[[nodiscard]] inline auto ordered(Done& done, std::size_t& calls) {
  return [&done, &calls](std::size_t index, const result& outcome) {
    LOB_POST(index == calls);
    ++calls;
    done(index, outcome);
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
// live order. `emptied_are_free`: every remembered emptied ticket is free.
inline void check_add(const book_state& before, const book_state& after,
                      std::uint32_t qty, time_in_force tif,
                      const result& outcome, const fill_tally& tally,
                      bool resting_is_live, bool emptied_are_free) {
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
                        bool emptied_are_free, bool same_level) {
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
    } else {
      // Its re-add found no room: the order is gone, its lots with it.
      LOB_POST(!still_live);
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
}

#endif  // NDEBUG

}  // namespace lob::detail
