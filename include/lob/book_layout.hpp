// lob/book_layout.hpp -- how the engines number their price books and price
// levels, and the bitmap that records which levels hold orders. Both
// rt16_engine and classic_engine use it.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "lob/request.hpp"

namespace lob::detail {

// The numbering. A book is one side (buy or sell) of one instrument. Each book
// has LevelsPerBook price levels, in order along a "ladder": ladder position 0
// is the book's best price. Every level in the engine also has one u32 index
// of its own: its book's first level plus its ladder position.
//
// Example with 128 levels per book. Instrument 1's sell book is book number
// 3. Its level at ladder position 5 has level index 3 * 128 + 5 = 389.
template <std::uint32_t LevelsPerBook>
struct book_layout {
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;

  static constexpr u32 levels_per_book = LevelsPerBook;
  static constexpr u32 bits_per_word = std::numeric_limits<u64>::digits;
  // How many 64-bit words of bitmap one book needs (one bit per level). Fixed
  // at compile time so the search for the best level has a fixed length.
  static constexpr u32 words_per_book =
      (levels_per_book + bits_per_word - 1) / bits_per_word;

  // Turns a price into a ladder position, and a ladder position back into a
  // price (the same formula does both).
  //
  // The problem. The best price is the highest for buyers and the lowest for
  // sellers, so the two sides would need separate matching code.
  //
  // The cure. A sell book stores price p at ladder position p. A buy book
  // stores it upside down, at levels_per_book - 1 - p. Example with 128
  // levels: a buy at 127 is position 0, a buy at 120 is position 7, and a
  // sell at 7 is position 7. Position 0 is then the best price on both sides.
  //
  // Why. Matching and the "does this order cross the book" test become one
  // piece of code with one comparison, and the lowest set bit of the
  // occupancy bitmap is always the best level.
  [[nodiscard]] static constexpr u32 ladder_index(side book_side,
                                                  u32 price) noexcept {
    return book_side == side::sell ? price : levels_per_book - 1 - price;
  }

  // Books are laid out instrument 0 buy, instrument 0 sell, instrument 1 buy,
  // instrument 1 sell, ... so book = instrument * 2 + side (buy 0, sell 1).
  [[nodiscard]] static constexpr u32 book_index(u32 instrument,
                                                side book_side) noexcept {
    return (instrument * 2) + static_cast<u32>(book_side);
  }
  [[nodiscard]] static constexpr u32 instrument_of(u32 book) noexcept {
    return book / 2;
  }
  [[nodiscard]] static constexpr side side_of(u32 book) noexcept {
    return static_cast<side>(book & 1U);
  }

  // A level's index is its book's first level plus its ladder position.
  [[nodiscard]] static constexpr u32 book_base(u32 book) noexcept {
    return book * levels_per_book;
  }
  [[nodiscard]] static constexpr u32 level_index(u32 book,
                                                 u32 ladder) noexcept {
    return book_base(book) + ladder;
  }
  [[nodiscard]] static constexpr u32 book_of(u32 level_index) noexcept {
    return level_index / levels_per_book;
  }
  [[nodiscard]] static constexpr u32 ladder_of(u32 level_index) noexcept {
    return level_index - book_base(book_of(level_index));
  }
};

// One bit per level, set while the level holds an order. It lets the engine
// find a book's best price without walking past empty levels.
template <std::uint32_t LevelsPerBook>
class occupancy {
 private:
  using layout = book_layout<LevelsPerBook>;
  using u32 = std::uint32_t;
  using u64 = std::uint64_t;
  static constexpr u32 bits_per_word = layout::bits_per_word;
  static constexpr u32 words_per_book = layout::words_per_book;

 public:
  // What best_level() returns for a book with no orders.
  static constexpr u32 none = std::numeric_limits<u32>::max();

  explicit occupancy(u32 book_count)
      : words_(static_cast<std::size_t>(book_count) * words_per_book, 0) {}

  void set(u32 level_index) noexcept {
    const u32 book = layout::book_of(level_index);
    const u32 local = level_index % LevelsPerBook;
    words_[(static_cast<std::size_t>(book) * words_per_book) +
           (local / bits_per_word)] |= u64{1} << (local % bits_per_word);
  }
  void clear(u32 level_index) noexcept {
    const u32 book = layout::book_of(level_index);
    const u32 local = level_index % LevelsPerBook;
    words_[(static_cast<std::size_t>(book) * words_per_book) +
           (local / bits_per_word)] &= ~(u64{1} << (local % bits_per_word));
  }
  // The level index of the book's best price (its lowest occupied ladder
  // position), or `none` if the book is empty. Forced inline so the check for
  // "does this order cross" makes no call. Leaving the attribute off was not
  // measured.
  [[nodiscard, gnu::always_inline]] u32 best_level(u32 book) const noexcept {
    const u32 base = book * words_per_book;
    for (u32 word_index = 0; word_index < words_per_book; ++word_index) {
      const u64 word = words_[base + word_index];
      if (word != 0) {
        return (book * LevelsPerBook) + (word_index * bits_per_word) +
               static_cast<u32>(std::countr_zero(word));
      }
    }
    return none;
  }

 private:
  std::vector<u64> words_;
};

}  // namespace lob::detail
