// lob/rt16_book.hpp - extracted from bench/lob_bench.cpp, variant rt16td (running totals, the
// tail cache, the ID table, and Q-triggered deferred merging, all together). See docs/design.md
// section 3 ("Running totals - rt16") for the design and docs/findings.md (runs 9, 10, 12, 14)
// for how it was measured.
//
// --------------------------------------------------------------------------------------------
// WHAT THIS IS
//
// A price level's resting orders are stored in a run of 64-byte nodes, each holding up to 16
// orders. A node does not keep each order's own size; it keeps a row of RUNNING TOTALS, the
// cumulative size up to and including each order in queue order. Worked example, three orders
// of sizes 5, 3 and 10 lots, added in that order:
//
//     sizes:          5    3    10
//     cum (stored):   5    8    18
//
// Matching 6 lots walks the row until it finds the first entry >= 6 (here, 8): the first order
// (5 lots) is filled in full, the second order is filled for 1 of its 3 lots, and the row
// becomes { 2, 10 } once the filled prefix is dropped. Cancelling an order subtracts its size
// from every later entry and removes its own slot (an AVX-512 masked-subtract and compress, see
// cancel() below); the remaining entries are still a valid running-totals row. Each slot also
// has a small TAG (0-15) in a parallel row, found by comparing a target tag against all 16 tags
// at once -- the handle this book hands out names a node and a tag, not a slot position, so a
// slot can move during a compress without the order's handle changing.
//
// MEMORY LAYOUT. One node is exactly one 64-byte cache line:
//
//     struct node {
//       u32 next, prev, level;   // 12  the level's node list, and which level this node belongs to
//       u16 free_tags;           //  2  one bit per unused tag (bit set == tag is free)
//       u8  count, pad;          //  2  live orders in this node
//       u16 cum[16];             // 32  running totals, in queue order
//       u8  tags[16];            // 16  this slot's tag, in the same order
//     };                         // 64 bytes, cache-line aligned
//
// Each order's identity (the order_id the caller handed to add()) lives in a second, separately
// allocated row per node (16 entries), not inline in the node, kept out of the hot 64-byte line
// so a cancel or a match can run without reading it except on an actual fill. An optional third
// array, the ID TABLE, maps an order_id straight to its current (node, tag); it only exists when
// the id_table config knob is on. The table is a plain direct-mapped array indexed by order_id,
// not a hash table: ids must be dense, unique among an instance's live orders, and below
// id_capacity (see the constructor below). Mapping sparse client-facing ids -- a 64-bit exchange
// order id, say -- down to a dense, bounded range is the caller's job; this header does not solve
// that problem.
//
// CONFIGURATION. Every behavioural choice is a knob on one config type (see rt16_config /
// rt16_default_config below), resolved at compile time with `if constexpr`, so a knob that is off
// adds no work on the add/cancel/match path; a few bytes of unused state remain regardless
// (level_entry::cache, pend_/pend_cursor_, loc_/loc_storage_), since nothing is removed from the
// struct layout for a knob that happens to be off.
//   - order_id: the type reported back on a fill. Must be an unsigned integer; when id_table is
//     on it also doubles as the dense index into the ID table (see above).
//   - levels_per_book: how many price levels (reported via the flat level index add()/match()
//     take) belong to one book. Defaults to 128.
//   - tail_cache: keeps the tail node's last running total and free-tag mask mirrored next to
//     the level (branch-free: see add()/cancel()/match()), so add() never has to read the tail
//     node itself. Off, add() reads the node directly.
//   - id_table: an order_id -> (node, tag) table, read on every cancel, so a merged-away order
//     can still be found after its slot has moved. See "HANDLE VALIDITY" below.
//   - merge: on a cancel that leaves a node sparse, try to pour its orders into a same-price
//     neighbour so churn does not leave the book full of near-empty nodes. Requires id_table.
//   - merge_triggers: the node occupancy counts (after the cancel) that attempt a merge. The
//     default settles for half, a quarter and an eighth full (8, 4, 2 of 16) rather than trying
//     on every cancel.
//   - merge_delay: 0 merges immediately when a trigger fires; a power of two N defers it instead,
//     remembering the node in a ring of N pending entries and attempting the merge N cancels
//     later, once prefetches issued at the trigger have had time to land. The default is 8.
//   - storage: how node/row/table memory is obtained; see rt16_storage below. A default
//     zero-filled arena is provided (an anonymous mmap with a Linux transparent-huge-page hint,
//     or std::aligned_alloc elsewhere) and can be replaced wholesale.
//
// HANDLE VALIDITY. With id_table on, the handle add() returns is simply the order_id reinterpreted
// -- stable for the order's whole life, including across a merge that moves its slot, because
// cancel() always re-resolves it through the ID table first. The table is always sized and
// indexed directly by order_id, never shrunk to only the currently-live orders. With id_table
// off, the handle instead encodes (node, tag) directly; such a handle never goes stale precisely
// because nothing ever moves an order between nodes, which is why merge requires id_table (see
// the static_assert in rt16_book below) -- enforced at compile time, not just documented.
//
// THREAD SAFETY. None. This is a single-writer structure: every method mutates shared node/level
// state with no locking or atomics anywhere.
//
// MOVED-FROM STATE. A moved-from book's raw pointers dangle while its storages are empty; such a
// book may only be destroyed or assigned to.
//
// MEASURED CAVEAT. rt16-family designs beat a linked-list book ("classic") on a churned, many-
// book workload on the machines this was measured on, but that lead tracks the CPU's clock speed
// relative to its memory latency, not the design in isolation: docs/findings.md runs 12 and 14
// found the same machine, clock-capped, loses most of rt16's advantage, and a 2.0 GHz Intel part
// loses it entirely. Profile on the target hardware before committing to this design over classic.
//
// REQUIRED CPU FEATURES: AVX-512 BW, VL and VBMI2. POPCNT and BMI1's tzcnt are used, via <bit>
// (std::popcount/std::countr_zero), when the target has them, but neither is a hard dependency,
// and the header uses no BMI2 instruction.
//
// PLATFORMS: GCC 13 or later, or a recent Clang, on Linux (primary) or another platform with
// std::aligned_alloc. MSVC is not supported.
// --------------------------------------------------------------------------------------------
#pragma once

#if !defined(__AVX512BW__) || !defined(__AVX512VL__) || !defined(__AVX512VBMI2__)
#error "lob/rt16_book.hpp requires AVX-512 BW, VL and VBMI2 -- compile with " \
       "-mavx512bw -mavx512vl -mavx512vbmi2 (or an -march= that implies them, e.g. icelake-server)"
#endif

#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <vector>
#include <immintrin.h>

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

// ================================================================= storage
// The interface a node/row/table arena must offer. An rt16_storage must be constructible from
// (byte_count, pre_touch) and must expose a `data()` returning void*/const void* and a `bytes()`
// giving its reserved size. The concept does not check copyability, but a storage owns raw memory
// and is expected to be move-only, like rt16_default_storage below; rt16_book is itself movable
// only if its Config::storage is. Construction and destruction are one-shot, cold-path operations
// -- never called on the add/cancel/match path.
//
// Every rt16_storage, including a user-supplied one, must meet two requirements, because the
// book treats its memory as arrays of node_type/order_id/std::uint32_t without ever constructing
// those (trivial) objects in it:
//   1. The memory must be zero-initialised. add()/cancel()/match() load and store whole node rows
//      with SIMD, so a node whose count, cum[] or tags[] start out as garbage corrupts the book
//      immediately, not just the first time that node happens to be used.
//   2. The memory must come from an operation that implicitly creates objects: the malloc family,
//      operator new, or an OS mapping such as mmap. (The textbook C++23 tool for this is
//      std::start_lifetime_as_array; this header does not use it because g++ 13, the toolchain
//      this project builds with, does not ship it yet.)
template <class S>
concept rt16_storage = std::is_nothrow_destructible_v<S> && requires(S& s, const S& cs, std::size_t n, bool touch) {
  S(n, touch);
  { s.data() } -> std::same_as<void*>;
  { cs.data() } -> std::same_as<const void*>;
  { cs.bytes() } -> std::convertible_to<std::size_t>;
};

// Default arena: node/row/table memory, rounded up to a 2 MiB boundary. Meets the two storage
// requirements above as follows:
//   - On Linux: an anonymous mmap, which is zero-filled and page-aligned by construction (a
//     64-byte-aligned std::aligned_alloc address is NOT page-aligned, so handing one to madvise
//     fails with EINVAL and is silently ignored -- mmap is used precisely so the MADV_HUGEPAGE
//     hint below CAN be honoured, when transparent huge pages are enabled in the kernel's
//     "madvise" or "always" mode; madvise's return value is deliberately ignored, since this is
//     only a hint, and only the 2 MiB-aligned interior of the mapping can actually be backed by
//     huge pages). pre_touch then faults every page in up front, with a one-byte write per page,
//     instead of leaving that cost to be paid on first touch from add()/cancel()/match(). Released
//     with munmap.
//   - Elsewhere: std::aligned_alloc, always memset to zero regardless of pre_touch -- the memory
//     may never be left indeterminate, so pre_touch has nothing left to decide. Released with
//     std::free.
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
    std::memset(ptr_, 0, bytes_);  // never indeterminate -- see the two storage requirements above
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

// =================================================================== detail
namespace detail {

template <class C>
constexpr bool triggers_in_range() noexcept {
  for (auto t : C::merge_triggers)
    if (t == 0 || t >= 16) return false;
  return true;
}

template <class C>
constexpr std::uint32_t max_merge_trigger() noexcept {
  std::uint32_t m = 0;
  for (auto t : C::merge_triggers)
    if (static_cast<std::uint32_t>(t) > m) m = static_cast<std::uint32_t>(t);
  return m;
}

}  // namespace detail

// ================================================================== config
// The one type users specialise rt16_book with. Every member is a compile-time constant; see the
// doc comment at the top of this file for what each knob does. Besides the knobs themselves, a
// config must satisfy the same validity rules rt16_book re-checks (with readable messages) in its
// own static_asserts: levels_per_book positive, merge only with id_table, merge_delay zero or a
// power of two, and every merge_triggers entry in (0, 16).
template <class C>
concept rt16_config = std::unsigned_integral<typename C::order_id> && rt16_storage<typename C::storage> &&
    requires {
      { C::levels_per_book } -> std::convertible_to<std::uint32_t>;
      { C::tail_cache } -> std::convertible_to<bool>;
      { C::id_table } -> std::convertible_to<bool>;
      { C::merge } -> std::convertible_to<bool>;
      { C::merge_delay } -> std::convertible_to<std::uint32_t>;
      C::merge_triggers.size();
      { C::merge_triggers[0] } -> std::convertible_to<unsigned>;
    } &&
    C::levels_per_book > 0 && (C::id_table || !C::merge) &&
    (C::merge_delay == 0 || std::has_single_bit(static_cast<std::uint32_t>(C::merge_delay))) &&
    detail::triggers_in_range<C>();

// Default knob settings: 16-slot nodes, the tail cache, the ID table, merging triggered at
// half/quarter/eighth full, and that merge deferred 8 cancels (a ring of 8 pending nodes).
struct rt16_default_config {
  using order_id = std::uint32_t;
  using storage = rt16_default_storage;
  static constexpr std::uint32_t levels_per_book = 128;
  static constexpr bool tail_cache = true;
  static constexpr bool id_table = true;
  static constexpr bool merge = true;
  static constexpr std::array<std::uint8_t, 3> merge_triggers{8, 4, 2};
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
  // Fixed node width. A constructor's node_capacity must not exceed 1u << 28: a node index is
  // packed with this slot's 4-bit tag into one 32-bit handle (or loc_[] entry) -- 4 bits of tag,
  // 28 bits of node index.
  static constexpr std::size_t slots_per_node = 16;

  // A node and a tag within it (id_table off), or an order_id reinterpreted as a dense index into
  // the ID table (id_table on) -- see "HANDLE VALIDITY" at the top of this file. A default-
  // constructed handle has the value 0; this is deliberately NOT a distinguished "invalid" value
  // -- 0 is just as valid a handle as any other (table slot / node 0), so that passing a default
  // handle into prefetch_cancel for a non-cancel message is harmless and needs no branch. Nested
  // so a handle from one Config can never be passed to a book of another: a (node, tag) handle
  // and a table-index handle are not interchangeable.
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
    std::uint8_t count, pad_;
    std::uint16_t cum[16];
    std::uint8_t tags[16];
  };
  static constexpr std::uint32_t nil = 0xFFFFFFFFu;
  static constexpr std::uint32_t ring_size = merge_delay == 0 ? 1u : merge_delay;
  // The largest configured merge trigger -- cancel()'s deferred-merge check uses this (not a
  // hard-coded constant) so a config whose merge_triggers includes a value above the default's
  // largest (8) is still scheduled correctly. For the default triggers {8, 4, 2} this is 8.
  static constexpr std::uint32_t max_merge_trigger = detail::max_merge_trigger<Config>();

  struct level_entry {
    std::uint32_t head = nil, tail = nil, total = 0;
    // Only meaningful when has_tail_cache: high 16 bits the tail node's last running total, low
    // 16 bits its free-tag mask -- mirrors the tail node's state so add() can skip reading it.
    std::uint32_t cache = 0;
  };

  // Tag distinguishing the real, shared constructor body below from the two public constructors
  // (see further down), which differ only in whether an id_capacity argument exists at all --
  // both otherwise do the same work, so they delegate here, the has_id_table == false overload
  // passing id_capacity = 0. Private and empty so it cannot be constructed, and therefore cannot
  // be confused with, outside this class.
  struct init_tag {};

  rt16_book(init_tag, std::uint32_t num_books, std::size_t node_capacity, std::size_t id_capacity, bool pre_touch)
      : node_storage_(node_capacity * sizeof(node_type), pre_touch),
        id_row_storage_(node_capacity * slots_per_node * sizeof(order_id), pre_touch),
        loc_storage_(id_capacity * sizeof(std::uint32_t), pre_touch),
        nodes_(static_cast<node_type*>(node_storage_.data())),
        id_rows_(static_cast<order_id*>(id_row_storage_.data())),
        loc_(static_cast<std::uint32_t*>(loc_storage_.data())),
        words_per_book_((levels_per_book + 63u) / 64u),
        node_capacity_(node_capacity),
        id_capacity_(id_capacity),
        num_books_(num_books) {
    assert(node_capacity <= (std::size_t{1} << 28) &&
           "rt16_book: node_capacity must fit in 28 bits -- see slots_per_node above");
    levels_.assign(static_cast<std::size_t>(num_books) * levels_per_book, level_entry{});
    occ_.assign(static_cast<std::size_t>(num_books) * words_per_book_, 0);
    if constexpr (has_merge && merge_delay > 0) pend_.fill(nil);
  }

 public:
  static_assert(sizeof(node_type) == 64, "rt16_book: node must be exactly one 64-byte cache line");
  static_assert(alignof(node_type) == 64, "rt16_book: node must be cache-line aligned");
  static_assert(levels_per_book > 0, "rt16_book: levels_per_book must be positive");
  static_assert(Config::id_table || !Config::merge,
                "rt16_book: merge requires id_table -- a merged order's handle must stay valid "
                "after its slot moves to another node, and only the ID table makes that so");
  static_assert(merge_delay == 0 || std::has_single_bit(merge_delay),
                "rt16_book: merge_delay must be 0 (merge immediately) or a power of two (deferred ring size)");
  static_assert(detail::triggers_in_range<Config>(), "rt16_book: every merge trigger must be in (0, slots_per_node)");

  // num_books: how many independent books this instance holds, each with levels_per_book levels.
  // node_capacity: the node pool's high-water mark -- the largest number of nodes ever live at
  //   once across every book. Size it generously: roughly twice the target live-order count,
  //   plus headroom for transient fragmentation during churn. Must not exceed 1u << 28 (see
  //   slots_per_node above).
  // id_capacity: the number of entries in the order_id -> slot table, i.e. one more than the
  //   largest order_id value this instance will ever be asked to add(). The table is indexed
  //   directly by order_id, not by how many of them are currently live -- size it for the whole
  //   run, not just the live count. Only present on this overload, used when has_id_table is true.
  // pre_touch: with the default (Linux) storage, fault every page of every arena in up front
  //   (predictable first-touch cost, at the price of paying it all at construction instead of
  //   spread across the first messages); storage is always zero-filled regardless of this flag.
  //   With the non-Linux fallback storage, pre_touch has no effect: that path always zero-fills
  //   with memset at construction, so there is no separate up-front "touch" to skip or do.
  //
  // Construction may throw std::bad_alloc, propagated from the levels_/occ_ std::vector members
  // below; nothing after construction throws.
  rt16_book(std::uint32_t num_books, std::size_t node_capacity, std::size_t id_capacity, bool pre_touch = true)
    requires has_id_table
      : rt16_book(init_tag{}, num_books, node_capacity, id_capacity, pre_touch) {}

  // Overload for a Config with has_id_table == false: there is no ID table to size, so there is
  // no id_capacity parameter. See the other overload's doc comment for num_books, node_capacity
  // and pre_touch.
  rt16_book(std::uint32_t num_books, std::size_t node_capacity, bool pre_touch = true)
    requires (!has_id_table)
      : rt16_book(init_tag{}, num_books, node_capacity, 0, pre_touch) {}

  rt16_book(const rt16_book&) = delete;
  rt16_book& operator=(const rt16_book&) = delete;
  rt16_book(rt16_book&&) = default;
  rt16_book& operator=(rt16_book&&) = default;
  ~rt16_book() = default;

  // Resting order at price level `level_index` (book_index * levels_per_book + price). qty must
  // be in [1, 65535] (a node's running totals are u16); violating this is a precondition failure
  // (asserted in debug builds, undefined in release, exactly as exceeding node_capacity is -- see
  // alloc_node()). When has_id_table, `id` doubles as a dense index into the ID table and must be
  // below id_capacity and not currently live in this book -- see "WHAT THIS IS" at the top of this
  // file on the table's direct-mapped layout.
  [[nodiscard]] handle add(std::uint32_t level_index, std::uint32_t qty, order_id id) noexcept {
    assert(qty > 0 && qty <= 65535 && "rt16_book::add: qty must be in [1, 65535]");
    assert(level_index < levels_.size() && "rt16_book::add: level_index out of range");
    level_entry& level = levels_[level_index];
    std::uint32_t node_idx = level.tail;
    level.total += qty;
    total_lots_ += qty;
    if (node_idx != nil) {
      node_type& node = nodes_[node_idx];
      std::uint32_t count, last_total, free_tags;
      if constexpr (has_tail_cache) {
        free_tags = level.cache & 0xFFFFu;
        last_total = level.cache >> 16;
        count = static_cast<std::uint32_t>(slots_per_node) - static_cast<std::uint32_t>(std::popcount(free_tags));
      } else {
        count = node.count;
        last_total = node.cum[count - 1];
        free_tags = node.free_tags;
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
    node.cum[0] = static_cast<std::uint16_t>(qty);
    node.tags[0] = 0;
    node.count = 1;
    node.free_tags = 0xFFFEu;
    node.level = level_index;
    node.next = nil;
    node.prev = node_idx;
    if (node_idx != nil) nodes_[node_idx].next = m;
    else {
      level.head = m;
      set_occ(level_index);
    }
    level.tail = m;
    id_row(m)[0] = id;
    if constexpr (has_tail_cache) level.cache = (qty << 16) | 0xFFFEu;
    return make_handle(m, 0, id);
  }

  // Cancel the order named by `h`. h must be a handle this book returned from add() and not
  // already cancelled or fully matched away.
  void cancel(handle h) noexcept {
    if constexpr (has_merge && merge_delay > 0) {
      // A merge scheduled merge_delay cancels ago comes due now, before this cancel's own order
      // is looked up -- it may move the very order this cancel is about to find. due_node.count
      // == 0 is the freed-node marker drop_node() leaves behind, so a node freed (and maybe
      // reused) since it was scheduled is correctly skipped.
      std::uint32_t slot = pend_cursor_ & (ring_size - 1);
      std::uint32_t due = pend_[slot];
      pend_[slot] = nil;
      if (due != nil) {
        node_type& due_node = nodes_[due];
        if (due_node.count != 0 && due_node.count <= max_merge_trigger) merge_node(due, due_node, levels_[due_node.level]);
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
    std::uint32_t count = node.count;
    assert(count >= 1 && count <= slots_per_node && "rt16_book::cancel: handle is stale or already cancelled");
    __m128i trow = _mm_loadu_si128(reinterpret_cast<const __m128i*>(node.tags));
    std::uint32_t hits = static_cast<std::uint32_t>(
                              _mm_movemask_epi8(_mm_cmpeq_epi8(trow, _mm_set1_epi8(static_cast<char>(tag))))) &
                          ((1u << count) - 1);
    assert(hits != 0 && "rt16_book::cancel: handle is stale or already cancelled");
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
      if constexpr (merge_delay > 0) {
        if (is_merge_trigger(node.count)) {
          // Only prefetch the neighbours and the identity row here; the merge itself waits
          // merge_delay cancels, by which time these lines should have arrived.
          if (node.next != nil) _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.next]), _MM_HINT_T0);
          if (node.prev != nil) _mm_prefetch(reinterpret_cast<const char*>(&nodes_[node.prev]), _MM_HINT_T0);
          _mm_prefetch(reinterpret_cast<const char*>(id_row(node_idx)), _MM_HINT_T0);
          pend_[pend_cursor_ & (ring_size - 1)] = node_idx;
        }
      } else if (is_merge_trigger(node.count)) {
        merge_node(node_idx, node, level);
      }
    }
    if constexpr (has_merge && merge_delay > 0) ++pend_cursor_;
  }

  // Match up to `qty` resting lots out of `book` (not a flat level index -- a book index in
  // [0, num_books)), calling fill(order_id, quantity) once per resting order touched, in queue
  // order, oldest price-time priority first across the book's levels. Returns the quantity
  // actually filled, which is less than qty only if the book runs out of resting liquidity.
  //
  // fill runs while the node it reads is mid-update (its running totals and tags may already be
  // partially rewritten for this match), so fill must never call back into this book, directly or
  // indirectly. match() is unconditionally noexcept: a throwing fill would leave a node
  // half-updated with no safe way to unwind, so std::terminate is the only sound outcome.
  template <class Fill>
    requires std::invocable<Fill&, order_id, std::uint32_t>
  std::uint32_t match(std::uint32_t book, std::uint32_t qty, Fill&& fill) noexcept {
    assert(book < num_books_ && "rt16_book::match: book index out of range");
    std::uint32_t remaining = qty;
    while (remaining != 0) {
      std::uint32_t g = best_level(book);
      if (g == nil) break;
      level_entry& level = levels_[g];
      std::uint32_t n = level.head;
      node_type& node = nodes_[n];
      const order_id* ids = id_row(n);
      std::uint32_t count = node.count;
      [[assume(count >= 1 && count <= slots_per_node)]];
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

  // Stage 1 (call about 8 messages before the matching cancel()): with id_table, prefetch the ID
  // table slot h names; without it, h already names the node directly, so prefetch that. Safe (and
  // branch-free) to call with a default handle for a non-cancel message -- see the handle doc
  // comment above -- since a default handle's index/node is 0, always in bounds, and this only
  // computes an address to prefetch: a prefetch never faults, even on cold or never-touched memory.
  // Stage 2 below is different: with id_table it READS the table entry at that index, so it is
  // only safe when id_capacity > 0.
  void prefetch_cancel(handle h) const noexcept {
    if constexpr (has_id_table) _mm_prefetch(reinterpret_cast<const char*>(&loc_[static_cast<std::size_t>(h.value_)]), _MM_HINT_T0);
    else _mm_prefetch(reinterpret_cast<const char*>(&nodes_[static_cast<std::uint32_t>(h.value_ >> 4)]), _MM_HINT_T0);
  }
  // Stage 2 (call about 4 messages before the matching cancel(), i.e. 4 messages after the
  // matching prefetch_cancel() call with the SAME handle): with id_table, the table slot
  // prefetch_cancel() touched earlier should have landed by now, so prefetch the node it names.
  // Without id_table, stage 1 already prefetched the node directly; stage 2 is then a no-op.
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
  [[nodiscard]] order_id* id_row(std::uint32_t node_idx) noexcept {
    return id_rows_ + static_cast<std::size_t>(node_idx) * slots_per_node;
  }
  [[nodiscard]] const order_id* id_row(std::uint32_t node_idx) const noexcept {
    return id_rows_ + static_cast<std::size_t>(node_idx) * slots_per_node;
  }

  [[nodiscard]] handle make_handle(std::uint32_t node_idx, std::uint32_t tag, order_id id) noexcept {
    std::uint32_t packed = (node_idx << 4) | tag;
    if constexpr (has_id_table) {
      assert(static_cast<std::size_t>(id) < id_capacity_ && "rt16_book::add: order_id must be below id_capacity");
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
    assert(fresh_ < node_capacity_ && "rt16_book: node pool exhausted -- construct with a larger node_capacity");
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
        level.cache = (static_cast<std::uint32_t>(prev_node.cum[prev_node.count - 1]) << 16) | prev_node.free_tags;
      }
    }
    // Deferred-merge ring: mark this node dead so a merge coming due later, after this node has
    // been freed (and maybe reused for something else entirely), can tell and skip it. cancel()'s
    // own drop leaves count at 0 already via the decrement above only when count was 1 to begin
    // with; merge_node()'s drop does not touch count at all, so the marker has to live here to
    // cover both paths.
    if constexpr (has_merge && merge_delay > 0) node.count = 0;
    node.next = free_head_;
    free_head_ = idx;
  }

  [[nodiscard]] static bool is_merge_trigger(std::uint32_t count) noexcept {
    for (auto t : Config::merge_triggers)
      if (count == t) return true;
    return false;
  }

  // Append node n into its prev neighbour, or else prepend it into its next neighbour, when
  // either has room (the merged node's order count and both nodes' last running totals must each
  // fit in a node). Queue order is preserved: prev's orders, then n's, then next's. n is freed
  // exactly once, via drop_node(), on whichever path (if either) succeeds.
  void merge_node(std::uint32_t n, node_type& node, level_entry& level) noexcept {
    std::uint32_t count_n = node.count, last_n = node.cum[count_n - 1];
    std::uint32_t p = node.prev;
    if (p != nil) {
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
        // If n was the tail, prev_node becomes the new tail; drop_node (below) reloads the tail
        // cache from prev_node, whose cum/free_tags are already updated above.
        drop_node(n, node, level);
        return;
      }
    }
    std::uint32_t x = node.next;
    if (x != nil) {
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
  std::size_t id_capacity_;    // only meaningful when has_id_table; bounds the make_handle() assert
  std::uint32_t num_books_;    // bounds the match() assert
  std::uint64_t total_lots_ = 0;
  // Deferred-merge ring (only used when has_merge && merge_delay > 0): up to ring_size node
  // indices awaiting their merge attempt, each due merge_delay cancels after it was scheduled.
  std::array<std::uint32_t, ring_size> pend_{};
  std::uint32_t pend_cursor_ = 0;
};

}  // namespace lob
