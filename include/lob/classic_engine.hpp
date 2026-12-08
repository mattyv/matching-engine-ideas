// lob/classic_engine.hpp -- classic_engine: the baseline book with the SAME
// public contract as rt16_engine, so the two do identical work.
//
// A price level is a doubly linked list of 32-byte orders in one pool, one
// ladder of levels per side. An order is {next, prev, qty, level, ticket,
// owner}: a fill reads one line per order. Handles are (generation << 32 |
// ticket), as in rt16_engine: loc_[ticket] is {the order's pool index,
// generation} (8 bytes), and a cancel or amend with a handle that names no live
// order is refused (stale). Free orders and free tickets are chained through
// the pool and loc_; both pools hand out fresh entries first-come and recycle
// LIFO, with the same generation bump and retirement as rt16_engine does its
// tickets, so the two engines return identical handle values and results on
// identical input, stale refusals included. An order that finds no free pool
// entry or ticket is not rested (result::rejected); the fills stand and
// nothing else changes.
//
// What differs from rt16_engine by design: no node packing (one order, one
// line), no tail cache or merging (a list append needs the level's tail order,
// which process() prefetches), and the pool is counted in orders
// (node_capacity) where rt16_engine counts 64-byte nodes. Occupancy bitmap,
// crossing check, matching loop shape, amend/cancel semantics and process()
// look-ahead follow rt16_engine. Single-writer. Checks are plain assert.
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

#include "lob/request.hpp"

namespace lob {

template <class C>
concept classic_policy =
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { C::node_capacity } -> std::convertible_to<std::size_t>;
      { C::max_live_orders } -> std::convertible_to<std::size_t>;
      { C::generation_bits } -> std::convertible_to<std::uint32_t>;
    } && C::levels_per_book > 0 && C::lookahead_node > 0 &&
    C::lookahead_table > C::lookahead_node && C::node_capacity > 0 &&
    C::node_capacity <= (std::size_t{1} << 31) - 1 && C::max_live_orders > 0 &&
    C::max_live_orders <= (std::size_t{1} << 31) - 1 &&
    C::generation_bits >= 1 && C::generation_bits <= 32;

struct classic_default_policy {
  static constexpr std::uint32_t levels_per_book = 128;
  // process() look-ahead, in requests: table entry, then order (nearer).
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;
  // Orders in the pool (32 bytes each) and tickets (8 bytes each).
  static constexpr std::size_t node_capacity = std::size_t{1} << 22;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 22;
  static constexpr std::uint32_t generation_bits = 32;
};
static_assert(classic_policy<classic_default_policy>);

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
  enum class side : u8 { buy, sell };
  enum class time_in_force : u8 { rest, immediate_or_cancel };

  // The exchange order id: u64(generation) << 32 | ticket. Generations start
  // at 1, so a default handle (0) never names a live order.
  class handle {
   public:
    constexpr handle() noexcept = default;
    explicit constexpr handle(u64 v) noexcept : value_(v) {}
    [[nodiscard]] constexpr u64 value() const noexcept { return value_; }
    [[nodiscard]] friend constexpr bool operator==(
        const handle& a, const handle& b) noexcept = default;

   private:
    u64 value_ = 0;
  };

  // `resting` names the rested remainder, or is default when nothing rests:
  // immediate_or_cancel, a full fill, or a reject.
  struct result {
    handle resting;
    u32 filled;
    u32 remaining;
    // The remainder should have rested but no order or ticket was free. The
    // fills stand; nothing else changed.
    bool rejected = false;
    // cancel/amend: the handle did not name a live order. Nothing changed.
    bool stale = false;
  };

  explicit classic_engine(
      u32 instrument_count,
      std::pmr::memory_resource& memory = huge_page_resource())
      : orders_(node_capacity, &memory),
        loc_(max_live_orders, &memory),
        instrument_count_(instrument_count) {
    assert(instrument_count > 0);
    const u32 book_count = instrument_count * 2;
    levels_.assign(static_cast<std::size_t>(book_count) * levels_per_book,
                   level_entry{});
    occ_.assign(static_cast<std::size_t>(book_count) * words_per_book, 0);
  }

  classic_engine(const classic_engine&) = delete;
  classic_engine& operator=(const classic_engine&) = delete;
  classic_engine(classic_engine&&) = default;
  classic_engine& operator=(classic_engine&&) = default;
  ~classic_engine() = default;

  // Trades against the opposite side as far as `price` allows, price-time
  // priority, then rests the remainder unless tif is immediate_or_cancel.
  // Calls fill(ticket, owner, quantity, resting_price, leaves) per resting
  // order traded; the ticket is the low half of that order's handle. leaves ==
  // 0 means that order is gone and its handle is dead. fill must not call back
  // into the engine; if it throws, std::terminate runs.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result add(u32 instrument, side s, u32 price, u32 qty, owner_id owner,
             Fill&& fill, time_in_force tif = time_in_force::rest) noexcept {
    return add_impl(instrument, s, price, qty, owner, fill, tif, handle{});
  }

  // Cancels the live resting order `h`, a handle from add() or amend().
  // Returns false, having changed nothing, if `h` does not name a live order:
  // any 64-bit value is allowed.
  bool cancel(handle h) noexcept {
    if (!is_live(h)) [[unlikely]] {
      return false;
    }
    const u32 ticket = ticket_of(h);
    unlink_order(resolve(ticket));
    release_ticket(ticket);
    return true;
  }

  // Same price and a lower quantity: reduce in place, keeping queue position.
  // Otherwise cancel and re-add at the back of the new queue; the re-add may
  // trade. The handle stays the same while the order rests; if the re-add
  // fills in full or is rejected the handle is stale afterwards. Instrument
  // and side come from the resting order. A handle that names no live order
  // gives result::stale and changes nothing.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result amend(handle h, u32 new_price, u32 new_qty, Fill&& fill) noexcept {
    assert(new_price < levels_per_book);
    assert(new_qty >= 1);
    if (!is_live(h)) [[unlikely]] {
      return result{handle{}, 0, 0, false, true};
    }
    const u32 idx = resolve(ticket_of(h));
    order_type& o = orders_[idx];
    const u32 book = o.level / levels_per_book;
    const u32 instrument = book / 2;
    const side s = static_cast<side>(book & 1U);
    const u32 ladder = o.level - (book * levels_per_book);
    const u32 current_price = ladder_index(s, ladder);

    const u32 current_qty = o.qty;
    if (new_price == current_price) {
      if (new_qty == current_qty) {
        return result{h, 0, new_qty};
      }
      if (new_qty < current_qty) {
        const u32 diff = current_qty - new_qty;
        levels_[o.level].total -= diff;
        total_lots_ -= diff;
        o.qty = new_qty;
        return result{h, 0, new_qty};
      }
    }
    const owner_id owner = o.owner;
    unlink_order(idx);
    return add_impl(instrument, s, new_price, new_qty, owner, fill,
                    time_in_force::rest, h);
  }

  // Applies block[0..n) in order, each as the single-call add(), cancel() or
  // amend() would; fill is add()'s. done(i, result) runs right after request i
  // and before request i+1 is touched; a cancel reports a default handle and
  // zero filled and remaining, and `stale` if the handle named no live order
  // (an amend's result is amend()'s). Trusts its input: types, sides,
  // instruments, prices and quantities are checked by assert only; handles
  // are not trusted, and any 64-bit value is defined. Meanwhile it looks ahead
  // along two paths for every request, whatever its type, so there is no
  // branch on the type: the handle path (loc_ entry lookahead_table ahead,
  // then its order lookahead_node ahead: where a cancel or amend finds its
  // order) and the price path (the level for instrument, side and price
  // lookahead_table ahead, then that level's tail order lookahead_node ahead:
  // where an add, or an amend's re-add, links in). A path a request does not
  // use touches a line that is already hot or is simply wasted; a cancel's or
  // amend's instrument and side are only hints for the price path. The
  // look-ahead indexes loc_ with the handle's ticket half, clamped to 0 when it
  // was never issued.
  template <std::ranges::random_access_range R, class Fill, class Done>
    requires std::same_as<std::ranges::range_value_t<R>, request> &&
             std::invocable<Fill&, u32, owner_id, u32, u32, u32> &&
             std::invocable<Done&, std::size_t, const result&>
  void process(R&& block, Fill&& fill, Done&& done) noexcept {
    const std::size_t n = std::ranges::size(block);
    const auto first = std::ranges::begin(block);
    const auto apply = [&](std::size_t i) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(i)];
      switch (static_cast<request_type>(r.type)) {
        case request_type::add:
          done(i, add(r.instrument, static_cast<side>(r.side), r.price, r.qty,
                      r.owner, fill, static_cast<time_in_force>(r.tif)));
          break;
        case request_type::cancel:
          // Braced-init order: cancel() runs before done() sees the result.
          done(i, result{handle{}, 0, 0, false, !cancel(handle{r.handle})});
          break;
        case request_type::amend:
          done(i, amend(handle{r.handle}, r.price, r.qty, fill));
          break;
      }
    };
    // The level a request would rest at, clamped into range so a cancel's
    // unused price and side still name a real level.
    const auto level_ahead = [&](const request& r) noexcept {
      const u32 price = r.price < levels_per_book ? r.price : 0U;
      return own_level_index(r.instrument, static_cast<side>(r.side & 1U),
                             price);
    };
    // In range for any handle value, so every load below is too.
    const auto ticket_ahead = [&](u64 h) noexcept {
      const u32 t = static_cast<u32>(h);
      return static_cast<std::size_t>(t) < fresh_tickets_ ? t : 0U;
    };
    const auto table_ahead = [&](std::size_t j) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(j)];
      _mm_prefetch(reinterpret_cast<const char*>(&loc_[ticket_ahead(r.handle)]),
                   _MM_HINT_T0);
      _mm_prefetch(reinterpret_cast<const char*>(&levels_[level_ahead(r)]),
                   _MM_HINT_T0);
    };
    const auto node_ahead = [&](std::size_t j) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(j)];
      const u32 idx = loc_[ticket_ahead(r.handle)].location;
      // A dead ticket's entry is a free-list link; the prefetch is harmless.
      _mm_prefetch(reinterpret_cast<const char*>(orders_.data()) +
                       (static_cast<std::size_t>(idx) * sizeof(order_type)),
                   _MM_HINT_T0);
      // Price path: the level line arrived lookahead_table - lookahead_node
      // requests ago. An empty level has no tail; order 0 stands in.
      const u32 tail = levels_[level_ahead(r)].tail;
      const u32 t = tail != nil ? tail : 0U;
      _mm_prefetch(reinterpret_cast<const char*>(orders_.data()) +
                       (static_cast<std::size_t>(t) * sizeof(order_type)),
                   _MM_HINT_T0);
    };
    std::size_t i = 0;
    for (; i + lookahead_table < n; ++i) {
      table_ahead(i + lookahead_table);
      node_ahead(i + lookahead_node);
      apply(i);
    }
    for (; i + lookahead_node < n; ++i) {
      node_ahead(i + lookahead_node);
      apply(i);
    }
    for (; i < n; ++i) {
      apply(i);
    }
  }

  [[nodiscard]] u64 resting_lots() const noexcept { return total_lots_; }
  // Resting total at one price level. add() asserts the level will not
  // overflow u32; check this first to avoid tripping it.
  [[nodiscard]] u64 level_total(u32 instrument, side s,
                                u32 price) const noexcept {
    assert(instrument < instrument_count_);
    assert(price < levels_per_book);
    return own_level_total(instrument, s, price);
  }
  // Orders ever taken fresh from the pool (the pool's high-water mark).
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  // Orders add() could still take: never touched, plus the free list.
  [[nodiscard]] std::size_t free_nodes() const noexcept {
    return (node_capacity - fresh_) + free_count_;
  }
  [[nodiscard]] std::size_t memory_bytes() const noexcept {
    return (fresh_ * sizeof(order_type)) + (loc_.size() * sizeof(ticket_entry));
  }

 private:
  static constexpr u32 bits_per_word = std::numeric_limits<u64>::digits;
  // occ_'s per-book word count, a compile-time bound for best_level()'s loop.
  static constexpr u32 words_per_book =
      (levels_per_book + bits_per_word - 1) / bits_per_word;
  static constexpr u32 nil = std::numeric_limits<u32>::max();

  // One 32-byte line per order. With a u32 owner there are 8 spare bytes.
  struct alignas(32) order_type {
    u32 next, prev, qty, level;
    u32 ticket;
    owner_id owner;
  };

  // As rt16_engine's: a live ticket's location is the order's pool index (top
  // bit clear); a free ticket's is free_bit | the next free ticket.
  struct ticket_entry {
    u32 location;
    u32 gen;
  };
  static constexpr u32 free_bit = u32{1} << 31;
  static constexpr u32 link_mask = free_bit - 1;
  static constexpr u32 list_end = link_mask;
  static constexpr u32 gen_max =
      generation_bits >= 32 ? std::numeric_limits<u32>::max()
                            : (u32{1} << generation_bits) - 1;
  static_assert(sizeof(order_type) == 32 && alignof(order_type) == 32,
                "classic_engine: order must be exactly 32 bytes");

  // 16 bytes (as rt16_engine's level entry), so a level never straddles a line.
  struct alignas(16) level_entry {
    u32 head = nil, tail = nil, total = 0;
  };

  // Price to ladder index and back. Sell: ladder == price. Buy: ladder ==
  // levels_per_book - 1 - price. The mapping is its own inverse.
  [[nodiscard]] static constexpr u32 ladder_index(side s, u32 x) noexcept {
    return s == side::sell ? x : levels_per_book - 1 - x;
  }
  [[nodiscard]] static constexpr side opposite(side s) noexcept {
    return s == side::buy ? side::sell : side::buy;
  }
  [[nodiscard]] u32 own_level_index(u32 instrument, side s,
                                    u32 price) const noexcept {
    return (((instrument * 2) + static_cast<u32>(s)) * levels_per_book) +
           ladder_index(s, price);
  }
  [[nodiscard]] u32 own_level_total(u32 instrument, side s,
                                    u32 price) const noexcept {
    return levels_[own_level_index(instrument, s, price)].total;
  }

  [[nodiscard]] bool can_add_order() const noexcept {
    return free_head_ != nil || fresh_ < node_capacity;
  }

  [[nodiscard]] static u32 ticket_of(handle h) noexcept {
    return static_cast<u32>(h.value());
  }
  [[nodiscard]] static u32 gen_of(handle h) noexcept {
    return static_cast<u32>(h.value() >> 32);
  }

  // Free tickets are chained through loc_: a free ticket's entry holds the
  // next free one, a live ticket's holds its order's pool index. Takes the
  // newest free ticket (LIFO) and bumps its generation; one whose generation
  // would pass gen_max is retired (off the list for good) and the next tried.
  // Then a never-used ticket, generation 1. False if there is none.
  [[nodiscard]] bool alloc_ticket(u32& ticket, u32& gen) noexcept {
    while (ticket_free_head_ != list_end) [[likely]] {
      const u32 t = ticket_free_head_;
      // Two 4-byte loads, not one 8-byte copy: release_ticket() just stored
      // 4 bytes here, and an 8-byte load cannot store-forward from that.
      const ticket_entry& e = loc_[t];
      const u32 link = e.location;
      const u32 last_gen = e.gen;
      ticket_free_head_ = link & link_mask;
      if (last_gen < gen_max) [[likely]] {
        loc_[t].gen = last_gen + 1;
        ticket = t;
        gen = last_gen + 1;
        return true;
      }
    }
    if (fresh_tickets_ < max_live_orders) {
      const u32 t = static_cast<u32>(fresh_tickets_++);
      loc_[t].gen = 1;
      ticket = t;
      gen = 1;
      return true;
    }
    return false;
  }
  // A blind store: the generation is left alone.
  void release_ticket(u32 ticket) noexcept {
    loc_[ticket].location = free_bit | ticket_free_head_;
    ticket_free_head_ = ticket;
  }
  // Does h name a live order? Issued, not on the free list, same generation.
  [[nodiscard]] bool is_live(handle h) const noexcept {
    const u32 t = ticket_of(h);
    if (static_cast<std::size_t>(t) >= fresh_tickets_) [[unlikely]] {
      return false;
    }
    const ticket_entry& e = loc_[t];  // fields read as 4 bytes each
    const u32 location = e.location;
    const u32 gen = e.gen;
    return (location & free_bit) == 0 && gen == gen_of(h);
  }
  [[nodiscard]] u32 alloc_order() noexcept {
    if (free_head_ != nil) [[likely]] {
      const u32 i = free_head_;
      free_head_ = orders_[i].next;
      --free_count_;
      return i;
    }
    assert(fresh_ < node_capacity);
    return static_cast<u32>(fresh_++);
  }
  void free_order(u32 idx) noexcept {
    orders_[idx].next = free_head_;
    free_head_ = idx;
    ++free_count_;
  }

  [[nodiscard]] u32 resolve(u32 ticket) const noexcept {
    const u32 idx = loc_[static_cast<std::size_t>(ticket)].location;
    assert((idx & free_bit) == 0);
    return idx;
  }

  void set_occ(u32 level_index) noexcept {
    const u32 book = level_index / levels_per_book;
    const u32 local = level_index % levels_per_book;
    occ_[(static_cast<std::size_t>(book) * words_per_book) +
         (local / bits_per_word)] |= u64{1} << (local % bits_per_word);
  }
  void clear_occ(u32 level_index) noexcept {
    const u32 book = level_index / levels_per_book;
    const u32 local = level_index % levels_per_book;
    occ_[(static_cast<std::size_t>(book) * words_per_book) +
         (local / bits_per_word)] &= ~(u64{1} << (local % bits_per_word));
  }
  [[nodiscard, gnu::always_inline]] u32 best_level(u32 book) const noexcept {
    const u32 base = book * words_per_book;
    for (u32 w = 0; w < words_per_book; ++w) {
      const u64 word = occ_[base + w];
      if (word != 0) {
        return (book * levels_per_book) + (w * bits_per_word) +
               static_cast<u32>(std::countr_zero(word));
      }
    }
    return nil;
  }

  // Removes the live order at `idx` from its level and frees it. The caller
  // decides what happens to the ticket.
  void unlink_order(u32 idx) noexcept {
    const order_type& o = orders_[idx];
    level_entry& level = levels_[o.level];
    level.total -= o.qty;
    total_lots_ -= o.qty;
    if (o.prev != nil) {
      orders_[o.prev].next = o.next;
    } else {
      level.head = o.next;
    }
    if (o.next != nil) {
      orders_[o.next].prev = o.prev;
    } else {
      level.tail = o.prev;
    }
    if (level.head == nil) {
      clear_occ(o.level);
    }
    free_order(idx);
  }

  // Rests `qty` at `level_index` (book * levels_per_book + ladder), or
  // returns ok == false having changed nothing live. `reuse` is the handle to
  // keep (amend) or default for a new ticket.
  struct rest_outcome {
    handle h;
    bool ok;
  };
  [[nodiscard]] rest_outcome rest_order(u32 level_index, u32 qty,
                                        owner_id owner, handle reuse) noexcept {
    // Check capacity before changing anything, so a reject leaves no trace.
    // (Allocating a ticket may retire exhausted ones; that is not live state.)
    if (!can_add_order()) [[unlikely]] {
      return {handle{}, false};
    }
    u32 ticket = ticket_of(reuse);
    u32 gen = gen_of(reuse);
    if (reuse == handle{}) {
      if (!alloc_ticket(ticket, gen)) [[unlikely]] {
        return {handle{}, false};
      }
    }
    level_entry& level = levels_[level_index];
    level.total += qty;
    total_lots_ += qty;
    const u32 idx = alloc_order();
    const u32 tail = level.tail;
    order_type& o = orders_[idx];
    o.next = nil;
    o.prev = tail;
    o.qty = qty;
    o.level = level_index;
    o.ticket = ticket;
    o.owner = owner;
    if (tail != nil) {
      orders_[tail].next = idx;
    } else {
      level.head = idx;
      set_occ(level_index);
    }
    level.tail = idx;
    loc_[ticket].location = idx;
    return {handle{(static_cast<u64>(gen) << 32) | ticket}, true};
  }

  // Fills up to qty lots from `book`, price-time priority, stopping past
  // `limit_ladder`, and releases the ticket of each order filled in full.
  // Returns the quantity filled.
  // clang-format off
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  // NOLINTNEXTLINE(bugprone-exception-escape): a throwing fill is fatal by design
  u32 match(u32 book, u32 qty, u32 limit_ladder, Fill&& fill) noexcept {
    // clang-format on
    assert(book < instrument_count_ * 2);
    const side book_side = static_cast<side>(book & 1U);
    const u32 book_base = book * levels_per_book;
    u32 remaining = qty;
    while (remaining != 0) {
      const u32 g = best_level(book);
      if (g == nil || (g - book_base) > limit_ladder) {
        break;
      }
      const u32 price = ladder_index(book_side, g - book_base);
      level_entry& level = levels_[g];
      u32 n = level.head;
      do {
        order_type& o = orders_[n];
        const u32 q = o.qty;
        const u32 taken = remaining < q ? remaining : q;
        fill(o.ticket, o.owner, taken, price, q - taken);
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken != q) {
          o.qty = q - taken;
          break;
        }
        release_ticket(o.ticket);
        const u32 next = o.next;
        free_order(n);
        n = next;
      } while (remaining != 0 && n != nil);
      level.head = n;
      if (n != nil) {
        orders_[n].prev = nil;
      } else {
        level.tail = nil;
        clear_occ(g);
      }
    }
    return qty - remaining;
  }

  // add() and amend()'s re-add. `reuse` is amend's handle, or default. If the
  // order ends up not resting, a reused ticket is released here (so the old
  // handle is stale).
  template <class Fill>
  result add_impl(u32 instrument, side s, u32 price, u32 qty, owner_id owner,
                  Fill&& fill, time_in_force tif, handle reuse) noexcept {
    assert(instrument < instrument_count_);
    assert(price < levels_per_book);
    assert(qty >= 1);
    assert(tif == time_in_force::immediate_or_cancel ||
           qty <= std::numeric_limits<u32>::max() -
                      own_level_total(instrument, s, price));
    const u32 own_book = (instrument * 2) + static_cast<u32>(s);
    const side opp_side = opposite(s);
    const u32 opp_book = (instrument * 2) + static_cast<u32>(opp_side);
    const u32 limit = ladder_index(opp_side, price);
    // One occupancy-bitmap read skips match() when nothing opposite is at or
    // better than the limit.
    const u32 best_opp = best_level(opp_book);
    u32 filled = 0;
    if (best_opp != nil && (best_opp - (opp_book * levels_per_book)) <= limit) {
      filled = match(opp_book, qty, limit, fill);
    }
    const u32 remaining = qty - filled;
    handle resting{};
    bool rejected = false;
    if (remaining != 0 && tif == time_in_force::rest) {
      const u32 own_ladder = ladder_index(s, price);
      const rest_outcome out =
          rest_order((own_book * levels_per_book) + own_ladder, remaining,
                     owner, reuse);
      if (out.ok) {
        resting = out.h;
      } else {
        rejected = true;
        if (reuse != handle{}) {
          release_ticket(ticket_of(reuse));
        }
      }
    } else if (reuse != handle{}) {
      release_ticket(ticket_of(reuse));
    }
    return result{resting, filled, remaining, rejected};
  }

  std::pmr::vector<order_type> orders_;
  std::pmr::vector<ticket_entry> loc_;  // ticket -> order index + generation
  std::vector<level_entry> levels_;
  std::vector<u64> occ_;
  u32 free_head_ = nil;
  std::size_t free_count_ = 0;  // orders chained from free_head_
  std::size_t fresh_ = 0;
  u32 ticket_free_head_ = list_end;
  std::size_t fresh_tickets_ = 0;
  u32 instrument_count_;
  u64 total_lots_ = 0;
};

}  // namespace lob
