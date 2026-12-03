// lob/rt16_books.hpp -- rt16td: a SET of books sharing one node pool and one ID
// table (a shared pool keeps hot memory dense; one table finds an order from
// its id alone). docs/design.md section 3, docs/findings.md runs 9, 10, 12, 14.
//
// Orders at a price level live in 64-byte nodes, up to 16 per node, each a row
// of RUNNING TOTALS (cumulative size, not each order's own size) plus a
// parallel TAG (0-15) row; a handle names a node and a tag, not a slot
// position, so a compress never changes it. Sizes 5, 3, 10 added in order: cum
// = 5, 8, 18. Matching 6 walks to the first entry >= 6 (8): order 1 fills in
// full, order 2 for 1 of 3, leaving { 2, 10 }. Cancelling subtracts the
// cancelled size from every later entry and removes its slot (AVX-512
// masked-subtract + compress).
//
// An order above 65,535 lots gets a node to itself, flagged WIDE, its size
// packed as a 32-bit value into cum[0..1]. Identity lives in a second row per
// node, off the hot line; an optional ID TABLE maps order_id straight to (node,
// tag) when id_table is on -- ids must be dense, unique among live orders and
// below id_capacity; mapping a sparse exchange id into that range is the
// caller's job.
//
// KNOBS (rt16_config): order_id -- the fill type, and the ID table's index when
// id_table is on. levels_per_book -- price levels per book. tail_cache --
// mirrors the tail node by the level so add() need not read it. id_table --
// order_id -> (node, tag), read on every cancel, so a merged-away order is
// still found. merge -- pour a sparse node into a neighbour on cancel (requires
// id_table). merge_delay -- 0 merges immediately; a power-of-two N defers it N
// cancels.
//
// HANDLE VALIDITY: with id_table, the handle is the order_id, stable for life
// (cancel() always re-resolves through the table first, even across a merge).
// Without id_table it encodes (node, tag) directly and never goes stale, since
// nothing then ever moves an order between nodes.
//
// THREAD SAFETY: none -- single-writer. MOVED-FROM: pmr vectors go stale; may
// only be destroyed or reassigned. MEASURED: beats "classic" on churned,
// many-book workloads, but the lead tracks clock speed vs memory latency, not
// the design alone -- profile before relying on this over classic. REQUIRES:
// AVX-512 BW, VL, VBMI2; GCC 16+ -std=c++26 -fcontracts; Linux primary.
#pragma once

#ifndef __cpp_contracts
#error "lob/rt16_books.hpp needs GCC 16 or later with -std=c++26 -fcontracts"
#endif

#if !defined(__AVX512BW__) || !defined(__AVX512VL__) || \
    !defined(__AVX512VBMI2__)
#error \
    "lob/rt16_books.hpp requires AVX-512 BW, VL and VBMI2 -- compile with " \
       "-mavx512bw -mavx512vl -mavx512vbmi2 (or an -march= that implies them, e.g. icelake-server)"
#endif

#include <immintrin.h>

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <span>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

namespace detail {

// Anonymous mmap rounded up to 2 MiB with a THP hint; off Linux, forwards to
// new_delete_resource().
class huge_page_memory_resource final : public std::pmr::memory_resource {
  static constexpr std::size_t huge_page_size = std::size_t{1} << 21;
  void* do_allocate(std::size_t bytes,
                    [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    std::size_t sz = (bytes + huge_page_size - 1) & ~(huge_page_size - 1);
    void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) std::abort();  // storage allocation failure aborts
    madvise(p, sz, MADV_HUGEPAGE);
    return p;
#else
    return std::pmr::new_delete_resource()->allocate(bytes, align);
#endif
  }
  void do_deallocate(void* p, std::size_t bytes,
                     [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    munmap(p, (bytes + huge_page_size - 1) & ~(huge_page_size - 1));
#else
    std::pmr::new_delete_resource()->deallocate(p, bytes, align);
#endif
  }
  [[nodiscard]] bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};

}  // namespace detail

[[nodiscard]] inline std::pmr::memory_resource& huge_page_resource() noexcept {
  static detail::huge_page_memory_resource instance;
  return instance;
}

template <class C>
concept rt16_config =
    std::unsigned_integral<typename C::order_id> &&
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::tail_cache } -> std::convertible_to<bool>;
      { C::id_table } -> std::convertible_to<bool>;
      { C::merge } -> std::convertible_to<bool>;
      { C::merge_delay } -> std::convertible_to<std::uint32_t>;
    } && C::levels_per_book > 0 && (C::id_table || !C::merge) &&
    (C::merge_delay == 0 ||
     std::has_single_bit(static_cast<std::uint32_t>(C::merge_delay)));

struct rt16_default_config {
  using order_id = std::uint32_t;
  static constexpr std::uint32_t levels_per_book = 128;
  static constexpr bool tail_cache = true;
  static constexpr bool id_table = true;
  static constexpr bool merge = true;
  static constexpr std::uint32_t merge_delay = 8;
};
static_assert(rt16_config<rt16_default_config>);

template <rt16_config Config = rt16_default_config>
class rt16_books {
 private:
  using u8 = std::uint8_t;
  using u16 = std::uint16_t;
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;

 public:
  using config = Config;
  using order_id = Config::order_id;

  static constexpr u32 levels_per_book = Config::levels_per_book;
  static constexpr bool has_tail_cache = Config::tail_cache;
  static constexpr bool has_id_table = Config::id_table;
  static constexpr bool has_merge = Config::merge;
  static constexpr u32 merge_delay = Config::merge_delay;
  static constexpr std::size_t slots_per_node = 16;
  static constexpr std::size_t max_nodes =
      std::size_t{1} << (std::numeric_limits<u32>::digits -
                         static_cast<u32>(std::countr_zero(slots_per_node)));
  static constexpr u32 max_order_quantity = std::numeric_limits<u32>::max();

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

  // node_capacity sized generously; id_capacity one more than the largest
  // order_id ever add()ed.
  // clang-format off
  rt16_books(u32 num_books, std::size_t node_capacity,
             std::size_t id_capacity = 0,
             std::pmr::memory_resource& memory = huge_page_resource())
      pre(num_books > 0)
      pre(node_capacity > 0 && node_capacity <= max_nodes)
      pre(!has_id_table || id_capacity > 0)
      // clang-format on
      : nodes_(node_capacity, &memory),
        id_rows_(node_capacity * slots_per_node, &memory),
        loc_(id_capacity, &memory),

        node_capacity_(node_capacity),
        id_capacity_(id_capacity),
        num_books_(num_books) {
    levels_.assign(static_cast<std::size_t>(num_books) * levels_per_book,
                   level_entry{});
    occ_.assign(static_cast<std::size_t>(num_books) * words_per_book_, 0);
    if constexpr (has_merge && merge_delay > 0) {
      pend_.fill(nil);
    }
  }

  rt16_books(const rt16_books&) = delete;
  rt16_books& operator=(const rt16_books&) = delete;
  rt16_books(rt16_books&&) = default;
  rt16_books& operator=(rt16_books&&) = default;
  ~rt16_books() = default;

  // An add into a non-full tail node needs no node, so this is conservative.
  [[nodiscard]] bool can_add() const noexcept {
    return free_head_ != nil || fresh_ < node_capacity_;
  }

  // Resting order at price level `level_index` (book_index * levels_per_book +
  // price).
  // clang-format off
  [[nodiscard]] handle add(u32 level_index, u32 qty, order_id id) noexcept
      pre(level_index < levels_.size())
      // ponytail: level_entry::total is 32-bit; widen it if quantities become base units, not lots
      pre(qty <= std::numeric_limits<u32>::max() - levels_[level_index].total)
      pre(qty >= 1 && qty <= max_order_quantity)
      pre(!has_id_table || static_cast<std::size_t>(id) < id_capacity_)
      pre(can_add())
  // clang-format on
  {
    level_entry& level = levels_[level_index];
    u32 const node_idx = level.tail;
    level.total += qty;
    total_lots_ += qty;
    // An oversize order never appends to an existing tail node: it always takes
    // a fresh one.
    if (qty <= max_node_total && node_idx != nil) {
      node_type& node = nodes_[node_idx];
      u32 count;
      u32 last_total;
      u32 free_tags;
      if constexpr (has_tail_cache) {
        // A wide tail node's cache has free_tags == 0, which alone makes count
        // == slots_per_node.
        free_tags = unpack_tail_free_tags(level.cache);
        last_total = unpack_tail_total(level.cache);
        count = static_cast<u32>(slots_per_node) -
                static_cast<u32>(std::popcount(free_tags));
      } else {
        // Without the cache, a wide tail node must be tested explicitly.
        count = node.wide ? static_cast<u32>(slots_per_node) : node.count;
        last_total = node.wide ? 0U : node.cum[count - 1];
        free_tags = node.wide ? 0U : node.free_tags;
      }
      if (count < slots_per_node && last_total + qty <= max_node_total) {
        u32 const tag = static_cast<u32>(std::countr_zero(free_tags));
        free_tags &= free_tags - 1;
        node.cum[count] = static_cast<u16>(last_total + qty);
        node.tags[count] = static_cast<u8>(tag);
        node.count = static_cast<u8>(count + 1);
        node.free_tags = static_cast<u16>(free_tags);
        id_row(node_idx)[tag] = id;
        if constexpr (has_tail_cache) {
          level.cache = pack_tail_cache(last_total + qty, free_tags);
        }
        return make_handle(node_idx, tag, id);
      }
    }
    u32 const m = alloc_node();
    node_type& node = nodes_[m];
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (qty > max_node_total) {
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
    id_row(m)[0] = id;
    if constexpr (has_tail_cache) {
      level.cache =
          node.wide ? 0U : pack_tail_cache(qty, all_tags_free_except_0);
    }
    return make_handle(m, 0, id);
  }

  // Cancel the order named by `h`, a handle add() returned and not already
  // cancelled or filled.
  void cancel(handle h) noexcept {
    if constexpr (has_merge && merge_delay > 0) {
      // A due merge runs before this cancel's own lookup; due_node.count == 0
      // marks a node freed.
      u32 const slot = pend_cursor_ & (ring_size - 1);
      u32 const due = pend_[slot];
      pend_[slot] = nil;
      if (due != nil) {
        node_type& due_node = nodes_[due];
        // ponytail: triggers fixed at half/quarter/eighth full; make it a knob
        // if another is measured.
        if (due_node.count != 0 && !due_node.wide &&
            due_node.count <= merge_trigger_half) {
          merge_node(due, due_node, levels_[due_node.level]);
        }
      }
    }
    u32 node_idx;
    u32 tag;
    if constexpr (has_id_table) {
      u32 const packed = loc_[static_cast<std::size_t>(h.value())];
      node_idx = unpack_node(packed);
      tag = unpack_tag(packed);
    } else {
      u32 const packed = static_cast<u32>(h.value());
      node_idx = unpack_node(packed);
      tag = unpack_tag(packed);
    }
    node_type& node = nodes_[node_idx];
    level_entry& level = levels_[node.level];
    if (node.wide) [[unlikely]] {
      // Wide node: a single oversize order, cancelled whole (not the per-slot
      // SIMD work below).
      u32 const qty = wide_qty(node);
      level.total -= qty;
      total_lots_ -= qty;
      drop_node(node_idx, node, level);
      if constexpr (has_merge && merge_delay > 0) {
        ++pend_cursor_;
      }
      return;
    }
    u32 const count = node.count;
    contract_assert(count >= 1 && count <= slots_per_node);
    u32 const r = find_tag_slot(node.tags, count, tag);
    u32 const qty = static_cast<u32>(node.cum[r]) -
                    ((r != 0U) ? static_cast<u32>(node.cum[r - 1]) : 0U);
    remove_totals_slot(node.cum, r, qty);
    remove_tag_slot(node.tags, r);
    node.count = static_cast<u8>(count - 1);
    node.free_tags = static_cast<u16>(node.free_tags | (1U << tag));
    level.total -= qty;
    total_lots_ -= qty;

    if constexpr (has_tail_cache) {
      // Branch-free: "was this node the tail" mispredicts about as often as
      // not.
      u32 const is_tail = static_cast<u32>(level.tail == node_idx) &
                          static_cast<u32>(count > 1);
      u32 const updated =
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
      bool const trigger = node.count == merge_trigger_half ||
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

  // Fills up to qty resting lots of `book`, price-time priority; returns the
  // quantity filled.
  // clang-format off
  template <class Fill>
    requires std::invocable<Fill&, order_id, u32>
  // NOLINTNEXTLINE(bugprone-exception-escape): a throwing fill is fatal by design
  u32 match(u32 book, u32 qty, Fill&& fill) noexcept pre(book < num_books_) {
    // clang-format on
    u32 remaining = qty;
    while (remaining != 0) {
      u32 const g = best_level(book);
      if (g == nil) {
        break;
      }
      level_entry& level = levels_[g];
      u32 const n = level.head;
      node_type& node = nodes_[n];
      if (node.wide) [[unlikely]] {
        // Wide node: a single oversize order, filled directly (not the per-slot
        // SIMD work below).
        auto const ids = id_row(n);
        u32 const wq = wide_qty(node);
        u32 const taken = remaining < wq ? remaining : wq;
        fill(ids[0], taken);
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken == wq) {
          drop_node(n, node, level);
        } else {
          set_wide_qty(
              node,
              wq - taken);  // stays wide even though the remainder now fits u16
        }
        continue;
      }
      auto const ids = id_row(n);
      u32 const count = node.count;
      contract_assert(count >= 1 && count <= slots_per_node);
      u32 const total = node.cum[count - 1];
      if (remaining >= total) {
        u32 prev = 0;
        for (u32 i = 0; i < count; ++i) {
          u32 const e = node.cum[i];
          fill(ids[node.tags[i]], e - prev);
          prev = e;
        }
        remaining -= total;
        level.total -= total;
        total_lots_ -= total;
        drop_node(n, node, level);
      } else {
        u32 const k = count_at_or_below(node.cum, count, remaining);
        u32 prev = 0;
        for (u32 i = 0; i < k; ++i) {
          u32 const e = node.cum[i];
          fill(ids[node.tags[i]], e - prev);
          node.free_tags =
              static_cast<u16>(node.free_tags | (1U << node.tags[i]));
          prev = e;
        }
        u32 const rem = remaining - prev;
        if (rem != 0) {
          fill(ids[node.tags[k]], rem);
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

  // Stage 1, ~8 messages before the matching cancel(): prefetches the ID table
  // slot (on) or node (off).
  void prefetch_cancel(handle h) const noexcept {
    if constexpr (has_id_table) {
      _mm_prefetch(reinterpret_cast<const char*>(
                       &loc_[static_cast<std::size_t>(h.value())]),
                   _MM_HINT_T0);
    } else {
      _mm_prefetch(reinterpret_cast<const char*>(
                       &nodes_[unpack_node(static_cast<u32>(h.value()))]),
                   _MM_HINT_T0);
    }
  }
  // Stage 2, ~4 messages later: with id_table, prefetches the node the stage-1
  // read landed by now.
  void prefetch_cancel_stage2([[maybe_unused]] handle h) const noexcept {
    if constexpr (has_id_table) {
      _mm_prefetch(
          reinterpret_cast<const char*>(
              &nodes_[unpack_node(loc_[static_cast<std::size_t>(h.value())])]),
          _MM_HINT_T0);
    }
  }

  [[nodiscard]] u64 resting_lots() const noexcept { return total_lots_; }
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  [[nodiscard]] std::size_t memory_bytes() const noexcept {
    std::size_t bytes = (fresh_ * sizeof(node_type)) +
                        (fresh_ * slots_per_node * sizeof(order_id));
    if constexpr (has_id_table) {
      bytes += loc_.size() * sizeof(u32);
    }
    return bytes;
  }

 private:
  // tag_bits/tag_mask derive from slots_per_node (16 slots -> 4 bits -> mask
  // 15).
  static constexpr u32 tag_bits =
      static_cast<u32>(std::countr_zero(slots_per_node));
  static constexpr u32 tag_mask = static_cast<u32>(slots_per_node) - 1;
  static constexpr u32 max_node_total = std::numeric_limits<u16>::max();
  // One bit per slot: all tags free, and all free except tag 0 (a fresh node's
  // first order).
  static constexpr u16 all_tags_free =
      static_cast<u16>((u32{1} << slots_per_node) - 1);
  static constexpr u16 all_tags_free_except_0 =
      static_cast<u16>(all_tags_free & ~u16{1});
  static constexpr u32 tail_cache_shift = std::numeric_limits<u16>::digits;
  static constexpr u32 bits_per_word = std::numeric_limits<u64>::digits;
  static constexpr u32 merge_trigger_half =
      static_cast<u32>(slots_per_node) / 2;
  static constexpr u32 merge_trigger_quarter =
      static_cast<u32>(slots_per_node) / 4;
  static constexpr u32 merge_trigger_eighth =
      static_cast<u32>(slots_per_node) /
      8;  // NOLINT(readability-magic-numbers): the "eighth" in
          // the name is the constant's own documentation

  static constexpr std::size_t cache_line_bytes = 64;

  struct alignas(cache_line_bytes) node_type {
    u32 next, prev, level;
    u16 free_tags;
    u8 count, wide;
    u16 cum[slots_per_node];
    u8 tags[slots_per_node];
  };
  static_assert(sizeof(node_type) == cache_line_bytes,
                "rt16_books: node must be exactly one 64-byte cache line");
  static_assert(alignof(node_type) == cache_line_bytes,
                "rt16_books: node must be cache-line aligned");
  static_assert(std::has_single_bit(slots_per_node),
                "rt16_books: slots_per_node must be a power of two");
  static_assert(slots_per_node ==
                    static_cast<std::size_t>(std::numeric_limits<u16>::digits),
                "rt16_books: slots_per_node must equal the free-tag mask's bit "
                "width (u16 free_tags, one bit per slot)");

  static constexpr u32 nil = std::numeric_limits<u32>::max();
  static constexpr u32 ring_size = merge_delay == 0 ? 1U : merge_delay;

  struct level_entry {
    u32 head = nil, tail = nil, total = 0;
    // Meaningful only when has_tail_cache: the tail node's last running total
    // and free-tag mask, packed by pack_tail_cache() -- mirrors the tail node
    // so add() can skip reading it.
    u32 cache = 0;
  };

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

  // Index of the slot in `tags` (0..count-1) whose tag equals `tag`.
  [[gnu::always_inline]] static u32 find_tag_slot(
      std::span<const u8, slots_per_node> tags, u32 count, u32 tag) noexcept {
    __m128i const trow =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
    u32 const hits = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(
                         trow, _mm_set1_epi8(static_cast<char>(tag))))) &
                     ((1U << count) - 1);
    contract_assert(hits != 0);  // stale or already-cancelled handle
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
  [[gnu::always_inline]] static void remove_tag_slot(
      std::span<u8, slots_per_node> tags, u32 r) noexcept {
    __m128i const trow =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(tags.data()),
        _mm_maskz_compress_epi8(static_cast<__mmask16>(~(1U << r)), trow));
  }
  [[gnu::always_inline]] static u32 count_at_or_below(
      std::span<const u16, slots_per_node> cum, u32 count, u32 qty) noexcept {
    __m256i const row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    __m256i const q = _mm256_set1_epi16(static_cast<short>(qty));
    return static_cast<u32>(
        std::popcount(static_cast<u32>(_mm256_cmple_epu16_mask(row, q)) &
                      ((1U << count) - 1)));
  }
  // Drops the first k slots, subtracting qty from every survivor; k == 0 drops
  // nothing.
  [[gnu::always_inline]] static void drop_first_k_slots(
      std::span<u16, slots_per_node> cum, std::span<u8, slots_per_node> tags,
      u32 k, u32 qty) noexcept {
    __m256i row =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cum.data()));
    row = _mm256_subs_epu16(row, _mm256_set1_epi16(static_cast<short>(qty)));
    if (k != 0) {
      auto const keep =
          static_cast<__mmask16>(static_cast<u32>(all_tags_free) << k);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(cum.data()),
                          _mm256_maskz_compress_epi16(keep, row));
      __m128i const trow =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags.data()));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(tags.data()),
                       _mm_maskz_compress_epi8(keep, trow));
    } else {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(cum.data()), row);
    }
  }

  // A wide node's size doesn't fit the u16 running-total row, so it's packed
  // into cum[0..1].
  [[nodiscard]] static u32 wide_qty(const node_type& node) noexcept {
    u32 q;
    std::memcpy(&q, node.cum, sizeof(q));
    return q;
  }
  static void set_wide_qty(node_type& node, u32 q) noexcept {
    std::memcpy(node.cum, &q, sizeof(q));
  }

  [[nodiscard]] std::span<order_id, slots_per_node> id_row(
      u32 node_idx) noexcept {
    return std::span<order_id, slots_per_node>(
        id_rows_.data() + (static_cast<std::size_t>(node_idx) * slots_per_node),
        slots_per_node);
  }

  [[nodiscard]] handle make_handle(u32 node_idx, u32 tag,
                                   order_id id) noexcept {
    u32 const packed = pack_location(node_idx, tag);
    if constexpr (has_id_table) {
      loc_[static_cast<std::size_t>(id)] = packed;
      return handle{static_cast<u64>(id)};
    } else {
      (void)id;
      return handle{static_cast<u64>(packed)};
    }
  }

  [[nodiscard]] u32 alloc_node() noexcept {
    if (free_head_ != nil) {
      u32 const i = free_head_;
      free_head_ = nodes_[i].next;
      return i;
    }
    contract_assert(fresh_ < node_capacity_);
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
        node_type const& prev_node = nodes_[node.prev];
        level.cache = pack_tail_cache(prev_node.cum[prev_node.count - 1],
                                      prev_node.free_tags);
      }
    }
    // Freed-node marker: merge_node()'s drop doesn't touch count, so set it
    // here too.
    if constexpr (has_merge && merge_delay > 0) {
      node.count = 0;
    }
    node.next = free_head_;
    free_head_ = idx;
  }

  // Append n into prev, or else prepend it into next, when either has room;
  // freed on success.
  void merge_node(u32 n, node_type& node, level_entry& level) noexcept {
    // n is never wide here: cancel() removes a wide node whole.
    contract_assert(!node.wide);
    u32 const count_n = node.count;
    u32 const last_n = node.cum[count_n - 1];
    u32 const p = node.prev;
    if (p != nil && !nodes_[p].wide) {
      node_type& prev_node = nodes_[p];
      u32 const count_p = prev_node.count;
      u32 const last_p = prev_node.cum[count_p - 1];
      if (count_p + count_n <= slots_per_node &&
          last_p + last_n <= max_node_total) {
        for (u32 i = 0; i < count_n; ++i) {
          prev_node.cum[count_p + i] = static_cast<u16>(node.cum[i] + last_p);
          u32 const t = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(prev_node.free_tags)));
          prev_node.free_tags &= prev_node.free_tags - 1;
          prev_node.tags[count_p + i] = static_cast<u8>(t);
          order_id const ident = id_row(n)[node.tags[i]];
          id_row(p)[t] = ident;
          loc_[static_cast<std::size_t>(ident)] = pack_location(p, t);
        }
        prev_node.count = static_cast<u8>(count_p + count_n);
        drop_node(n, node, level);
        return;
      }
    }
    u32 const x = node.next;
    if (x != nil && !nodes_[x].wide) {
      node_type& next_node = nodes_[x];
      u32 const count_x = next_node.count;
      u32 const last_x = next_node.cum[count_x - 1];
      if (count_x + count_n <= slots_per_node &&
          last_x + last_n <= max_node_total) {
        for (u32 j = count_x; j-- > 0;) {
          next_node.cum[j + count_n] =
              static_cast<u16>(next_node.cum[j] + last_n);
        }
        std::memmove(next_node.tags + count_n, next_node.tags, count_x);
        for (u32 i = 0; i < count_n; ++i) {
          next_node.cum[i] = node.cum[i];
          u32 const t = static_cast<u32>(
              std::countr_zero(static_cast<unsigned>(next_node.free_tags)));
          next_node.free_tags &= next_node.free_tags - 1;
          next_node.tags[i] = static_cast<u8>(t);
          order_id const ident = id_row(n)[node.tags[i]];
          id_row(x)[t] = ident;
          loc_[static_cast<std::size_t>(ident)] = pack_location(x, t);
        }
        next_node.count = static_cast<u8>(count_x + count_n);
        // x may be the tail; its last total and free-tag mask just changed, so
        // refresh the cache.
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
    u32 const book = level_index / levels_per_book;
    u32 const local = level_index % levels_per_book;
    occ_[(static_cast<std::size_t>(book) * words_per_book_) +
         (local / bits_per_word)] |= u64{1} << (local % bits_per_word);
  }
  void clear_occ(u32 level_index) noexcept {
    u32 const book = level_index / levels_per_book;
    u32 const local = level_index % levels_per_book;
    occ_[(static_cast<std::size_t>(book) * words_per_book_) +
         (local / bits_per_word)] &= ~(u64{1} << (local % bits_per_word));
  }
  [[nodiscard]] u32 best_level(u32 book) const noexcept {
    u32 const base = book * words_per_book_;
    for (u32 w = 0; w < words_per_book_; ++w) {
      u64 const word = occ_[base + w];
      if (word != 0) {
        return (book * levels_per_book) + (w * bits_per_word) +
               static_cast<u32>(std::countr_zero(word));
      }
    }
    return nil;
  }

  std::pmr::vector<node_type> nodes_;
  std::pmr::vector<order_id> id_rows_;
  std::pmr::vector<u32> loc_;  // only meaningful when has_id_table
  std::vector<level_entry> levels_;
  std::vector<u64> occ_;
  u32 words_per_book_{(levels_per_book + bits_per_word - 1) / bits_per_word};
  u32 free_head_ = nil;
  std::size_t fresh_ = 0;
  std::size_t node_capacity_;
  std::size_t id_capacity_;  // only meaningful when has_id_table; bounds
                             // add()'s id precondition
  u32 num_books_;            // bounds match()'s book precondition
  u64 total_lots_ = 0;
  // Deferred-merge ring: node indices awaiting their merge, each due
  // merge_delay cancels later.
  std::array<u32, ring_size> pend_{};
  u32 pend_cursor_ = 0;
};

}  // namespace lob
