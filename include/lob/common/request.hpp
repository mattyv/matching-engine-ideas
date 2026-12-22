// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/request.hpp -- what both engines (rt_engine, classic_engine) share:
// the 32-byte request a client sends, a view over requests lying in memory
// the caller owns, the default memory resource, which uses huge pages, and the
// one block of that memory that holds all of an engine's tables.
// Needs C++26 (the project standard; std::start_lifetime_as alone needs C++23).
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <ranges>
#include <type_traits>

#include "lob/common/contract.hpp"

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

namespace detail {

inline constexpr std::size_t huge_page_size = std::size_t{1} << 21;

// Rounds a byte count up to a whole number of huge pages.
[[nodiscard]] constexpr std::size_t rounded_to_huge_pages(
    std::size_t bytes) noexcept {
  return (bytes + huge_page_size - 1) & ~(huge_page_size - 1);
}

#ifdef __linux__
// A private, zero-filled, read-write mapping, or MAP_FAILED.
[[nodiscard]] inline void* map_anonymous(std::size_t bytes,
                                         int extra_flags) noexcept {
  return mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS | extra_flags, -1, 0);
}

// 2 MiB pages from the pool that vm.nr_hugepages reserves. The kernel sets
// them aside during mmap, so a pool that is too small fails here (a hugetlb
// cgroup limit or a forked child can still SIGBUS later). Never add
// MAP_NORESERVE: the shortage would then be a SIGBUS at first touch.
[[nodiscard]] inline void* map_reserved_huge_pages(std::size_t bytes) noexcept {
  return map_anonymous(bytes, MAP_HUGETLB | MAP_HUGE_2MB);
}

// Ordinary pages that the kernel is asked to back with transparent huge pages.
[[nodiscard]] inline void* map_transparent_huge_pages(
    std::size_t bytes) noexcept {
  void* memory = map_anonymous(bytes, 0);
  if (memory != MAP_FAILED) [[likely]] {
    madvise(memory, bytes, MADV_HUGEPAGE);
  }
  return memory;
}

// `bytes` must be a whole number of huge pages; MAP_FAILED if neither kind of
// mapping can be made. Release either kind with munmap(memory, bytes).
[[nodiscard]] inline void* map_huge_pages(std::size_t bytes) noexcept {
  void* memory = map_reserved_huge_pages(bytes);
  if (memory == MAP_FAILED) {
    memory = map_transparent_huge_pages(bytes);
  }
  return memory;
}
#endif

// Default allocator for the engines' memory. On Linux it maps memory in
// 2 MiB multiples on huge pages, so a big engine needs few address-translation
// (TLB) entries. It takes them from the reserved pool (vm.nr_hugepages) when
// that has room, so that with transparent_hugepage=never the engine is still
// on huge pages; otherwise it asks for transparent huge pages. An engine asks
// for all its tables in one piece (table_block below), so the reserved pool
// must have room for the whole engine: if it is too small, all of it falls
// back to transparent huge pages. Elsewhere it uses new and delete.
class huge_page_memory_resource final : public std::pmr::memory_resource {
  // mmap returns page-aligned memory and promises no more, so a request for a
  // larger alignment than the smallest page (say 8192) is refused with std::bad_alloc rather than
  // handed memory that may be misaligned.
  static constexpr std::size_t page_size = 4096;
  [[noreturn, gnu::cold, gnu::noinline]] static void refuse_allocation() {
    throw std::bad_alloc();
  }

  void* do_allocate(std::size_t bytes,
                    [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    if (align > page_size) [[unlikely]] {
      refuse_allocation();
    }
    void* memory = map_huge_pages(rounded_to_huge_pages(bytes));
    if (memory == MAP_FAILED) [[unlikely]] {
      throw std::bad_alloc();
    }
    return memory;
#else
    return std::pmr::new_delete_resource()->allocate(bytes, align);
#endif
  }
  void do_deallocate(void* memory, std::size_t bytes,
                     [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    munmap(memory, rounded_to_huge_pages(bytes));
#else
    std::pmr::new_delete_resource()->deallocate(memory, bytes, align);
#endif
  }
  [[nodiscard]] bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};

// Every table in a table_block starts on a multiple of this. Two cache lines:
// no 16, 32 or 64-byte entry straddles a line, and a 128-byte id row keeps the
// pair of lines it had when it had a mapping to itself.
inline constexpr std::size_t table_alignment = 128;

// The room one table takes in a table_block, padding included. A size so large
// that the padding or the multiplication would wrap round is refused with
// std::bad_alloc, rather than turned into a small block.
[[nodiscard]] constexpr std::size_t table_span(std::size_t bytes) {
  if (bytes > std::numeric_limits<std::size_t>::max() - (table_alignment - 1))
      [[unlikely]] {
    throw std::bad_alloc();
  }
  return (bytes + table_alignment - 1) & ~(table_alignment - 1);
}
template <class Entry>
[[nodiscard]] constexpr std::size_t table_bytes_for(std::size_t count) {
  if (count > std::numeric_limits<std::size_t>::max() / sizeof(Entry))
      [[unlikely]] {
    throw std::bad_alloc();
  }
  return table_span(count * sizeof(Entry));
}

// One allocation from `upstream` that holds all of an engine's tables, taken at
// construction and given back at destruction. The tables are std::pmr::vectors
// on this resource, which hands out the block from the front, in the order they
// are built.
//
// Why one block. The huge-page resource rounds every allocation up to 2 MiB, so
// small tables of their own would each waste a page and a TLB entry, and would
// all start at the same cache-set offset.
//
// `bytes` must be the sum of table_bytes_for() over the tables, so that they
// fill the block exactly (full()). A table that does not fit throws
// std::bad_alloc: the block does not ask `upstream` for more. `upstream` must
// outlive the block, and a block cannot be moved or copied.
class table_block final : public std::pmr::memory_resource {
 public:
  table_block(std::size_t bytes, std::pmr::memory_resource& upstream)
      : upstream_(upstream),
        bytes_(bytes),
        data_(static_cast<std::byte*>(
            upstream.allocate(bytes, table_alignment))) {}
  table_block(const table_block&) = delete;
  table_block& operator=(const table_block&) = delete;
  table_block(table_block&&) = delete;
  table_block& operator=(table_block&&) = delete;
  ~table_block() override {
    upstream_.deallocate(data_, bytes_, table_alignment);
  }

  [[nodiscard]] std::size_t size() const noexcept { return bytes_; }
  // Has every byte been handed out? Not so if a table was built elsewhere, or
  // if `bytes` was more than the tables need.
  [[nodiscard]] bool full() const noexcept { return used_ == bytes_; }

 private:
  void* do_allocate(std::size_t bytes, std::size_t align) override {
    const std::size_t span = table_span(bytes);
    if (align > table_alignment || span > bytes_ - used_) [[unlikely]] {
      throw std::bad_alloc();
    }
    void* table = data_ + used_;
    used_ += span;
    return table;
  }
  // The block is given back whole, by the destructor.
  void do_deallocate(void*, std::size_t, std::size_t) override {}
  [[nodiscard]] bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource& upstream_;
  std::size_t bytes_;
  std::byte* data_;
  std::size_t used_ = 0;
};

}  // namespace detail

// The shared huge-page allocator. The engines use it unless given another.
[[nodiscard]] inline std::pmr::memory_resource& huge_page_resource() noexcept {
  static detail::huge_page_memory_resource instance;
  return instance;
}

// What a request asks for.
enum class request_type : std::uint8_t { add, cancel, amend };

// The numbers stored in request::side and request::tif.
enum class side : std::uint8_t { buy, sell };
[[nodiscard]] constexpr side opposite(side order_side) noexcept {
  return order_side == side::buy ? side::sell : side::buy;
}
// rest: any part not traded stays in the book. immediate_or_cancel: any part
// not traded is dropped.
enum class time_in_force : std::uint8_t { rest, immediate_or_cancel };

// The client's own account or trader id. It is stored with a resting order
// and reported back in fills. The engine never sees client order ids: "order
// id" in the engines always means the handle (the exchange order id).
using owner_id = std::uint32_t;

// One request, 32 bytes with no pointers. Two fit in a 64-byte cache line, and
// a block of them can be read in place from memory that another process
// wrote. A field that a request type does not use is 0. `side` and `tif` hold
// the numbers of side and time_in_force.
struct request {
  std::uint64_t handle;       // cancel, amend: the handle value from add()
  std::uint32_t owner;        // add: the client's own account/trader id
  std::uint32_t reserved0;    // 0; future location hint
  std::uint32_t instrument;   // add; cancel, amend: a look-ahead hint only
  std::uint32_t price;        // add, amend
  std::uint32_t qty;          // add, amend
  std::uint8_t type;          // request_type
  std::uint8_t side;  // add; amend: a look-ahead hint only, never trusted
  std::uint8_t tif;
  std::uint8_t flags;  // reserved, 0
};
// The record's size and alignment, named. Aeron frames and the producers rely
// on them, and "two to a cache line" below is checked, not assumed.
inline constexpr std::size_t request_bytes = 32;
inline constexpr std::size_t request_alignment = 8;
inline constexpr std::size_t cache_line_size_bytes = 64;
static_assert(sizeof(request) == request_bytes &&
              alignof(request) == request_alignment);
static_assert(2 * request_bytes == cache_line_size_bytes,
              "two requests are meant to fill one 64-byte cache line");
static_assert(std::is_trivially_copyable_v<request> &&
              std::is_standard_layout_v<request>);

// A view of `count` requests that start `stride` bytes apart in memory the
// caller owns, such as a received Aeron block. Nothing is copied: process()
// reads the bytes where they landed. std::start_lifetime_as tells the
// compiler those bytes may be read as requests, although this program never
// built them.
//
// What memory must exist. Record i starts at `first + i * stride` and takes
// request_bytes (32) bytes from there, so the last record must fit in the
// buffer; nothing is needed after it. Example: two requests 64 bytes apart
// need 64 + 32 = 96 bytes, not 128. Every record must be 8-aligned
// (request_alignment), so `first` must be 8-aligned and, with more than one
// record, `stride` must be a multiple of 8 (a stride of 36 would put the
// second record at a misaligned address) and at least 32, so that records do
// not overlap. Compare only iterators of the same view: they compare by record
// number.
//
// Why the iterator counts records. An iterator holds the base address, the
// stride and a record number, and forms a byte address only when it is
// dereferenced. end() is record number `count`, and ++ on the last iterator
// moves the number, so neither forms a pointer beyond the buffer in the
// example above (record 2 would start at byte 128, past the 96 that exist).
class strided_requests : public std::ranges::view_interface<strided_requests> {
 public:
  class iterator {
   public:
    using value_type = request;
    using difference_type = std::ptrdiff_t;
    constexpr iterator() = default;
    constexpr iterator(const std::byte* base, std::size_t stride,
                       std::size_t index) noexcept
        : base_(base),
          stride_(static_cast<difference_type>(stride)),
          index_(static_cast<difference_type>(index)) {}
    [[nodiscard]] const request& operator*() const noexcept {
      return *std::start_lifetime_as<request>(base_ + index_ * stride_);
    }
    [[nodiscard]] const request* operator->() const noexcept {
      return std::start_lifetime_as<request>(base_ + index_ * stride_);
    }
    [[nodiscard]] const request& operator[](
        difference_type steps) const noexcept {
      return *(*this + steps);
    }
    constexpr iterator& operator++() noexcept { return *this += 1; }
    constexpr iterator operator++(int) noexcept {
      iterator before = *this;
      ++*this;
      return before;
    }
    constexpr iterator& operator--() noexcept { return *this -= 1; }
    constexpr iterator operator--(int) noexcept {
      iterator before = *this;
      --*this;
      return before;
    }
    constexpr iterator& operator+=(difference_type steps) noexcept {
      index_ += steps;
      return *this;
    }
    constexpr iterator& operator-=(difference_type steps) noexcept {
      return *this += -steps;
    }
    [[nodiscard]] friend constexpr iterator operator+(
        iterator it, difference_type steps) noexcept {
      return it += steps;
    }
    [[nodiscard]] friend constexpr iterator operator+(
        difference_type steps, iterator it) noexcept {
      return it += steps;
    }
    [[nodiscard]] friend constexpr iterator operator-(
        iterator it, difference_type steps) noexcept {
      return it -= steps;
    }
    [[nodiscard]] friend constexpr difference_type operator-(
        const iterator& lhs, const iterator& rhs) noexcept {
      return lhs.index_ - rhs.index_;
    }
    [[nodiscard]] friend constexpr bool operator==(
        const iterator& lhs, const iterator& rhs) noexcept {
      return lhs.index_ == rhs.index_;
    }
    [[nodiscard]] friend constexpr auto operator<=>(
        const iterator& lhs, const iterator& rhs) noexcept {
      return lhs.index_ <=> rhs.index_;
    }

   private:
    const std::byte* base_ = nullptr;
    difference_type stride_ = 1;
    difference_type index_ = 0;
  };

  constexpr strided_requests() = default;
  constexpr strided_requests(const std::byte* first, std::size_t stride,
                             std::size_t count) noexcept
      : first_(first), stride_(stride), count_(count) {
    LOB_PRE(count < 2 || (stride >= request_bytes &&
                          stride % request_alignment == 0));
  }
  [[nodiscard]] constexpr iterator begin() const noexcept {
    return {first_, stride_, 0};
  }
  [[nodiscard]] constexpr iterator end() const noexcept {
    return {first_, stride_, count_};
  }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return count_; }

 private:
  const std::byte* first_ = nullptr;
  std::size_t stride_ = sizeof(request);
  std::size_t count_ = 0;
};
static_assert(std::random_access_iterator<strided_requests::iterator> &&
              std::ranges::random_access_range<strided_requests> &&
              std::ranges::sized_range<strided_requests>);

}  // namespace lob
