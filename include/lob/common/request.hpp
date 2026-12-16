// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/request.hpp -- what both engines (rt16_engine, classic_engine) share:
// the 32-byte request a client sends, a view over requests lying in memory
// the caller owns, and the default memory resource, which uses huge pages.
// Needs C++26 (the project standard; std::start_lifetime_as alone needs C++23).
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <new>
#include <ranges>
#include <type_traits>

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

namespace detail {

// Default allocator for the engines' big pools. On Linux it maps memory in
// 2 MiB multiples and asks the OS for huge pages, so a big pool needs few
// address-translation (TLB) entries. Elsewhere it uses new and delete.
class huge_page_memory_resource final : public std::pmr::memory_resource {
  static constexpr std::size_t huge_page_size = std::size_t{1} << 21;
  void* do_allocate(std::size_t bytes,
                    [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    std::size_t mapped_bytes =
        (bytes + huge_page_size - 1) & ~(huge_page_size - 1);
    void* memory = mmap(nullptr, mapped_bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) [[unlikely]] {
      throw std::bad_alloc();
    }
    madvise(memory, mapped_bytes, MADV_HUGEPAGE);
    return memory;
#else
    return std::pmr::new_delete_resource()->allocate(bytes, align);
#endif
  }
  void do_deallocate(void* memory, std::size_t bytes,
                     [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    munmap(memory, (bytes + huge_page_size - 1) & ~(huge_page_size - 1));
#else
    std::pmr::new_delete_resource()->deallocate(memory, bytes, align);
#endif
  }
  [[nodiscard]] bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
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
static_assert(sizeof(request) == request_bytes &&
              alignof(request) == request_alignment);
static_assert(2 * request_bytes == 64,
              "two requests are meant to fill one 64-byte cache line");
static_assert(std::is_trivially_copyable_v<request> &&
              std::is_standard_layout_v<request>);

// A view of `count` requests that start `stride` bytes apart in memory the
// caller owns, such as a received Aeron block. Nothing is copied: process()
// reads the bytes where they landed. std::start_lifetime_as tells the
// compiler those bytes may be read as requests, although this program never
// built them. `first` must be 8-aligned and the memory must hold `count`
// requests.
class strided_requests : public std::ranges::view_interface<strided_requests> {
 public:
  class iterator {
   public:
    using value_type = request;
    using difference_type = std::ptrdiff_t;
    iterator() = default;
    iterator(const std::byte* address, std::size_t stride) noexcept
        : address_(address), stride_(static_cast<difference_type>(stride)) {}
    [[nodiscard]] const request& operator*() const noexcept {
      return *std::start_lifetime_as<request>(address_);
    }
    [[nodiscard]] const request* operator->() const noexcept {
      return std::start_lifetime_as<request>(address_);
    }
    [[nodiscard]] const request& operator[](
        difference_type steps) const noexcept {
      return *(*this + steps);
    }
    iterator& operator++() noexcept { return *this += 1; }
    iterator operator++(int) noexcept {
      iterator before = *this;
      ++*this;
      return before;
    }
    iterator& operator--() noexcept { return *this -= 1; }
    iterator operator--(int) noexcept {
      iterator before = *this;
      --*this;
      return before;
    }
    iterator& operator+=(difference_type steps) noexcept {
      address_ += steps * stride_;
      return *this;
    }
    iterator& operator-=(difference_type steps) noexcept {
      return *this += -steps;
    }
    [[nodiscard]] friend iterator operator+(iterator it,
                                            difference_type steps) noexcept {
      return it += steps;
    }
    [[nodiscard]] friend iterator operator+(difference_type steps,
                                            iterator it) noexcept {
      return it += steps;
    }
    [[nodiscard]] friend iterator operator-(iterator it,
                                            difference_type steps) noexcept {
      return it -= steps;
    }
    [[nodiscard]] friend difference_type operator-(
        const iterator& lhs, const iterator& rhs) noexcept {
      return (lhs.address_ - rhs.address_) / lhs.stride_;
    }
    [[nodiscard]] friend bool operator==(const iterator& lhs,
                                         const iterator& rhs) noexcept {
      return lhs.address_ == rhs.address_;
    }
    [[nodiscard]] friend auto operator<=>(const iterator& lhs,
                                          const iterator& rhs) noexcept {
      return lhs.address_ <=> rhs.address_;
    }

   private:
    const std::byte* address_ = nullptr;
    difference_type stride_ = 1;
  };

  strided_requests() = default;
  strided_requests(const std::byte* first, std::size_t stride,
                   std::size_t count) noexcept
      : first_(first), stride_(stride), count_(count) {}
  [[nodiscard]] iterator begin() const noexcept { return {first_, stride_}; }
  [[nodiscard]] iterator end() const noexcept {
    return {first_ + (stride_ * count_), stride_};
  }
  [[nodiscard]] std::size_t size() const noexcept { return count_; }

 private:
  const std::byte* first_ = nullptr;
  std::size_t stride_ = sizeof(request);
  std::size_t count_ = 0;
};

}  // namespace lob
