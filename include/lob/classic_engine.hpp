// lob/classic_engine.hpp -- classic_engine: the baseline book with the SAME
// public contract as rt16_engine, so the two do identical work.
//
// A price level is a doubly linked list of 32-byte orders in one pool, one
// ladder of levels per side. An order is {next, prev, qty, level, ticket,
// client id}: a fill reads one line per order. Tickets are the handles, as in
// rt16_engine: loc_[ticket] is the order's pool index (4 bytes). Free orders
// and free tickets are chained through the pool and loc_; both pools hand out
// fresh entries first-come and recycle LIFO, exactly as rt16_engine does its
// tickets, so the two engines return identical handle values on identical
// input. An order that finds no free pool entry or ticket is not rested
// (result::rejected); the fills stand and nothing else changes.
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
    std::unsigned_integral<typename C::order_id> &&
    sizeof(typename C::order_id) <= 8 &&
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { C::node_capacity } -> std::convertible_to<std::size_t>;
      { C::max_live_orders } -> std::convertible_to<std::size_t>;
    } && C::levels_per_book > 0 && C::lookahead_node > 0 &&
    C::lookahead_table > C::lookahead_node && C::node_capacity > 0 &&
    C::node_capacity < std::numeric_limits<std::uint32_t>::max() &&
    C::max_live_orders > 0 &&
    C::max_live_orders < std::numeric_limits<std::uint32_t>::max();

struct classic_default_policy {
  using order_id = std::uint32_t;
  static constexpr std::uint32_t levels_per_book = 128;
  // process() look-ahead, in requests: table entry, then order (nearer).
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;
  // Orders in the pool (32 bytes each) and tickets (4 bytes each).
  static constexpr std::size_t node_capacity = std::size_t{1} << 22;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 22;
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
  using order_id = Policy::order_id;

  static constexpr u32 levels_per_book = Policy::levels_per_book;
  static constexpr u32 lookahead_table = Policy::lookahead_table;
  static constexpr u32 lookahead_node = Policy::lookahead_node;
  static constexpr std::size_t node_capacity = Policy::node_capacity;
  static constexpr std::size_t max_live_orders = Policy::max_live_orders;
  enum class side : u8 { buy, sell };
  enum class time_in_force : u8 { rest, immediate_or_cancel };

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
  // Calls fill(resting_id, quantity, resting_price, leaves) per resting order
  // traded. leaves == 0 means that order is gone and its handle is dead.
  // fill must not call back into the engine; if it throws, std::terminate
  // runs.
  template <class Fill>
    requires std::invocable<Fill&, order_id, u32, u32, u32>
  result add(u32 instrument, side s, u32 price, u32 qty, order_id id,
             Fill&& fill, time_in_force tif = time_in_force::rest) noexcept {
    return add_impl(instrument, s, price, qty, id, fill, tif, nil);
  }

  // Cancels the live resting order `h`, a handle from add() or amend(), on
  // `instrument`.
  void cancel([[maybe_unused]] u32 instrument, handle h) noexcept {
    assert(instrument < instrument_count_);
    const u32 idx = resolve(h);
    assert(orders_[idx].level / levels_per_book / 2 == instrument);
    unlink_order(idx);
    release_ticket(static_cast<u32>(h.value()));
  }

  // Same price and a lower quantity: reduce in place, keeping queue position.
  // Otherwise cancel and re-add at the back of the new queue; the re-add may
  // trade. The handle stays the same while the order rests.
  template <class Fill>
    requires std::invocable<Fill&, order_id, u32, u32, u32>
  result amend(u32 instrument, handle h, u32 new_price, u32 new_qty,
               Fill&& fill) noexcept {
    assert(instrument < instrument_count_);
    assert(new_price < levels_per_book);
    assert(new_qty >= 1);
    const u32 idx = resolve(h);
    order_type& o = orders_[idx];
    const u32 book = o.level / levels_per_book;
    assert(book / 2 == instrument);
    const side s = static_cast<side>(book & 1U);
    const u32 ladder = o.level - (book * levels_per_book);
    const u32 current_price = ladder_index(s, ladder);
    const u32 ticket = static_cast<u32>(h.value());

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
    const order_id id = o.client;
    unlink_order(idx);
    return add_impl(instrument, s, new_price, new_qty, id, fill,
                    time_in_force::rest, ticket);
  }

  // Applies block[0..n) in order, each as the single-call add(), cancel() or
  // amend() would; fill is add()'s. done(i, result) runs right after request i
  // and before request i+1 is touched; a cancel reports a default handle and
  // zero filled and remaining. Trusts its input: types, sides, instruments and
  // handles are checked by assert only. Meanwhile it looks ahead along two
  // paths for every request, whatever its type, so there is no branch on the
  // type: the handle path (loc_ entry lookahead_table ahead, then its order
  // lookahead_node ahead: where a cancel or amend finds its order) and the
  // price path (the level for instrument, side and price lookahead_table
  // ahead, then that level's tail order lookahead_node ahead: where an add, or
  // an amend's re-add, links in). A path a request does not use touches a line
  // that is already hot or is simply wasted; an amend's side is only a hint
  // for the price path.
  template <std::ranges::random_access_range R, class Fill, class Done>
    requires std::same_as<std::ranges::range_value_t<R>, request> &&
             std::invocable<Fill&, order_id, u32, u32, u32> &&
             std::invocable<Done&, std::size_t, const result&>
  void process(R&& block, Fill&& fill, Done&& done) noexcept {
    const std::size_t n = std::ranges::size(block);
    const auto first = std::ranges::begin(block);
    const auto apply = [&](std::size_t i) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(i)];
      switch (static_cast<request_type>(r.type)) {
        case request_type::add:
          done(i, add(r.instrument, static_cast<side>(r.side), r.price, r.qty,
                      static_cast<order_id>(r.order_id), fill,
                      static_cast<time_in_force>(r.tif)));
          break;
        case request_type::cancel:
          cancel(r.instrument, handle{r.handle});
          done(i, result{handle{}, 0, 0});
          break;
        case request_type::amend:
          done(i, amend(r.instrument, handle{r.handle}, r.price, r.qty, fill));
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
    const auto table_ahead = [&](std::size_t j) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(j)];
      const u64 h = r.handle;
      assert(h < max_live_orders);
      _mm_prefetch(reinterpret_cast<const char*>(&loc_[h]), _MM_HINT_T0);
      _mm_prefetch(reinterpret_cast<const char*>(&levels_[level_ahead(r)]),
                   _MM_HINT_T0);
    };
    const auto node_ahead = [&](std::size_t j) noexcept {
      const request& r = first[static_cast<std::ptrdiff_t>(j)];
      const u64 h = r.handle;
      const u32 idx = loc_[h];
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
    return (fresh_ * sizeof(order_type)) + (loc_.size() * sizeof(u32));
  }

 private:
  static constexpr u32 bits_per_word = std::numeric_limits<u64>::digits;
  // occ_'s per-book word count, a compile-time bound for best_level()'s loop.
  static constexpr u32 words_per_book =
      (levels_per_book + bits_per_word - 1) / bits_per_word;
  static constexpr u32 nil = std::numeric_limits<u32>::max();

  // One 32-byte line per order. With a u32 client id there are 8 spare bytes.
  struct alignas(32) order_type {
    u32 next, prev, qty, level;
    u32 ticket;
    order_id client;
  };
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
  [[nodiscard]] bool can_add_ticket() const noexcept {
    return ticket_free_head_ != nil || fresh_tickets_ < max_live_orders;
  }

  // Free tickets are chained through loc_: a free ticket's entry holds the
  // next free one, a live ticket's holds its order's pool index.
  [[nodiscard]] u32 alloc_ticket() noexcept {
    if (ticket_free_head_ != nil) [[likely]] {
      const u32 t = ticket_free_head_;
      ticket_free_head_ = loc_[t];
      return t;
    }
    assert(fresh_tickets_ < max_live_orders);
    return static_cast<u32>(fresh_tickets_++);
  }
  void release_ticket(u32 ticket) noexcept {
    loc_[ticket] = ticket_free_head_;
    ticket_free_head_ = ticket;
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

  [[nodiscard]] u32 resolve(handle h) const noexcept {
    assert(h.value() < max_live_orders);
    return loc_[static_cast<std::size_t>(h.value())];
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
  // returns ok == false having changed nothing. `ticket_hint` is a ticket to
  // reuse (amend) or nil for a fresh one.
  struct rest_outcome {
    handle h;
    bool ok;
  };
  [[nodiscard]] rest_outcome rest_order(u32 level_index, u32 qty, order_id id,
                                        u32 ticket_hint) noexcept {
    // Check capacity before changing anything, so a reject leaves no trace.
    if (!can_add_order() || (ticket_hint == nil && !can_add_ticket()))
        [[unlikely]] {
      return {handle{}, false};
    }
    level_entry& level = levels_[level_index];
    level.total += qty;
    total_lots_ += qty;
    const u32 ticket = (ticket_hint != nil) ? ticket_hint : alloc_ticket();
    const u32 idx = alloc_order();
    const u32 tail = level.tail;
    order_type& o = orders_[idx];
    o.next = nil;
    o.prev = tail;
    o.qty = qty;
    o.level = level_index;
    o.ticket = ticket;
    o.client = id;
    if (tail != nil) {
      orders_[tail].next = idx;
    } else {
      level.head = idx;
      set_occ(level_index);
    }
    level.tail = idx;
    loc_[ticket] = idx;
    return {handle{static_cast<u64>(ticket)}, true};
  }

  // Fills up to qty lots from `book`, price-time priority, stopping past
  // `limit_ladder`, and releases the ticket of each order filled in full.
  // Returns the quantity filled.
  // clang-format off
  template <class Fill>
    requires std::invocable<Fill&, order_id, u32, u32, u32>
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
        fill(o.client, taken, price, q - taken);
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

  // add() and amend()'s re-add. `reuse_ticket` is amend's ticket, or nil. If
  // the order ends up not resting, a reused ticket is released here.
  template <class Fill>
  result add_impl(u32 instrument, side s, u32 price, u32 qty, order_id id,
                  Fill&& fill, time_in_force tif, u32 reuse_ticket) noexcept {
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
          rest_order((own_book * levels_per_book) + own_ladder, remaining, id,
                     reuse_ticket);
      if (out.ok) {
        resting = out.h;
      } else {
        rejected = true;
        if (reuse_ticket != nil) {
          release_ticket(reuse_ticket);
        }
      }
    } else if (reuse_ticket != nil) {
      release_ticket(reuse_ticket);
    }
    return result{resting, filled, remaining, rejected};
  }

  std::pmr::vector<order_type> orders_;
  std::pmr::vector<u32> loc_;  // ticket -> order index, or free-list link
  std::vector<level_entry> levels_;
  std::vector<u64> occ_;
  u32 free_head_ = nil;
  std::size_t free_count_ = 0;  // orders chained from free_head_
  std::size_t fresh_ = 0;
  u32 ticket_free_head_ = nil;
  std::size_t fresh_tickets_ = 0;
  u32 instrument_count_;
  u64 total_lots_ = 0;
};

}  // namespace lob
