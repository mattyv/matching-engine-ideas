// lob/rt16_engine.hpp -- rt16_engine: add/cancel/amend for a set of
// instruments sharing one node pool and one ticket table. Matching is internal to
// add(). docs/design.md section 3; docs/findings.md runs 9, 10, 12, 14.
//
// A price level is a list of 64-byte nodes, up to 16 orders each: a row of
// RUNNING TOTALS plus a parallel TAG row. Sizes 5, 3, 10 -> cum = 5, 8, 18.
// Matching 6 walks to the first entry >= 6 (8): order 1 fills, order 2 for 1 of
// 3, leaving { 2, 10 }. A cancel subtracts from every later entry and
// compresses the slot out (AVX-512). An order's location is (node, tag), not a
// slot, so a compress never moves it. Orders above 65,535 lots get a WIDE node
// alone.
//
// The handle is (generation << 32 | ticket). A TICKET is handed out, up to
// Policy::max_live_orders at once, and taken back when the order is cancelled
// or fully filled; each reuse of a ticket bumps its GENERATION, so a late
// cancel or amend carrying an old handle is refused (stale) instead of hitting
// whatever order holds the ticket now. Any 64-bit handle value is defined. The
// row beside each order holds {ticket, owner}: the owner is the client's own
// account/trader id; fills report ticket and owner. "Order id" in this engine
// means the handle only. An order that finds no free node or ticket is not
// rested (result::rejected).
// process() applies a block of requests in order and prefetches ahead in it.
// Single-writer. Requires AVX-512 BW, VL, VBMI2 and -std=c++26. Checks are
// plain assert.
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

#include "lob/request.hpp"

namespace lob {

namespace detail {

// A packed location is (node << 4) | tag in a u32 whose top bit stays clear
// (the free bit of a ticket entry), which caps the node count at 2^27.
inline constexpr std::size_t rt16_slots_per_node = 16;
inline constexpr std::size_t rt16_max_nodes =
    std::size_t{1} << (std::numeric_limits<std::uint32_t>::digits - 1 -
                       static_cast<std::uint32_t>(
                           std::countr_zero(rt16_slots_per_node)));
// Tickets are 31 bits: the list end is 0x7FFFFFFF, so one fewer than 2^31.
inline constexpr std::size_t rt16_max_tickets =
    (std::size_t{1} << 31) - 1;

}  // namespace detail

template <class C>
concept rt16_policy =
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::tail_cache } -> std::convertible_to<bool>;
      { C::merge } -> std::convertible_to<bool>;
      { C::merge_delay } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_table } -> std::convertible_to<std::uint32_t>;
      { C::lookahead_node } -> std::convertible_to<std::uint32_t>;
      { C::node_capacity } -> std::convertible_to<std::size_t>;
      { C::max_live_orders } -> std::convertible_to<std::size_t>;
      { C::generation_bits } -> std::convertible_to<std::uint32_t>;
    } && C::levels_per_book > 0 &&
    (C::merge_delay == 0 ||
     std::has_single_bit(static_cast<std::uint32_t>(C::merge_delay))) &&
    C::lookahead_node > 0 && C::lookahead_table > C::lookahead_node &&
    C::node_capacity > 0 && C::node_capacity <= detail::rt16_max_nodes &&
    C::max_live_orders > 0 && C::max_live_orders <= detail::rt16_max_tickets &&
    C::generation_bits >= 1 && C::generation_bits <= 32;

struct rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 128;
  static constexpr bool tail_cache = true;
  static constexpr bool merge = true;
  static constexpr std::uint32_t merge_delay = 8;
  // process() look-ahead, in requests: table entry, then node (nearer).
  static constexpr std::uint32_t lookahead_table = 8;
  static constexpr std::uint32_t lookahead_node = 4;
  // Tune both to the venue. Nodes average 5 to 9 live orders, not 16.
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 22;
  // Bits of a ticket's generation that count. A ticket whose generation would
  // pass this range is retired for good (a test config uses 3 to see it).
  static constexpr std::uint32_t generation_bits = 32;
};
static_assert(rt16_policy<rt16_default_policy>);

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
  static constexpr bool has_tail_cache = Policy::tail_cache;
  static constexpr bool has_merge = Policy::merge;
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
    // The remainder should have rested but no node or ticket was free. The
    // fills stand; nothing else changed.
    bool rejected = false;
    // cancel/amend: the handle did not name a live order. Nothing changed.
    bool stale = false;
  };

  // instrument_count: instruments served, each with a buy and a sell book.
  // Pool sizes come from the policy.
  explicit rt16_engine(u32 instrument_count,
                       std::pmr::memory_resource& memory = huge_page_resource())
      : nodes_(node_capacity, &memory),
        id_rows_(node_capacity * slots_per_node, &memory),
        loc_(max_live_orders, &memory),
        instrument_count_(instrument_count) {
    assert(instrument_count > 0);
    const u32 book_count = instrument_count * 2;
    levels_.assign(static_cast<std::size_t>(book_count) * levels_per_book,
                   level_entry{});
    occ_.assign(static_cast<std::size_t>(book_count) * words_per_book, 0);
    if constexpr (has_merge && merge_delay > 0) {
      pend_.fill(nil);
    }
  }

  rt16_engine(const rt16_engine&) = delete;
  rt16_engine& operator=(const rt16_engine&) = delete;
  rt16_engine(rt16_engine&&) = default;
  rt16_engine& operator=(rt16_engine&&) = default;
  ~rt16_engine() = default;

  // Trades against the opposite side as far as `price` allows, price-time
  // priority, then rests the remainder unless tif is immediate_or_cancel.
  // Calls fill(ticket, owner, quantity, resting_price, leaves) per resting
  // order traded: the ticket is the low half of that order's handle (the full
  // handle would cost a dependent read of the ticket table per order swept).
  // leaves == 0 means that order is gone and its handle is dead. fill must not
  // call back into the engine; if it throws, std::terminate runs.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result add(u32 instrument, side s, u32 price, u32 qty, owner_id owner,
             Fill&& fill, time_in_force tif = time_in_force::rest) noexcept {
    return add_impl(instrument, s, price, qty, owner, fill, tif, handle{});
  }

  // Cancels the live resting order `h`, a handle from add() or amend().
  // Returns false, having changed nothing (not even the merge ring), if `h` does
  // not name a live order: any 64-bit value is allowed.
  [[gnu::always_inline]] bool cancel(handle h) noexcept {
    if (!is_live(h)) [[unlikely]] {
      return false;
    }
    tick_pending_merge();
    const u32 ticket = ticket_of(h);
    const auto [node_idx, tag] = resolve(ticket);
    cancel_located(node_idx, tag);
    release_ticket(ticket);
    return true;
  }

  // Same price and a lower quantity: reduce in place, keeping queue position.
  // Otherwise cancel and re-add at the back of the new queue; the re-add may
  // trade. The handle stays the same while the order rests; if the re-add
  // fills in full or is rejected the handle is stale afterwards. Instrument and
  // side come from the resting order. A handle that names no live order gives
  // result::stale and changes nothing.
  template <class Fill>
    requires std::invocable<Fill&, u32, owner_id, u32, u32, u32>
  result amend(handle h, u32 new_price, u32 new_qty, Fill&& fill) noexcept {
    assert(new_price < levels_per_book);
    assert(new_qty >= 1);
    if (!is_live(h)) [[unlikely]] {
      return result{handle{}, 0, 0, false, true};
    }
    tick_pending_merge();
    const auto [node_idx, tag] = resolve(ticket_of(h));
    node_type& node = nodes_[node_idx];
    const u32 book = node.level / levels_per_book;
    const u32 instrument = book / 2;
    const side s = static_cast<side>(book & 1U);
    const u32 ladder = node.level - (book * levels_per_book);
    const u32 current_price = ladder_index(s, ladder);

    if (node.wide) [[unlikely]] {
      const u32 current_qty = wide_qty(node);
      if (new_price == current_price) {
        if (new_qty == current_qty) {
          return result{h, 0, new_qty};
        }
        if (new_qty < current_qty) {
          const u32 diff = current_qty - new_qty;
          level_entry& level = levels_[node.level];
          level.total -= diff;
          total_lots_ -= diff;
          set_wide_qty(node, new_qty);
          return result{h, 0, new_qty};
        }
      }
      const owner_id owner = id_row(node_idx)[0].owner;
      cancel_located(node_idx, 0);
      return add_impl(instrument, s, new_price, new_qty, owner, fill,
                      time_in_force::rest, h);
    }

    const u32 count = node.count;
    assert(count >= 1 && count <= slots_per_node);
    const u32 r = find_tag_slot(node.tags, count, tag);
    const u32 current_qty =
        static_cast<u32>(node.cum[r]) -
        ((r != 0U) ? static_cast<u32>(node.cum[r - 1]) : 0U);
    if (new_price == current_price) {
      if (new_qty == current_qty) {
        return result{h, 0, new_qty};
      }
      if (new_qty < current_qty) {
        const u32 diff = current_qty - new_qty;
        level_entry& level = levels_[node.level];
        reduce_totals_slot(node.cum, r, diff);
        level.total -= diff;
        total_lots_ -= diff;
        if constexpr (has_tail_cache) {
          const u32 is_tail = static_cast<u32>(level.tail == node_idx);
          const u32 updated = pack_tail_cache(
              unpack_tail_total(level.cache) - diff, node.free_tags);
          level.cache =
              (level.cache & (is_tail - 1)) | (updated & (0U - is_tail));
        }
        return result{h, 0, new_qty};
      }
    }
    const owner_id owner = id_row(node_idx)[tag].owner;
    cancel_located(node_idx, tag);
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
  // branch on the type: the handle path (table entry lookahead_table ahead,
  // then its node lookahead_node ahead: where a cancel or amend finds its
  // order) and the price path (the level for instrument, side and price
  // lookahead_table ahead, then that level's tail node and id row
  // lookahead_node ahead: where an add, or an amend's re-add, rests). A path a
  // request does not use touches a line that is already hot or is simply
  // wasted; a cancel's or amend's instrument and side are only hints for the
  // price path. The look-ahead indexes the table with the handle's ticket
  // half, clamped to 0 when it was never issued.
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
      const u32 packed = loc_[ticket_ahead(r.handle)].location;
      // A dead ticket's entry is a free-list link; the prefetch is harmless.
      _mm_prefetch(reinterpret_cast<const char*>(nodes_.data()) +
                       (static_cast<std::size_t>(unpack_node(packed)) *
                        sizeof(node_type)),
                   _MM_HINT_T0);
      // Price path: the level line arrived lookahead_table - lookahead_node
      // requests ago. An empty level has no tail; node 0 stands in.
      const u32 tail = levels_[level_ahead(r)].tail;
      const u32 t = tail != nil ? tail : 0U;
      _mm_prefetch(reinterpret_cast<const char*>(nodes_.data()) +
                       (static_cast<std::size_t>(t) * sizeof(node_type)),
                   _MM_HINT_T0);
      const char* row = reinterpret_cast<const char*>(id_rows_.data()) +
                        (static_cast<std::size_t>(t) * slots_per_node *
                         sizeof(row_entry));
      _mm_prefetch(row, _MM_HINT_T0);
      if constexpr (sizeof(row_entry) * slots_per_node > 64) {
        _mm_prefetch(row + 64, _MM_HINT_T0);
      }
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
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  // Nodes add() could still take: never touched, plus the free list.
  [[nodiscard]] std::size_t free_nodes() const noexcept {
    return (node_capacity - fresh_) + free_count_;
  }
  [[nodiscard]] std::size_t memory_bytes() const noexcept {
    return (fresh_ * sizeof(node_type)) +
           (fresh_ * slots_per_node * sizeof(row_entry)) +
           (loc_.size() * sizeof(ticket_entry));
  }

 private:
  static constexpr u32 tag_bits =
      static_cast<u32>(std::countr_zero(slots_per_node));
  static constexpr u32 tag_mask = static_cast<u32>(slots_per_node) - 1;
  static constexpr u32 max_node_total = std::numeric_limits<u16>::max();
  // One bit per tag. A fresh node's first order takes tag 0.
  static constexpr u16 all_tags_free =
      static_cast<u16>((u32{1} << slots_per_node) - 1);
  static constexpr u16 all_tags_free_except_0 =
      static_cast<u16>(all_tags_free & ~u16{1});
  static constexpr u32 tail_cache_shift = std::numeric_limits<u16>::digits;
  static constexpr u32 bits_per_word = std::numeric_limits<u64>::digits;
  // occ_'s per-book word count, a compile-time bound for best_level()'s loop.
  static constexpr u32 words_per_book =
      (levels_per_book + bits_per_word - 1) / bits_per_word;
  static constexpr u32 merge_trigger_half =
      static_cast<u32>(slots_per_node) / 2;
  static constexpr u32 merge_trigger_quarter =
      static_cast<u32>(slots_per_node) / 4;
  static constexpr u32 merge_trigger_eighth =
      static_cast<u32>(slots_per_node) /
      8;  // NOLINT(readability-magic-numbers)

  static constexpr std::size_t cache_line_bytes = 64;

  struct alignas(cache_line_bytes) node_type {
    u32 next, prev, level;
    u16 free_tags;
    u8 count, wide;
    u16 cum[slots_per_node];
    u8 tags[slots_per_node];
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

  // A row entry holds the ticket and the owner side by side, so a fill reads
  // both from the node's own row instead of making a second, dependent read
  // of loc_[ticket]. 16 entries are 128 bytes.
  struct row_entry {
    u32 ticket;
    owner_id owner;
  };

  // A live ticket's location is the packed (node, tag), top bit clear. A free
  // ticket's is free_bit | the next free ticket (free_bit | list_end ends the
  // list). gen is the ticket's last generation: written when the ticket is
  // allocated, never by release (which is a blind store of location).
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

  struct rest_outcome {
    handle h;
    bool ok;
  };

  static constexpr u32 nil = std::numeric_limits<u32>::max();
  static constexpr u32 ring_size = merge_delay == 0 ? 1U : merge_delay;

  struct level_entry {
    u32 head = nil, tail = nil, total = 0;
    // With has_tail_cache: the tail node's last running total and free-tag
    // mask, packed by pack_tail_cache(), so add() need not read the node.
    u32 cache = 0;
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

  // Slot (0..count-1) holding `tag`.
  [[gnu::always_inline]] static u32 find_tag_slot(
      std::span<const u8, slots_per_node> tags, u32 count, u32 tag) noexcept {
    const __m128i trow =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
    const u32 hits = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(
                         trow, _mm_set1_epi8(static_cast<char>(tag))))) &
                     ((1U << count) - 1);
    assert(hits != 0);  // stale or already-cancelled handle
    return static_cast<u32>(std::countr_zero(hits));
  }
  [[gnu::always_inline]] static void remove_totals_slot(
      std::span<u16, slots_per_node> cum, u32 r, u32 qty) noexcept {
    __m256i row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    row = _mm256_mask_sub_epi16(
        row, static_cast<__mmask16>(static_cast<u32>(all_tags_free) << (r + 1)),
        row, _mm256_set1_epi16(static_cast<short>(qty)));
    _mm256_storeu_si256(
        reinterpret_cast<__m256i*>(cum.data()),
        _mm256_maskz_compress_epi16(static_cast<__mmask16>(~(1U << r)), row));
  }
  // Subtracts `diff` from slot r and every later slot without compressing:
  // amend()'s in-place quantity reduction.
  [[gnu::always_inline]] static void reduce_totals_slot(
      std::span<u16, slots_per_node> cum, u32 r, u32 diff) noexcept {
    __m256i row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    row = _mm256_mask_sub_epi16(
        row, static_cast<__mmask16>(static_cast<u32>(all_tags_free) << r), row,
        _mm256_set1_epi16(static_cast<short>(diff)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(cum.data()), row);
  }
  [[gnu::always_inline]] static void remove_tag_slot(
      std::span<u8, slots_per_node> tags, u32 r) noexcept {
    const __m128i trow =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(tags.data()),
        _mm_maskz_compress_epi8(static_cast<__mmask16>(~(1U << r)), trow));
  }
  [[gnu::always_inline]] static u32 count_at_or_below(
      std::span<const u16, slots_per_node> cum, u32 count, u32 qty) noexcept {
    const __m256i row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    const __m256i q = _mm256_set1_epi16(static_cast<short>(qty));
    return static_cast<u32>(
        std::popcount(static_cast<u32>(_mm256_cmple_epu16_mask(row, q)) &
                      ((1U << count) - 1)));
  }
  // Drops the first k slots and subtracts qty from the rest.
  [[gnu::always_inline]] static void drop_first_k_slots(
      std::span<u16, slots_per_node> cum, std::span<u8, slots_per_node> tags,
      u32 k, u32 qty) noexcept {
    __m256i row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    row = _mm256_subs_epu16(row, _mm256_set1_epi16(static_cast<short>(qty)));
    if (k != 0) {
      const auto keep =
          static_cast<__mmask16>(static_cast<u32>(all_tags_free) << k);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(cum.data()),
                          _mm256_maskz_compress_epi16(keep, row));
      const __m128i trow =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(tags.data()),
                       _mm_maskz_compress_epi8(keep, trow));
    } else {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(cum.data()), row);
    }
  }

  // A wide node's size exceeds u16, so it spans cum[0..1].
  [[nodiscard]] static u32 wide_qty(const node_type& node) noexcept {
    return std::bit_cast<u32>(std::array<u16, 2>{node.cum[0], node.cum[1]});
  }
  static void set_wide_qty(node_type& node, u32 q) noexcept {
    const auto halves = std::bit_cast<std::array<u16, 2>>(q);
    node.cum[0] = halves[0];
    node.cum[1] = halves[1];
  }

  [[nodiscard]] std::span<row_entry, slots_per_node> id_row(
      u32 node_idx) noexcept {
    return std::span<row_entry, slots_per_node>(
        id_rows_.data() + (static_cast<std::size_t>(node_idx) * slots_per_node),
        slots_per_node);
  }

  [[nodiscard]] bool can_add_node() const noexcept {
    return free_head_ != nil || fresh_ < node_capacity;
  }

  [[nodiscard]] static u32 ticket_of(handle h) noexcept {
    return static_cast<u32>(h.value());
  }
  [[nodiscard]] static u32 gen_of(handle h) noexcept {
    return static_cast<u32>(h.value() >> 32);
  }

  // Free tickets are chained through loc_: a free ticket's entry holds the
  // next free one, a live ticket's holds its order's location. Takes the
  // newest free ticket (LIFO) and bumps its generation; a ticket whose
  // generation would pass gen_max is retired (left off the list for good) and
  // the next one tried. Then a never-used ticket, generation 1. Returns false,
  // having changed nothing live, if there is none.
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
  // A blind store: no read of the entry, and the generation is left alone.
  void release_ticket(u32 ticket) noexcept {
    loc_[ticket].location = free_bit | ticket_free_head_;
    ticket_free_head_ = ticket;
  }
  // entry is the row entry read at a filled order's old (node, tag).
  void release_filled(row_entry entry) noexcept { release_ticket(entry.ticket); }

  // Does h name a live order? The ticket was issued, its entry is not on the
  // free list, and the generations agree.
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

  // Records where ticket's order now sits. Writes location only: the
  // generation was set when the ticket was allocated.
  [[nodiscard]] handle make_handle(u32 node_idx, u32 tag, u32 ticket,
                                   u32 gen) noexcept {
    loc_[static_cast<std::size_t>(ticket)].location =
        pack_location(node_idx, tag);
    return handle{(static_cast<u64>(gen) << 32) | ticket};
  }

  // Runs the merge due on this cancel or amend, before resolving its handle.
  void tick_pending_merge() noexcept {
    if constexpr (has_merge && merge_delay > 0) {
      const u32 slot = pend_cursor_ & (ring_size - 1);
      const u32 due = pend_[slot];
      pend_[slot] = nil;
      if (due != nil) {
        node_type& due_node = nodes_[due];
        // ponytail: triggers fixed at half/quarter/eighth full; make it a
        // knob if another is measured.
        if (due_node.count != 0 && !due_node.wide &&
            due_node.count <= merge_trigger_half) {
          merge_node(due, due_node, levels_[due_node.level]);
        }
      }
    }
  }
  // Resolves a live ticket to the (node, tag) it currently names.
  [[nodiscard]] std::pair<u32, u32> resolve(u32 ticket) const noexcept {
    const u32 packed = loc_[static_cast<std::size_t>(ticket)].location;
    assert((packed & free_bit) == 0);
    return {unpack_node(packed), unpack_tag(packed)};
  }

  [[nodiscard]] u32 alloc_node() noexcept {
    if (free_head_ != nil) [[likely]] {
      const u32 i = free_head_;
      free_head_ = nodes_[i].next;
      --free_count_;
      return i;
    }
    assert(fresh_ < node_capacity);
    return static_cast<u32>(fresh_++);
  }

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
      clear_occ(node.level);
    }
    if constexpr (has_tail_cache) {
      if (node.next == nil && node.prev != nil) {
        const node_type& prev_node = nodes_[node.prev];
        level.cache = pack_tail_cache(prev_node.cum[prev_node.count - 1],
                                      prev_node.free_tags);
      }
    }
    // count == 0 marks a freed node; tick_pending_merge() relies on it.
    if constexpr (has_merge && merge_delay > 0) {
      node.count = 0;
    }
    node.next = free_head_;
    free_head_ = idx;
    ++free_count_;
  }

  // Rests `qty` at `level_index` (book * levels_per_book + ladder), or
  // returns ok == false having changed nothing live. `reuse` is the handle to
  // keep (amend; its ticket and generation stay) or default for a new ticket.
  // add_impl()'s asserts are the preconditions. ponytail: level_entry::total
  // is 32-bit; widen it if quantities become base units, not lots.
  [[nodiscard]] rest_outcome rest_order(u32 level_index, u32 qty,
                                        owner_id owner,
                                        handle reuse) noexcept {
    level_entry& level = levels_[level_index];
    const u32 node_idx = level.tail;

    // Would it fit in the tail node?
    u32 count = 0;
    u32 last_total = 0;
    u32 free_tags = 0;
    bool fits_tail = false;
    if (qty <= max_node_total && node_idx != nil) {
      const node_type& node = nodes_[node_idx];
      if constexpr (has_tail_cache) {
        // A wide tail's cache has free_tags == 0, so count comes out full.
        free_tags = unpack_tail_free_tags(level.cache);
        last_total = unpack_tail_total(level.cache);
        count = static_cast<u32>(slots_per_node) -
                static_cast<u32>(std::popcount(free_tags));
      } else {
        // Without the cache, test for a wide tail directly.
        count = node.wide ? static_cast<u32>(slots_per_node) : node.count;
        last_total = node.wide ? 0U : node.cum[count - 1];
        free_tags = node.wide ? 0U : node.free_tags;
      }
      fits_tail = count < slots_per_node && last_total + qty <= max_node_total;
    }

    // Check capacity before changing anything, so a reject leaves no trace.
    // (Allocating a ticket may retire exhausted ones; that is not live state.)
    if (!fits_tail && !can_add_node()) [[unlikely]] {
      return {handle{}, false};
    }
    u32 ticket = ticket_of(reuse);
    u32 gen = gen_of(reuse);
    if (reuse == handle{}) {
      if (!alloc_ticket(ticket, gen)) [[unlikely]] {
        return {handle{}, false};
      }
    }

    level.total += qty;
    total_lots_ += qty;
    if (fits_tail) {
      node_type& node = nodes_[node_idx];
      const u32 tag = static_cast<u32>(std::countr_zero(free_tags));
      free_tags &= free_tags - 1;
      node.cum[count] = static_cast<u16>(last_total + qty);
      node.tags[count] = static_cast<u8>(tag);
      node.count = static_cast<u8>(count + 1);
      node.free_tags = static_cast<u16>(free_tags);
      id_row(node_idx)[tag] = row_entry{ticket, owner};
      if constexpr (has_tail_cache) {
        level.cache = pack_tail_cache(last_total + qty, free_tags);
      }
      return {make_handle(node_idx, tag, ticket, gen), true};
    }
    const u32 m = alloc_node();
    node_type& node = nodes_[m];
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (qty > max_node_total) [[unlikely]] {
      node.wide = 1;
      node.count = 1;
      node.tags[0] = 0;
      node.free_tags = 0;
      set_wide_qty(node, qty);
    } else {
      node.wide = 0;
      node.cum[0] = static_cast<u16>(qty);
      node.tags[0] = 0;
      node.count = 1;
      node.free_tags = all_tags_free_except_0;
    }
    if (node_idx != nil) {
      nodes_[node_idx].next = m;
    } else {
      level.head = m;
      set_occ(level_index);
    }
    level.tail = m;
    id_row(m)[0] = row_entry{ticket, owner};
    if constexpr (has_tail_cache) {
      level.cache =
          node.wide ? 0U : pack_tail_cache(qty, all_tags_free_except_0);
    }
    return {make_handle(m, 0, ticket, gen), true};
  }

  // Cancels the order at (node_idx, tag). The caller has run
  // tick_pending_merge() and decides whether to release the ticket.
  void cancel_located(u32 node_idx, u32 tag) noexcept {
    node_type& node = nodes_[node_idx];
    level_entry& level = levels_[node.level];
    if (node.wide) [[unlikely]] {
      // A wide node holds one order: cancel it whole.
      const u32 qty = wide_qty(node);
      level.total -= qty;
      total_lots_ -= qty;
      drop_node(node_idx, node, level);
      if constexpr (has_merge && merge_delay > 0) {
        ++pend_cursor_;
      }
      return;
    }
    const u32 count = node.count;
    assert(count >= 1 && count <= slots_per_node);
    const u32 r = find_tag_slot(node.tags, count, tag);
    const u32 qty = static_cast<u32>(node.cum[r]) -
                    ((r != 0U) ? static_cast<u32>(node.cum[r - 1]) : 0U);
    remove_totals_slot(node.cum, r, qty);
    remove_tag_slot(node.tags, r);
    node.count = static_cast<u8>(count - 1);
    node.free_tags = static_cast<u16>(node.free_tags | (1U << tag));
    level.total -= qty;
    total_lots_ -= qty;

    if constexpr (has_tail_cache) {
      // Branch-free: a branch on "is this the tail" mispredicts half the time.
      const u32 is_tail = static_cast<u32>(level.tail == node_idx) &
                          static_cast<u32>(count > 1);
      const u32 updated =
          pack_tail_cache(unpack_tail_total(level.cache) - qty, node.free_tags);
      level.cache = (level.cache & (is_tail - 1)) | (updated & (0U - is_tail));
    }

    if (count == 1) {
      drop_node(node_idx, node, level);
      if constexpr (has_merge && merge_delay > 0) {
        ++pend_cursor_;
      }
      return;
    }

    if constexpr (has_merge) {
      const bool trigger = node.count == merge_trigger_half ||
                           node.count == merge_trigger_quarter ||
                           node.count == merge_trigger_eighth;
      if constexpr (merge_delay > 0) {
        if (trigger) {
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
      } else if (trigger) {
        merge_node(node_idx, node, level);
      }
    }
    if constexpr (has_merge && merge_delay > 0) {
      ++pend_cursor_;
    }
  }

  // Appends n to prev, or else prepends it to next, if either has room, and
  // frees n.
  void merge_node(u32 n, node_type& node, level_entry& level) noexcept {
    // n is never wide here: cancel_located() removes a wide node whole.
    assert(!node.wide);
    const u32 count_n = node.count;
    const u32 last_n = node.cum[count_n - 1];
    const u32 p = node.prev;
    if (p != nil && !nodes_[p].wide) {
      node_type& prev_node = nodes_[p];
      const u32 count_p = prev_node.count;
      const u32 last_p = prev_node.cum[count_p - 1];
      if (count_p + count_n <= slots_per_node &&
          last_p + last_n <= max_node_total) {
        for (u32 i = 0; i < count_n; ++i) {
          prev_node.cum[count_p + i] = static_cast<u16>(node.cum[i] + last_p);
          const u32 t = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(prev_node.free_tags)));
          prev_node.free_tags &= prev_node.free_tags - 1;
          prev_node.tags[count_p + i] = static_cast<u8>(t);
          const row_entry entry = id_row(n)[node.tags[i]];
          id_row(p)[t] = entry;
          loc_[static_cast<std::size_t>(entry.ticket)].location =
              pack_location(p, t);
        }
        prev_node.count = static_cast<u8>(count_p + count_n);
        drop_node(n, node, level);
        return;
      }
    }
    const u32 x = node.next;
    if (x != nil && !nodes_[x].wide) {
      node_type& next_node = nodes_[x];
      const u32 count_x = next_node.count;
      const u32 last_x = next_node.cum[count_x - 1];
      if (count_x + count_n <= slots_per_node &&
          last_x + last_n <= max_node_total) {
        for (u32 j = count_x; j-- > 0;) {
          next_node.cum[j + count_n] =
              static_cast<u16>(next_node.cum[j] + last_n);
        }
        std::copy_backward(next_node.tags, next_node.tags + count_x,
                           next_node.tags + count_x + count_n);
        for (u32 i = 0; i < count_n; ++i) {
          next_node.cum[i] = node.cum[i];
          const u32 t = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(next_node.free_tags)));
          next_node.free_tags &= next_node.free_tags - 1;
          next_node.tags[i] = static_cast<u8>(t);
          const row_entry entry = id_row(n)[node.tags[i]];
          id_row(x)[t] = entry;
          loc_[static_cast<std::size_t>(entry.ticket)].location =
              pack_location(x, t);
        }
        next_node.count = static_cast<u8>(count_x + count_n);
        // If x is the tail its cache is stale; refresh it.
        if constexpr (has_tail_cache) {
          if (level.tail == x) {
            level.cache = pack_tail_cache(next_node.cum[next_node.count - 1],
                                          next_node.free_tags);
          }
        }
        drop_node(n, node, level);
      }
    }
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
      const u32 n = level.head;
      node_type& node = nodes_[n];
      if (node.wide) [[unlikely]] {
        // A wide node holds one order: fill it directly.
        const auto ids = id_row(n);
        const u32 wq = wide_qty(node);
        const u32 taken = remaining < wq ? remaining : wq;
        fill(ids[0].ticket, ids[0].owner, taken, price, wq - taken);
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken == wq) {
          release_filled(ids[0]);
          drop_node(n, node, level);
        } else {
          set_wide_qty(
              node,
              wq - taken);  // stays wide even though the remainder now fits u16
        }
        continue;
      }
      const auto ids = id_row(n);
      const u32 count = node.count;
      assert(count >= 1 && count <= slots_per_node);
      const u32 total = node.cum[count - 1];
      if (remaining >= total) {
        u32 prev = 0;
        for (u32 i = 0; i < count; ++i) {
          const u32 e = node.cum[i];
          fill(ids[node.tags[i]].ticket, ids[node.tags[i]].owner, e - prev, price, 0);
          release_filled(ids[node.tags[i]]);
          prev = e;
        }
        remaining -= total;
        level.total -= total;
        total_lots_ -= total;
        drop_node(n, node, level);
      } else {
        const u32 k = count_at_or_below(node.cum, count, remaining);
        u32 prev = 0;
        for (u32 i = 0; i < k; ++i) {
          const u32 e = node.cum[i];
          fill(ids[node.tags[i]].ticket, ids[node.tags[i]].owner, e - prev, price, 0);
          release_filled(ids[node.tags[i]]);
          node.free_tags =
              static_cast<u16>(node.free_tags | (1U << node.tags[i]));
          prev = e;
        }
        const u32 rem = remaining - prev;
        if (rem != 0) {
          const u32 leaves = (node.cum[k] - prev) - rem;
          fill(ids[node.tags[k]].ticket, ids[node.tags[k]].owner, rem, price, leaves);
        }
        drop_first_k_slots(node.cum, node.tags, k, remaining);
        if (k != 0) {
          node.count = static_cast<u8>(count - k);
        }
        if constexpr (has_tail_cache) {
          if (level.tail == n) {
            level.cache = pack_tail_cache(total - remaining, node.free_tags);
          }
        }
        level.total -= remaining;
        total_lots_ -= remaining;
        remaining = 0;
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

  std::pmr::vector<node_type> nodes_;
  std::pmr::vector<row_entry> id_rows_;
  std::pmr::vector<ticket_entry> loc_;
  std::vector<level_entry> levels_;
  std::vector<u64> occ_;
  u32 free_head_ = nil;
  std::size_t free_count_ = 0;  // nodes chained from free_head_
  std::size_t fresh_ = 0;
  u32 ticket_free_head_ = list_end;
  std::size_t fresh_tickets_ = 0;  // tickets ever issued: loc_[0..) are valid
  u32 instrument_count_;
  u64 total_lots_ = 0;
  // Deferred-merge ring: nodes due to merge merge_delay cancels from now.
  std::array<u32, ring_size> pend_{};
  u32 pend_cursor_ = 0;
};

}  // namespace lob
