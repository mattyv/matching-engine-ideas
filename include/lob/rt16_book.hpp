// lob/rt16_book.hpp - rt16td (running totals, tail cache, ID table, deferred merging), a
// header-only C++26 library with contracts. docs/design.md section 3, docs/findings.md runs
// 9, 10, 12, 14.
//
// A price level's orders live in 64-byte nodes, up to 16 orders each. A node keeps a row of
// RUNNING TOTALS -- cumulative size up to and including each order in queue order, not each
// order's own size. Three orders of sizes 5, 3, 10, added in that order:
//     sizes:          5    3    10
//     cum (stored):   5    8    18
// Matching 6 lots walks the row to the first entry >= 6 (8): the first order fills in full, the
// second for 1 of its 3 lots, leaving { 2, 10 }. Cancelling subtracts the cancelled size from
// every later entry and removes its slot (AVX-512 masked-subtract + compress; see cancel()). Each
// slot has a TAG (0-15) in a parallel row; a handle names a node and a tag, not a slot position,
// so a compress never changes an order's handle.
//
// An order above 65,535 lots gets a node to itself, flagged WIDE, holding that one order's size
// as a 32-bit value packed into cum[0..1]. Continuing the example above: orders 30,000, 30,000,
// 10,000 fill one node (cum 30000, 60000, 70000); a further 30,000 would push the running total
// past 65,535 and starts a new node; an order of 100,000 gets its own wide node instead.
//
// NODE (one 64-byte cache line):
//     struct node {
//       u32 next, prev, level;   // 12  the level's node list, and which level this node is in
//       u16 free_tags;           //  2  one bit per unused tag
//       u8  count, wide;         //  2  live orders in this node; wide: node holds one oversize
//                                //     order (count==1, tags[0]==0, free_tags==0, size in cum[0..1])
//       u16 cum[16];             // 32  running totals, in queue order
//       u8  tags[16];            // 16  this slot's tag, in the same order
//     };                         // 64 bytes, cache-line aligned
// Order identity lives in a second row per node, off the hot line; an optional ID TABLE maps an
// order_id straight to (node, tag) when id_table is on -- ids must be dense, unique among live
// orders and below id_capacity; mapping a sparse exchange id into that range is the caller's job.
//
// KNOBS (rt16_config): order_id -- fill type, and the ID table's index when id_table is on.
// storage -- node/row/table memory source (see rt16_storage below). levels_per_book -- price
// levels per book. tail_cache -- mirrors the tail node's state by the level so add() need not
// read it. id_table -- order_id -> (node, tag), read on every cancel, so a merged-away order is
// still found. merge -- pour a sparse node into a neighbour on cancel (requires id_table).
// merge_delay -- 0 merges immediately; a power-of-two N defers it N cancels, in a ring of N.
//
// HANDLE VALIDITY: with id_table, the handle is the order_id itself, stable for the order's whole
// life, including across a merge, because cancel() always re-resolves through the table first.
// Without id_table the handle encodes (node, tag) directly and never goes stale, precisely
// because nothing ever moves an order between nodes (why merge requires id_table).
//
// THREAD SAFETY: none -- single-writer, no locking or atomics. MOVED-FROM: storages are empty;
// may only be destroyed or assigned to. MEASURED: rt16-family designs beat "classic" on churned,
// many-book workloads, but the lead tracks clock speed vs memory latency, not the design alone
// (findings.md runs 12, 14) -- profile on target hardware before committing to this over classic.
// REQUIRES: AVX-512 BW, VL, VBMI2; GCC 16+ with -std=c++26 -fcontracts; Linux primary.
#pragma once

#if !defined(__cpp_contracts)
#error "lob/rt16_book.hpp needs GCC 16 or later with -std=c++26 -fcontracts"
#endif

#if !defined(__AVX512BW__) || !defined(__AVX512VL__) || !defined(__AVX512VBMI2__)
#error "lob/rt16_book.hpp requires AVX-512 BW, VL and VBMI2 -- compile with " \
       "-mavx512bw -mavx512vl -mavx512vbmi2 (or an -march= that implies them, e.g. icelake-server)"
#endif

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>
#include <immintrin.h>

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

// ================================================================= storage
// Constructible from (byte_count, pre_touch); data() returns void*/const void*, bytes() the
// reserved size. Move-only, like rt16_default_storage below (rt16_book is movable only if
// Config::storage is); construction/destruction are cold-path, never on add/cancel/match. Memory
// must be zero-initialised: add()/cancel()/match() load/store whole node rows with SIMD, so a
// node whose count, cum[] or tags[] start out as garbage corrupts the book immediately.
template <class S>
concept rt16_storage = std::is_nothrow_destructible_v<S> && requires(S& s, const S& cs, std::size_t n, bool touch) {
  S(n, touch);
  { s.data() } -> std::same_as<void*>;
  { cs.data() } -> std::same_as<const void*>;
  { cs.bytes() } -> std::convertible_to<std::size_t>;
};

// Default arena, rounded up to a 2 MiB boundary. Linux: anonymous mmap (zero-filled, page-aligned
// -- madvise(MADV_HUGEPAGE) needs that, unlike a 64-byte-aligned aligned_alloc address, which it
// would reject with EINVAL); pre_touch then faults every page in now instead of on first touch.
// Elsewhere: std::aligned_alloc + memset, always zero regardless of pre_touch.
class rt16_default_storage {
 public:
  rt16_default_storage() noexcept = default;
  rt16_default_storage(std::size_t byte_count, bool pre_touch) noexcept { init(byte_count, pre_touch); }
  rt16_default_storage(const rt16_default_storage&) = delete;
  rt16_default_storage& operator=(const rt16_default_storage&) = delete;
  rt16_default_storage(rt16_default_storage&& other) noexcept : ptr_(other.ptr_), bytes_(other.bytes_) {
    other.ptr_ = nullptr;
    other.bytes_ = 0;
  }
  rt16_default_storage& operator=(rt16_default_storage&& other) noexcept {
    if (this != &other) {
      release();
      ptr_ = other.ptr_;
      bytes_ = other.bytes_;
      other.ptr_ = nullptr;
      other.bytes_ = 0;
    }
    return *this;
  }
  ~rt16_default_storage() { release(); }

  [[nodiscard]] void* data() noexcept { return ptr_; }
  [[nodiscard]] const void* data() const noexcept { return ptr_; }
  [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }

 private:
  static constexpr std::size_t huge_page_size = std::size_t{1} << 21;  // 2 MiB
  static constexpr std::size_t page_size = std::size_t{1} << 12;       // 4 KiB

#ifdef __linux__
  void init(std::size_t requested, bool pre_touch) noexcept {
    if (requested == 0) return;
    bytes_ = (requested + huge_page_size - 1) & ~(huge_page_size - 1);
    void* region = mmap(nullptr, bytes_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) std::abort();  // storage allocation failure aborts
    ptr_ = region;
    madvise(ptr_, bytes_, MADV_HUGEPAGE);
    if (pre_touch) {
      // Already zero-filled by mmap; this only faults every page in now rather than on first touch.
      for (std::size_t off = 0; off < bytes_; off += page_size) static_cast<volatile unsigned char*>(ptr_)[off] = 0;
    }
  }
  void release() noexcept {
    if (ptr_ != nullptr) {
      munmap(ptr_, bytes_);
      ptr_ = nullptr;
    }
  }
#else
  void init(std::size_t requested, bool) noexcept {
    if (requested == 0) return;
    bytes_ = (requested + huge_page_size - 1) & ~(huge_page_size - 1);
    ptr_ = std::aligned_alloc(huge_page_size, bytes_);
    if (ptr_ == nullptr) std::abort();  // storage allocation failure aborts
    std::memset(ptr_, 0, bytes_);  // never indeterminate -- see the zero-fill requirement above
  }
  void release() noexcept {
    if (ptr_ != nullptr) {
      std::free(ptr_);
      ptr_ = nullptr;
    }
  }
#endif

  void* ptr_ = nullptr;
  std::size_t bytes_ = 0;
};
static_assert(rt16_storage<rt16_default_storage>);

// ================================================================== config
// The one type users specialise rt16_book with. Every member is a compile-time constant; see the
// top-of-file comment for what each knob does. A config must satisfy the same validity rules
// rt16_book re-checks in its own static_asserts: levels_per_book positive, merge only with
// id_table, merge_delay zero or a power of two.
template <class C>
concept rt16_config = std::unsigned_integral<typename C::order_id> && rt16_storage<typename C::storage> &&
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::tail_cache } -> std::convertible_to<bool>;
      { C::id_table } -> std::convertible_to<bool>;
      { C::merge } -> std::convertible_to<bool>;
      { C::merge_delay } -> std::convertible_to<std::uint32_t>;
    } &&
    C::levels_per_book > 0 && (C::id_table || !C::merge) &&
    (C::merge_delay == 0 || std::has_single_bit(static_cast<std::uint32_t>(C::merge_delay)));

// Default knob settings: 16-slot nodes, the tail cache, the ID table, merging (triggered at
// half/quarter/eighth full -- see cancel()) deferred 8 cancels.
struct rt16_default_config {
  using order_id = std::uint32_t;
  using storage = rt16_default_storage;
  static constexpr std::uint32_t levels_per_book = 128;
  static constexpr bool tail_cache = true;
  static constexpr bool id_table = true;
  static constexpr bool merge = true;
  static constexpr std::uint32_t merge_delay = 8;
};
static_assert(rt16_config<rt16_default_config>);

// =============================================================== rt16_book
template <rt16_config Config = rt16_default_config>
class rt16_book {
 public:
  using config = Config;
  using order_id = typename Config::order_id;
  using storage_type = typename Config::storage;

  static constexpr std::uint32_t levels_per_book = Config::levels_per_book;
  static constexpr bool has_tail_cache = Config::tail_cache;
  static constexpr bool has_id_table = Config::id_table;
  static constexpr bool has_merge = Config::merge;
  static constexpr std::uint32_t merge_delay = Config::merge_delay;
  static constexpr std::size_t slots_per_node = 16;
  // A node index is packed with this slot's 4-bit tag into one 32-bit handle (or loc_[] entry).
  static constexpr std::size_t max_nodes = std::size_t{1} << 28;
  // A node's running totals are u16, but an order above this gets a wide node to itself.
  static constexpr std::uint32_t max_order_quantity = 0xFFFFFFFFu;

  // (node, tag) (id_table off), or order_id reinterpreted as a dense ID-table index (id_table on)
  // -- see "HANDLE VALIDITY" above. Default-constructed is 0, deliberately not a distinguished
  // "invalid" value, so a default handle is harmless to pass to prefetch_cancel. Nested so a
  // handle from one Config can never be passed to a book of another.
  class handle {
   public:
    constexpr handle() noexcept = default;
    [[nodiscard]] friend constexpr bool operator==(const handle& a, const handle& b) noexcept = default;

   private:
    constexpr explicit handle(std::uint64_t v) noexcept : value_(v) {}
    std::uint64_t value_ = 0;
    friend class rt16_book;
  };

 private:
  struct alignas(64) node_type {
    std::uint32_t next, prev, level;
    std::uint16_t free_tags;
    std::uint8_t count, wide;
    std::uint16_t cum[16];
    std::uint8_t tags[16];
  };
  static constexpr std::uint32_t nil = 0xFFFFFFFFu;
  static constexpr std::uint32_t ring_size = merge_delay == 0 ? 1u : merge_delay;

  struct level_entry {
    std::uint32_t head = nil, tail = nil, total = 0;
    // Meaningful only when has_tail_cache: high 16 bits the tail node's last running total, low
    // 16 bits its free-tag mask -- mirrors the tail node so add() can skip reading it.
    std::uint32_t cache = 0;
  };

 public:
  static_assert(sizeof(node_type) == 64, "rt16_book: node must be exactly one 64-byte cache line");
  static_assert(alignof(node_type) == 64, "rt16_book: node must be cache-line aligned");
  static_assert(levels_per_book > 0, "rt16_book: levels_per_book must be positive");
  static_assert(Config::id_table || !Config::merge,
                "rt16_book: merge requires id_table -- a merged order's handle must stay valid "
                "after its slot moves to another node, and only the ID table makes that so");
  static_assert(merge_delay == 0 || std::has_single_bit(merge_delay),
                "rt16_book: merge_delay must be 0 (merge immediately) or a power of two (deferred ring size)");

  // num_books books, each levels_per_book levels; node_capacity sized generously (roughly twice
  // the target live-order count plus churn headroom); id_capacity one more than the largest
  // order_id ever add()ed (has_id_table only, indexed directly, not by live count); pre_touch
  // faults every arena page in now rather than on first touch (default storage only). May throw
  // std::bad_alloc from levels_/occ_; nothing after construction throws.
  rt16_book(std::uint32_t num_books, std::size_t node_capacity, std::size_t id_capacity = 0, bool pre_touch = true)
      pre(num_books > 0)
      pre(node_capacity > 0 && node_capacity <= max_nodes)
      pre(!has_id_table || id_capacity > 0)
      : node_storage_(node_capacity * sizeof(node_type), pre_touch),
        id_row_storage_(node_capacity * slots_per_node * sizeof(order_id), pre_touch),
        loc_storage_(id_capacity * sizeof(std::uint32_t), pre_touch),
        nodes_(node_storage_.data() ? std::start_lifetime_as_array<node_type>(static_cast<node_type*>(node_storage_.data()), node_capacity) : nullptr),
        id_rows_(id_row_storage_.data() ? std::start_lifetime_as_array<order_id>(static_cast<order_id*>(id_row_storage_.data()), node_capacity * slots_per_node) : nullptr),
        loc_(loc_storage_.data() ? std::start_lifetime_as_array<std::uint32_t>(static_cast<std::uint32_t*>(loc_storage_.data()), id_capacity) : nullptr),
        words_per_book_((levels_per_book + 63u) / 64u),
        node_capacity_(node_capacity),
        id_capacity_(id_capacity),
        num_books_(num_books) {
    levels_.assign(static_cast<std::size_t>(num_books) * levels_per_book, level_entry{});
    occ_.assign(static_cast<std::size_t>(num_books) * words_per_book_, 0);
    if constexpr (has_merge && merge_delay > 0) pend_.fill(nil);
  }

  rt16_book(const rt16_book&) = delete;
  rt16_book& operator=(const rt16_book&) = delete;
  rt16_book(rt16_book&&) = default;
  rt16_book& operator=(rt16_book&&) = default;
  ~rt16_book() = default;

  // An add into a non-full tail node needs no node, so this is conservative.
  [[nodiscard]] bool can_add() const noexcept { return free_head_ != nil || fresh_ < node_capacity_; }

  // Resting order at price level `level_index` (book_index * levels_per_book + price). When
  // has_id_table, `id` also indexes the ID table and must not already be live in this book.
  [[nodiscard]] handle add(std::uint32_t level_index, std::uint32_t qty, order_id id) noexcept
      pre(level_index < levels_.size())
      // ponytail: a level's total is 32-bit; widen level_entry::total when quantities are in base
      // units rather than lots
      pre(qty <= 0xFFFFFFFFu - levels_[level_index].total)
      pre(qty >= 1 && qty <= max_order_quantity)
      pre(!has_id_table || static_cast<std::size_t>(id) < id_capacity_)
      pre(can_add()) {
    level_entry& level = levels_[level_index];
    std::uint32_t node_idx = level.tail;
    level.total += qty;
    total_lots_ += qty;
    // An oversize order never appends to an existing tail node, wide or not: it always takes a
    // fresh node of its own below.
    if (qty <= 65535u && node_idx != nil) {
      node_type& node = nodes_[node_idx];
      std::uint32_t count, last_total, free_tags;
      if constexpr (has_tail_cache) {
        // A wide tail node's cache has free_tags == 0 (set when the node was made wide), which
        // alone makes count == slots_per_node below, so no separate flag test is needed here.
        free_tags = level.cache & 0xFFFFu;
        last_total = level.cache >> 16;
        count = static_cast<std::uint32_t>(slots_per_node) - static_cast<std::uint32_t>(std::popcount(free_tags));
      } else {
        // Without the tail cache this reads the node directly, so a wide tail node (count == 1,
        // free_tags == 0, cum[0..1] holding its 32-bit size, not a running total) must be tested
        // explicitly rather than trusting node.count/node.cum/node.free_tags.
        count = node.wide ? static_cast<std::uint32_t>(slots_per_node) : node.count;
        last_total = node.wide ? 0u : node.cum[count - 1];
        free_tags = node.wide ? 0u : node.free_tags;
      }
      if (count < slots_per_node && last_total + qty <= 65535) {
        std::uint32_t tag = static_cast<std::uint32_t>(std::countr_zero(free_tags));
        free_tags &= free_tags - 1;
        node.cum[count] = static_cast<std::uint16_t>(last_total + qty);
        node.tags[count] = static_cast<std::uint8_t>(tag);
        node.count = static_cast<std::uint8_t>(count + 1);
        node.free_tags = static_cast<std::uint16_t>(free_tags);
        id_row(node_idx)[tag] = id;
        if constexpr (has_tail_cache) level.cache = ((last_total + qty) << 16) | free_tags;
        return make_handle(node_idx, tag, id);
      }
    }
    std::uint32_t m = alloc_node();
    node_type& node = nodes_[m];
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (qty > 65535u) {
      // Every node taken from alloc_node() is recycled, so the flag must be set explicitly here.
      node.wide = 1;
      node.count = 1;
      node.tags[0] = 0;
      node.free_tags = 0;
      set_wide_qty(node, qty);
    } else {
      node.wide = 0;
      node.cum[0] = static_cast<std::uint16_t>(qty);
      node.tags[0] = 0;
      node.count = 1;
      node.free_tags = 0xFFFEu;
    }
    if (node_idx != nil) nodes_[node_idx].next = m;
    else {
      level.head = m;
      set_occ(level_index);
    }
    level.tail = m;
    id_row(m)[0] = id;
    if constexpr (has_tail_cache) level.cache = node.wide ? 0u : (qty << 16) | 0xFFFEu;
    return make_handle(m, 0, id);
  }

  // Cancel the order named by `h`. h must be a handle this book returned from add() and not
  // already cancelled or fully matched away.
  void cancel(handle h) noexcept {
    if constexpr (has_merge && merge_delay > 0) {
      // A merge due now runs before this cancel's own lookup -- it may move the very order this
      // cancel is about to find. due_node.count == 0 is drop_node()'s freed-node marker, so a
      // node freed (and maybe reused) since it was scheduled is correctly skipped.
      std::uint32_t slot = pend_cursor_ & (ring_size - 1);
      std::uint32_t due = pend_[slot];
      pend_[slot] = nil;
      if (due != nil) {
        node_type& due_node = nodes_[due];
        // ponytail: triggers fixed at half/quarter/eighth full, the only values measured; make it
        // a knob when another is measured.
        // due_node.wide: the ring can hand back a node index that was freed and recycled as a
        // wide node since it was scheduled -- a wide node's count==1 would otherwise look due.
        if (due_node.count != 0 && !due_node.wide && due_node.count <= slots_per_node / 2)
          merge_node(due, due_node, levels_[due_node.level]);
      }
    }
    std::uint32_t node_idx, tag;
    if constexpr (has_id_table) {
      std::uint32_t packed = loc_[static_cast<std::size_t>(h.value_)];
      node_idx = packed >> 4;
      tag = packed & 15u;
    } else {
      node_idx = static_cast<std::uint32_t>(h.value_ >> 4);
      tag = static_cast<std::uint32_t>(h.value_ & 15u);
    }
    node_type& node = nodes_[node_idx];
    level_entry& level = levels_[node.level];
    if (node.wide) [[unlikely]] {
      // A wide node holds a single oversize order: cancelling it drops the whole node rather
      // than running any of the per-slot SIMD row work below, which assumes u16 running totals.
      std::uint32_t qty = wide_qty(node);
      level.total -= qty;
      total_lots_ -= qty;
      drop_node(node_idx, node, level);
      if constexpr (has_merge && merge_delay > 0) ++pend_cursor_;
      return;
    }
    std::uint32_t count = node.count;
    contract_assert(count >= 1 && count <= slots_per_node);
    __m128i trow = _mm_loadu_si128(reinterpret_cast<const __m128i*>(node.tags));
    std::uint32_t hits = static_cast<std::uint32_t>(
                              _mm_movemask_epi8(_mm_cmpeq_epi8(trow, _mm_set1_epi8(static_cast<char>(tag))))) &
                          ((1u << count) - 1);
    contract_assert(hits != 0);  // stale or already-cancelled handle
    std::uint32_t r = static_cast<std::uint32_t>(std::countr_zero(hits));
    std::uint32_t qty = static_cast<std::uint32_t>(node.cum[r]) - (r ? static_cast<std::uint32_t>(node.cum[r - 1]) : 0u);
    __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(node.cum));
    row = _mm256_mask_sub_epi16(row, static_cast<__mmask16>(0xFFFFu << (r + 1)), row,
                                 _mm256_set1_epi16(static_cast<short>(qty)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(node.cum), _mm256_maskz_compress_epi16(static_cast<__mmask16>(~(1u << r)), row));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(node.tags), _mm_maskz_compress_epi8(static_cast<__mmask16>(~(1u << r)), trow));
    node.count = static_cast<std::uint8_t>(count - 1);
    node.free_tags = static_cast<std::uint16_t>(node.free_tags | (1u << tag));
    level.total -= qty;
    total_lots_ -= qty;

    if constexpr (has_tail_cache) {
      // Branch-free: "was this node the tail" is close to a coin toss, and the branch mispredicts
      // about as often as not. The node's last total drops by qty whichever slot went, so no
      // need to look at r.
      std::uint32_t is_tail = static_cast<std::uint32_t>(level.tail == node_idx) & static_cast<std::uint32_t>(count > 1);
      std::uint32_t updated = (((level.cache >> 16) - qty) << 16) | node.free_tags;
      level.cache = (level.cache & (is_tail - 1)) | (updated & (0u - is_tail));
    }

    if (count == 1) {
      drop_node(node_idx, node, level);
      if constexpr (has_merge && merge_delay > 0) ++pend_cursor_;
      return;
    }

    if constexpr (has_merge) {
      bool trigger = node.count == 8 || node.count == 4 || node.count == 2;
      if constexpr (merge_delay > 0) {
        if (trigger) {
          // Prefetch only; merge_node() itself waits merge_delay cancels for these lines to land.
          if (node.next != nil) _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.next]), _MM_HINT_T0);
          if (node.prev != nil) _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.prev]), _MM_HINT_T0);
          _mm_prefetch(reinterpret_cast<const char*>(id_row(node_idx)), _MM_HINT_T0);
          pend_[pend_cursor_ & (ring_size - 1)] = node_idx;
        }
      } else if (trigger) {
        merge_node(node_idx, node, level);
      }
    }
    if constexpr (has_merge && merge_delay > 0) ++pend_cursor_;
  }

  // Matches up to qty resting lots from `book` (a book index, not a flat level index), calling
  // fill(order_id, quantity) per order touched, oldest price-time priority first. fill must never
  // call back into this book -- the node it reads is mid-update -- so a throwing fill is
  // unconditionally fatal (match() is noexcept). Returns the quantity actually filled.
  template <class Fill>
    requires std::invocable<Fill&, order_id, std::uint32_t>
  std::uint32_t match(std::uint32_t book, std::uint32_t qty, Fill&& fill) noexcept
      pre(book < num_books_) {
    std::uint32_t remaining = qty;
    while (remaining != 0) {
      std::uint32_t g = best_level(book);
      if (g == nil) break;
      level_entry& level = levels_[g];
      std::uint32_t n = level.head;
      node_type& node = nodes_[n];
      if (node.wide) [[unlikely]] {
        // A wide node holds a single oversize order; fill what we can of it directly rather than
        // the per-slot SIMD row work below, which assumes u16 running totals.
        const order_id* ids = id_row(n);
        std::uint32_t wq = wide_qty(node);
        std::uint32_t taken = remaining < wq ? remaining : wq;
        fill(ids[0], taken);
        level.total -= taken;
        total_lots_ -= taken;
        remaining -= taken;
        if (taken == wq) drop_node(n, node, level);
        else set_wide_qty(node, wq - taken);  // stays wide even though the remainder now fits u16
        continue;
      }
      const order_id* ids = id_row(n);
      std::uint32_t count = node.count;
      contract_assert(count >= 1 && count <= slots_per_node);
      std::uint32_t total = node.cum[count - 1];
      if (remaining >= total) {
        std::uint32_t prev = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
          std::uint32_t e = node.cum[i];
          fill(ids[node.tags[i]], e - prev);
          prev = e;
        }
        remaining -= total;
        level.total -= total;
        total_lots_ -= total;
        drop_node(n, node, level);
      } else {
        __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(node.cum));
        __m256i q = _mm256_set1_epi16(static_cast<short>(remaining));
        std::uint32_t k = static_cast<std::uint32_t>(
            std::popcount(static_cast<std::uint32_t>(_mm256_cmple_epu16_mask(row, q)) & ((1u << count) - 1)));
        std::uint32_t prev = 0;
        for (std::uint32_t i = 0; i < k; ++i) {
          std::uint32_t e = node.cum[i];
          fill(ids[node.tags[i]], e - prev);
          node.free_tags = static_cast<std::uint16_t>(node.free_tags | (1u << node.tags[i]));
          prev = e;
        }
        std::uint32_t rem = remaining - prev;
        if (rem != 0) fill(ids[node.tags[k]], rem);
        row = _mm256_subs_epu16(row, q);
        if (k != 0) {
          __mmask16 keep = static_cast<__mmask16>(0xFFFFu << k);
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(node.cum), _mm256_maskz_compress_epi16(keep, row));
          __m128i trow = _mm_loadu_si128(reinterpret_cast<const __m128i*>(node.tags));
          _mm_storeu_si128(reinterpret_cast<__m128i*>(node.tags), _mm_maskz_compress_epi8(keep, trow));
          node.count = static_cast<std::uint8_t>(count - k);
        } else {
          _mm256_storeu_si256(reinterpret_cast<__m256i*>(node.cum), row);
        }
        if constexpr (has_tail_cache)
          if (level.tail == n) level.cache = ((total - remaining) << 16) | node.free_tags;
        level.total -= remaining;
        total_lots_ -= remaining;
        remaining = 0;
      }
    }
    return qty - remaining;
  }

  // Stage 1, ~8 messages before the matching cancel(): prefetches the ID table slot (id_table on)
  // or the node itself (off). Safe with a default handle on a non-cancel message -- see "handle"
  // above -- since a prefetch never faults, even on cold memory.
  void prefetch_cancel(handle h) const noexcept {
    if constexpr (has_id_table) _mm_prefetch(reinterpret_cast<const char*>(&loc_[static_cast<std::size_t>(h.value_)]), _MM_HINT_T0);
    else _mm_prefetch(reinterpret_cast<const char*>(&nodes_[static_cast<std::uint32_t>(h.value_ >> 4)]), _MM_HINT_T0);
  }
  // Stage 2, ~4 messages later (same handle): with id_table, prefetches the node the stage-1
  // table read should have landed by now; without it, this is a no-op (stage 1 already did it).
  void prefetch_cancel_stage2([[maybe_unused]] handle h) const noexcept {
    if constexpr (has_id_table)
      _mm_prefetch(reinterpret_cast<const char*>(&nodes_[loc_[static_cast<std::size_t>(h.value_)] >> 4]), _MM_HINT_T0);
  }

  // Total resting lots across every book.
  [[nodiscard]] std::uint64_t resting_lots() const noexcept { return total_lots_; }
  // High-water mark of nodes ever allocated (never shrinks as nodes free -- they are recycled,
  // not released).
  [[nodiscard]] std::size_t node_high_water() const noexcept { return fresh_; }
  // Bytes used by the node and identity-row high-water allocation, plus the full ID table
  // reservation when present (the table is sized once, up front, and never shrinks or grows).
  [[nodiscard]] std::size_t memory_bytes() const noexcept {
    std::size_t bytes = fresh_ * sizeof(node_type) + fresh_ * slots_per_node * sizeof(order_id);
    if constexpr (has_id_table) bytes += loc_storage_.bytes();
    return bytes;
  }

 private:
  // A wide node's single order's size doesn't fit the u16 running-total row, so it's packed into
  // cum[0..1] (4 bytes) via memcpy -- no type punning through a pointer cast.
  [[nodiscard]] static std::uint32_t wide_qty(const node_type& node) noexcept {
    std::uint32_t q;
    std::memcpy(&q, node.cum, sizeof(q));
    return q;
  }
  static void set_wide_qty(node_type& node, std::uint32_t q) noexcept { std::memcpy(node.cum, &q, sizeof(q)); }

  [[nodiscard]] order_id* id_row(std::uint32_t node_idx) noexcept {
    return id_rows_ + static_cast<std::size_t>(node_idx) * slots_per_node;
  }
  [[nodiscard]] const order_id* id_row(std::uint32_t node_idx) const noexcept {
    return id_rows_ + static_cast<std::size_t>(node_idx) * slots_per_node;
  }

  [[nodiscard]] handle make_handle(std::uint32_t node_idx, std::uint32_t tag, order_id id) noexcept {
    std::uint32_t packed = (node_idx << 4) | tag;
    if constexpr (has_id_table) {
      loc_[static_cast<std::size_t>(id)] = packed;
      return handle{static_cast<std::uint64_t>(id)};
    } else {
      (void)id;
      return handle{static_cast<std::uint64_t>(packed)};
    }
  }

  [[nodiscard]] std::uint32_t alloc_node() noexcept {
    if (free_head_ != nil) {
      std::uint32_t i = free_head_;
      free_head_ = nodes_[i].next;
      return i;
    }
    contract_assert(fresh_ < node_capacity_);
    return static_cast<std::uint32_t>(fresh_++);
  }

  void drop_node(std::uint32_t idx, node_type& node, level_entry& level) noexcept {
    if (node.prev != nil) nodes_[node.prev].next = node.next;
    else level.head = node.next;
    if (node.next != nil) nodes_[node.next].prev = node.prev;
    else level.tail = node.prev;
    if (level.head == nil) clear_occ(node.level);
    if constexpr (has_tail_cache) {
      if (node.next == nil && node.prev != nil) {
        node_type& prev_node = nodes_[node.prev];
        // A wide previous node has no running total to read from cum[]; its free_tags == 0
        // already reads as full, so the cache just needs that same "full" encoding.
        level.cache = prev_node.wide
                          ? 0u
                          : (static_cast<std::uint32_t>(prev_node.cum[prev_node.count - 1]) << 16) | prev_node.free_tags;
      }
    }
    // Freed-node marker (node.count == 0): cancel()'s own drop already leaves count at 0 only when
    // count was 1 to begin with; merge_node()'s drop doesn't touch count at all, so set it here to
    // cover both paths -- a merge due later can then tell this node was freed since scheduling.
    if constexpr (has_merge && merge_delay > 0) node.count = 0;
    node.next = free_head_;
    free_head_ = idx;
  }

  // Append n into prev, or else prepend it into next, when either has room. Queue order is
  // preserved: prev's orders, then n's, then next's. n is freed via drop_node() on success.
  void merge_node(std::uint32_t n, node_type& node, level_entry& level) noexcept {
    // n is never wide here: cancel() removes a wide node whole, and the deferred ring skips a
    // due node that was freed and recycled as wide since it was scheduled.
    contract_assert(!node.wide);
    std::uint32_t count_n = node.count, last_n = node.cum[count_n - 1];
    std::uint32_t p = node.prev;
    // A wide neighbour's count == 1 would otherwise look like trivially available room, so it
    // must never be merged into (its count/cum/free_tags don't mean what the checks below assume).
    if (p != nil && !nodes_[p].wide) {
      node_type& prev_node = nodes_[p];
      std::uint32_t count_p = prev_node.count, last_p = prev_node.cum[count_p - 1];
      if (count_p + count_n <= slots_per_node && last_p + last_n <= 65535) {
        for (std::uint32_t i = 0; i < count_n; ++i) {
          prev_node.cum[count_p + i] = static_cast<std::uint16_t>(node.cum[i] + last_p);
          std::uint32_t t = static_cast<std::uint32_t>(std::countr_zero(static_cast<unsigned>(prev_node.free_tags)));
          prev_node.free_tags &= prev_node.free_tags - 1;
          prev_node.tags[count_p + i] = static_cast<std::uint8_t>(t);
          order_id ident = id_row(n)[node.tags[i]];
          id_row(p)[t] = ident;
          loc_[static_cast<std::size_t>(ident)] = (p << 4) | t;
        }
        prev_node.count = static_cast<std::uint8_t>(count_p + count_n);
        // If n was the tail, prev_node becomes the new tail; drop_node reloads the tail cache.
        drop_node(n, node, level);
        return;
      }
    }
    std::uint32_t x = node.next;
    if (x != nil && !nodes_[x].wide) {
      node_type& next_node = nodes_[x];
      std::uint32_t count_x = next_node.count, last_x = next_node.cum[count_x - 1];
      if (count_x + count_n <= slots_per_node && last_x + last_n <= 65535) {
        for (std::uint32_t j = count_x; j-- > 0;) next_node.cum[j + count_n] = static_cast<std::uint16_t>(next_node.cum[j] + last_n);
        std::memmove(next_node.tags + count_n, next_node.tags, count_x);
        for (std::uint32_t i = 0; i < count_n; ++i) {
          next_node.cum[i] = node.cum[i];
          std::uint32_t t = static_cast<std::uint32_t>(std::countr_zero(static_cast<unsigned>(next_node.free_tags)));
          next_node.free_tags &= next_node.free_tags - 1;
          next_node.tags[i] = static_cast<std::uint8_t>(t);
          order_id ident = id_row(n)[node.tags[i]];
          id_row(x)[t] = ident;
          loc_[static_cast<std::size_t>(ident)] = (x << 4) | t;
        }
        next_node.count = static_cast<std::uint8_t>(count_x + count_n);
        // n can never be the tail here (x = node.next is non-nil), so drop_node below will not
        // touch the tail cache on n's account; but if x itself is the tail, its last total and
        // free-tag mask just changed underneath it, so refresh the cache now.
        if constexpr (has_tail_cache)
          if (level.tail == x) level.cache = (static_cast<std::uint32_t>(next_node.cum[next_node.count - 1]) << 16) | next_node.free_tags;
        drop_node(n, node, level);
      }
    }
  }

  void set_occ(std::uint32_t level_index) noexcept {
    std::uint32_t book = level_index / levels_per_book, local = level_index % levels_per_book;
    occ_[static_cast<std::size_t>(book) * words_per_book_ + local / 64] |= std::uint64_t{1} << (local % 64);
  }
  void clear_occ(std::uint32_t level_index) noexcept {
    std::uint32_t book = level_index / levels_per_book, local = level_index % levels_per_book;
    occ_[static_cast<std::size_t>(book) * words_per_book_ + local / 64] &= ~(std::uint64_t{1} << (local % 64));
  }
  [[nodiscard]] std::uint32_t best_level(std::uint32_t book) const noexcept {
    std::uint32_t base = book * words_per_book_;
    for (std::uint32_t w = 0; w < words_per_book_; ++w) {
      std::uint64_t word = occ_[base + w];
      if (word != 0) return book * levels_per_book + w * 64 + static_cast<std::uint32_t>(std::countr_zero(word));
    }
    return nil;
  }

  storage_type node_storage_, id_row_storage_, loc_storage_;
  node_type* nodes_;
  order_id* id_rows_;
  std::uint32_t* loc_;  // order_id -> packed (node << 4 | tag); only allocated when has_id_table
  std::vector<level_entry> levels_;
  std::vector<std::uint64_t> occ_;
  std::uint32_t words_per_book_;
  std::uint32_t free_head_ = nil;
  std::size_t fresh_ = 0;
  std::size_t node_capacity_;
  std::size_t id_capacity_;    // only meaningful when has_id_table; bounds add()'s id precondition
  std::uint32_t num_books_;    // bounds match()'s book precondition
  std::uint64_t total_lots_ = 0;
  // Deferred-merge ring (only used when has_merge && merge_delay > 0): up to ring_size node
  // indices awaiting their merge attempt, each due merge_delay cancels after it was scheduled.
  std::array<std::uint32_t, ring_size> pend_{};
  std::uint32_t pend_cursor_ = 0;
};

}  // namespace lob
