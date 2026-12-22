// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/price_ladder.hpp -- how the engines number their price books and price
// levels, and the bitmap that records which levels hold orders. Both
// rt_engine and classic_engine use it.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <vector>

#include "lob/common/request.hpp"

namespace lob {

// The smallest number of levels, at least `levels`, whose level table is an odd
// number of whole 64-byte cache lines. A policy whose books are wide should set
// levels_per_book to this: staggered_levels(4096) is 4100.
//
// The problem. A cache does not let a line go anywhere: its address picks one
// small "set" of places, and addresses a large power of two apart pick the same
// set. Level tables lie one after another, so with 4,096 levels of 16 bytes each
// book's table is exactly 64 KiB, and the same price on the same side of every
// instrument picks the same set. (One instrument's buy and sell tables run in
// opposite directions, so this is a clash between instruments.) Instruments that
// trade near the same price then push each other's lines out, although the rest
// of the cache is idle. On huge pages nothing scrambles this, because
// neighbouring 4 KB pieces stay neighbours in physical memory.
//
// The cure. A few spare levels make each table an odd number of lines, so each
// book starts one set further round than the one before. The extra levels are
// never used by a caller whose prices stay below `levels`.
//
// The cost. Above 4,096 levels the bitmap gains a third layer: about 0.1-0.3 ns
// on one instrument, measured on the perf box. 128 against 132 levels made no
// difference there.
//
// `entry_bytes` is the size of a level entry: 16 (rt16 and classic_engine) or
// 32 (rt32). It must divide 64.
[[nodiscard]] constexpr std::uint32_t staggered_levels(
    std::uint32_t levels, std::uint32_t entry_bytes = 16) noexcept {
  const std::uint32_t levels_per_line = 64 / entry_bytes;
  std::uint32_t lines = (levels + levels_per_line - 1) / levels_per_line;
  lines |= 1U;  // the next odd number, if it is even
  return lines * levels_per_line;
}
static_assert(staggered_levels(4096) == 4100);
static_assert(staggered_levels(4096, 32) == 4098);
static_assert(staggered_levels(128) == 132);
static_assert(staggered_levels(128, 32) == 130);
static_assert(staggered_levels(4100) == 4100);

}  // namespace lob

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
  static constexpr u32 books_per_instrument = 2;
  // The number of buy and sell books across all instruments.
  [[nodiscard]] static constexpr u32 book_count(u32 instrument_count) noexcept {
    return instrument_count * books_per_instrument;
  }
  [[nodiscard]] static constexpr u32 book_index(u32 instrument,
                                                side book_side) noexcept {
    return (instrument * books_per_instrument) + static_cast<u32>(book_side);
  }
  [[nodiscard]] static constexpr u32 instrument_of(u32 book) noexcept {
    return book / books_per_instrument;
  }
  // Picks a book side from the request byte even when its side is invalid.
  [[nodiscard]] static constexpr side side_hint(std::uint8_t raw_side) noexcept {
    return static_cast<side>(raw_side & (books_per_instrument - 1U));
  }
  [[nodiscard]] static constexpr side side_of(u32 book) noexcept {
    return static_cast<side>(book & (books_per_instrument - 1U));
  }

  // A level's index is its book's first level plus its ladder position.
  [[nodiscard]] static constexpr u32 book_base(u32 book) noexcept {
    return book * levels_per_book;
  }
  [[nodiscard]] static constexpr u32 level_index(u32 book,
                                                 u32 ladder) noexcept {
    return book_base(book) + ladder;
  }
  // A level index with wide arithmetic for walking the levels in storage.
  [[nodiscard]] static constexpr u64 storage_level_index(u64 book,
                                                 u32 ladder) noexcept {
    return book * levels_per_book + ladder;
  }
  [[nodiscard]] static constexpr u32 book_of(u32 level_index) noexcept {
    return level_index / levels_per_book;
  }
  [[nodiscard]] static constexpr u32 ladder_of(u32 level_index) noexcept {
    return level_index - book_base(book_of(level_index));
  }
};

// Which levels hold orders, and which level is each book's best.
//
// What it keeps, per book:
//  - one bit per level, set while the level holds an order (layer 0);
//  - one bit per 64-bit word of the layer below, set while that word has any
//    bit set (layer 1), and so on, one layer on top of another, until a layer
//    fits in a single word;
//  - the level index of the book's best price, remembered, or `none`.
//
// Why. The crossing check of every add and the "next level" step of every
// match need the best level. Walking the bitmap from ladder position 0 costs
// more the wider the book is and the further from position 0 the market sits
// (4,096 levels with the market at 2,049 is 32 empty words, four cache lines,
// each time). Remembering the best makes the common read one load. The layers
// make the rare search, when the best level empties, a few steps whatever the
// width.
//
// The two-level search, worked. 4,096 levels = 64 words of 64 levels, so
// layer 1 is one word with one bit per word. Say the only occupied levels are
// 2,049 and 3,000. Level 2,049 is bit 1 of word 32 (2,049 = 32 * 64 + 1), so
// word 32 has bit 1 set and the summary word has bit 32 set; level 3,000 is
// bit 56 of word 46, so summary bit 46. Finding the best level:
//
//   summary word:  lowest set bit is 32            -> word 32
//   word 32:       lowest set bit is 1             -> level 32 * 64 + 1 = 2,049
//
// Two steps, whatever the other 4,094 levels hold. A book of up to 64 levels
// is one word and one step. A book wider than 4,096 levels (64 * 64) gets a
// third layer, so one more step, and so on: the number of layers is fixed at
// compile time from levels_per_book.
//
// Keeping it right. set() sets the bit in every layer, without looking.
// clear() clears the bit in layer 0, and clears the bit in the next layer only
// if that word became zero, and so on up. The remembered best is updated in
// the same two calls, which are the only places an engine changes occupancy:
// set() lowers it if the new level is better, and clear() searches again only
// if the level cleared was the best.
//
// LOB_LADDER_SEARCH_SCAN builds the older version instead: one layer, no
// remembered best, best_level() walking the words from position 0. It exists
// so the two can be timed against each other.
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

#ifdef LOB_LADDER_SEARCH_SCAN
  occupancy(u32 book_count, std::pmr::memory_resource& memory)
      : words_(word_count(book_count), 0, &memory) {}
  // The room the bitmap takes in an engine's table_block.
  [[nodiscard]] static constexpr std::size_t table_bytes(
      u32 book_count) {
    return table_bytes_for<u64>(word_count(book_count));
  }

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
  // Whether the level is marked occupied. Used only by contracts: a level
  // that holds orders must be marked, or no "best price" fact can see it.
  [[nodiscard]] bool is_set(u32 level_index) const noexcept {
    const u32 book = layout::book_of(level_index);
    const u32 local = level_index % LevelsPerBook;
    return ((words_[(static_cast<std::size_t>(book) * words_per_book) +
                    (local / bits_per_word)] >>
             (local % bits_per_word)) &
            1) != 0;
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
  // The best level found afresh from the bitmap. Here that is what
  // best_level() does anyway, so a contract comparing the two cannot fail.
  [[nodiscard]] u32 recomputed_best(u32 book) const noexcept {
    return best_level(book);
  }

 private:
  [[nodiscard]] static constexpr std::size_t word_count(
      u32 book_count) noexcept {
    return static_cast<std::size_t>(book_count) * words_per_book;
  }

  std::pmr::vector<u64> words_;
#else
 private:
  // How many layers a book needs, and where each starts inside the book's
  // run of words. words_in_layer[0] is words_per_book; each next layer has one
  // bit per word of the one below, so ceil(that / 64) words; the last layer
  // is one word.
  // The most layers a book can have, so the arrays below never overflow (the
  // shape is built at compile time, so an overflow would be a compile error).
  // Layer 0 has one bit per level, and each layer above has one bit per word
  // of the layer below, so each is bits_per_word (64) times smaller: a book of
  // up to 2^32 levels needs ceil(32 / 6) = 6 layers. The arrays have two spare
  // entries.
  static constexpr u32 max_layers =
      (std::numeric_limits<u32>::digits + std::countr_zero(bits_per_word) - 1) /
      std::countr_zero(bits_per_word);
  struct shape_type {
    u32 layers;
    std::array<u32, max_layers + 2> words_in_layer;
    std::array<u32, max_layers + 2> first_word;  // offset within the book's words
    u32 words_per_book_total;
  };
  static constexpr shape_type make_shape() {
    shape_type shape{};
    u32 words = words_per_book;
    u32 total = 0;
    for (;;) {
      shape.words_in_layer[shape.layers] = words;
      shape.first_word[shape.layers] = total;
      total += words;
      ++shape.layers;
      if (words == 1) {
        break;
      }
      words = (words + bits_per_word - 1) / bits_per_word;
    }
    shape.words_per_book_total = total;
    return shape;
  }
  static constexpr shape_type shape = make_shape();
  static constexpr u32 layers = shape.layers;
  static constexpr u32 top = layers - 1;

 public:
  // The best prices come first in `memory`: they are read on every add.
  occupancy(u32 book_count, std::pmr::memory_resource& memory)
      : best_(book_count, none, &memory),
        words_(word_count(book_count), 0, &memory) {}
  // The room both tables take in an engine's table_block.
  [[nodiscard]] static constexpr std::size_t table_bytes(
      u32 book_count) {
    return table_bytes_for<u32>(book_count) +
           table_bytes_for<u64>(word_count(book_count));
  }

  // Marks a level occupied. Sets its bit in every layer, then lowers the
  // book's remembered best if this level is better.
  void set(u32 level_index) noexcept {
    const u32 book = layout::book_of(level_index);
    u64* base = book_words(book);
    u32 bit = level_index % LevelsPerBook;
    for (u32 layer = 0; layer < layers; ++layer) {
      base[shape.first_word[layer] + (bit / bits_per_word)] |=
          u64{1} << (bit % bits_per_word);
      bit /= bits_per_word;
    }
    if (best_[book] == none || level_index < best_[book]) {
      best_[book] = level_index;
    }
  }
  // Marks a level empty. Clears its bit, and the bit above it only if its
  // word is now zero, and so on up. If it was the best level, finds the next
  // best (or `none`).
  void clear(u32 level_index) noexcept {
    const u32 book = layout::book_of(level_index);
    u64* base = book_words(book);
    u32 bit = level_index % LevelsPerBook;
    for (u32 layer = 0; layer < layers; ++layer) {
      u64& word = base[shape.first_word[layer] + (bit / bits_per_word)];
      word &= ~(u64{1} << (bit % bits_per_word));
      if (word != 0) {
        break;
      }
      bit /= bits_per_word;
    }
    if (best_[book] == level_index) {
      best_[book] = search(book);
    }
  }
  // Whether the level is marked occupied (its bit in the bottom layer). Used
  // only by contracts: a level that holds orders must be marked, or no "best
  // price" fact can see it.
  [[nodiscard]] bool is_set(u32 level_index) const noexcept {
    const u32 local = level_index % LevelsPerBook;
    return ((book_words(layout::book_of(level_index))[shape.first_word[0] +
                                                      (local / bits_per_word)] >>
             (local % bits_per_word)) &
            1) != 0;
  }
  // The level index of the book's best price (its lowest occupied ladder
  // position), or `none` if the book is empty: the remembered value, one
  // load. Forced inline so the check for "does this order cross" makes no
  // call.
  [[nodiscard, gnu::always_inline]] u32 best_level(u32 book) const noexcept {
    return best_[book];
  }
  // The best level found afresh from the layers, ignoring the remembered
  // value. A contract compares the two, on both sides of the instrument, after
  // every add and every cancel or amend of a live order: if the remembered
  // best ever drifts from the bitmap, they differ.
  [[nodiscard]] u32 recomputed_best(u32 book) const noexcept {
    return search(book);
  }

 private:
  [[nodiscard]] static constexpr std::size_t word_count(
      u32 book_count) noexcept {
    return static_cast<std::size_t>(book_count) * shape.words_per_book_total;
  }
  [[nodiscard]] u64* book_words(u32 book) noexcept {
    return words_.data() +
           (static_cast<std::size_t>(book) * shape.words_per_book_total);
  }
  [[nodiscard]] const u64* book_words(u32 book) const noexcept {
    return words_.data() +
           (static_cast<std::size_t>(book) * shape.words_per_book_total);
  }
  // The lowest occupied level of a book, found from the top layer down: the
  // lowest set bit of the top word names a word of the layer below, and so on
  // to layer 0. One step per layer, none of them a loop over words.
  [[nodiscard]] u32 search(u32 book) const noexcept {
    const u64* base = book_words(book);
    const u64 top_word = base[shape.first_word[top]];
    if (top_word == 0) {
      return none;
    }
    u32 position = static_cast<u32>(std::countr_zero(top_word));
    for (u32 layer = top; layer > 0; --layer) {
      const u64 word =
          base[shape.first_word[layer - 1] + position];
      position = (position * bits_per_word) +
                 static_cast<u32>(std::countr_zero(word));
    }
    return (book * LevelsPerBook) + position;
  }

  std::pmr::vector<u32> best_;  // per book: best level index, or none
  std::pmr::vector<u64> words_;
#endif
};

}  // namespace lob::detail
