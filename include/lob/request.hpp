// lob/request.hpp -- types shared by the lob engines (rt16_engine,
// classic_engine): the 32-byte wire request, a strided view of requests in
// memory the caller owns, and the default huge-page memory resource.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory_resource>
#include <new>
#include <ranges>
#include <type_traits>

#ifdef __linux__
#include <sys/mman.h>
#endif

namespace lob {

namespace detail {

// Default allocator for the node pool and ticket table. On Linux it mmaps in
// 2 MiB multiples and asks for huge pages, so a big pool needs few TLB
// entries. Elsewhere it uses new and delete.
class huge_page_memory_resource final : public std::pmr::memory_resource {
  static constexpr std::size_t huge_page_size = std::size_t{1} << 21;
  void* do_allocate(std::size_t bytes,
                    [[maybe_unused]] std::size_t align) override {
#ifdef __linux__
    std::size_t sz = (bytes + huge_page_size - 1) & ~(huge_page_size - 1);
    void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) [[unlikely]] {
      throw std::bad_alloc();
    }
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

enum class request_type : std::uint8_t { add, cancel, amend };

// The client's own account or trader id, stored with a resting order and
// reported back in fills. The engine never sees client order ids; "order id"
// in the engines means the handle (the exchange order id) only.
using owner_id = std::uint32_t;

// One wire request, 32 bytes, no pointers: half a cache line behind a 32-byte
// frame header. Fields a type does not use are 0. side and tif hold the
// engine's side and time_in_force values.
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
static_assert(sizeof(request) == 32 && alignof(request) == 8);
static_assert(std::is_trivially_copyable_v<request> &&
              std::is_standard_layout_v<request>);

// Requests laid `stride` bytes apart in memory the caller owns (an Aeron
// block, say), viewed in place. `first` must be 8-aligned and the memory must
// hold `count` requests.
class strided_requests : public std::ranges::view_interface<strided_requests> {
 public:
  class iterator {
   public:
    using value_type = request;
    using difference_type = std::ptrdiff_t;
    iterator() = default;
    iterator(const std::byte* p, std::size_t stride) noexcept
        : p_(p), stride_(static_cast<difference_type>(stride)) {}
    [[nodiscard]] const request& operator*() const noexcept {
      return *std::start_lifetime_as<request>(p_);
    }
    [[nodiscard]] const request* operator->() const noexcept {
      return std::start_lifetime_as<request>(p_);
    }
    [[nodiscard]] const request& operator[](difference_type n) const noexcept {
      return *(*this + n);
    }
    iterator& operator++() noexcept { return *this += 1; }
    iterator operator++(int) noexcept {
      iterator t = *this;
      ++*this;
      return t;
    }
    iterator& operator--() noexcept { return *this -= 1; }
    iterator operator--(int) noexcept {
      iterator t = *this;
      --*this;
      return t;
    }
    iterator& operator+=(difference_type n) noexcept {
      p_ += n * stride_;
      return *this;
    }
    iterator& operator-=(difference_type n) noexcept { return *this += -n; }
    [[nodiscard]] friend iterator operator+(iterator i,
                                            difference_type n) noexcept {
      return i += n;
    }
    [[nodiscard]] friend iterator operator+(difference_type n,
                                            iterator i) noexcept {
      return i += n;
    }
    [[nodiscard]] friend iterator operator-(iterator i,
                                            difference_type n) noexcept {
      return i -= n;
    }
    [[nodiscard]] friend difference_type operator-(const iterator& a,
                                                   const iterator& b) noexcept {
      return (a.p_ - b.p_) / a.stride_;
    }
    [[nodiscard]] friend bool operator==(const iterator& a,
                                         const iterator& b) noexcept {
      return a.p_ == b.p_;
    }
    [[nodiscard]] friend auto operator<=>(const iterator& a,
                                          const iterator& b) noexcept {
      return a.p_ <=> b.p_;
    }

   private:
    const std::byte* p_ = nullptr;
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
