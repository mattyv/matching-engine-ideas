// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/rt16/node.hpp -- the 64-byte node of rt16_engine and its row operations.
//
// A node is the unit rt16_engine stores orders in. This header holds the node
// type and the operations on its rows, and needs nothing else of the engine,
// so it can be included and tested on its own (bench/node_ops_check.cpp).
//
// Needs AVX-512 (BW, VL and VBMI2) or AVX2, and C++26.
//
// How a price level is stored. The orders at one price sit in a list of
// nodes. A node is a 64-byte block, exactly one CPU cache line, holding up to
// 16 orders. An order's position inside its node is its slot (1st, 2nd, ...).
// A node does not store each order's size. It stores running totals: entry i
// is the total size of the orders in slots 0 to i. Example: sizes 5, 3, 10
// are stored as 5, 8, 18.
//
//   price level --> [ node ] --> [ node ] --> [ node ]
//                   16 orders    16 orders    3 orders
//                   oldest                    newest: adds join here
//
//   one node, 64 bytes:
//
//   +------+------+-------+------+-------+------+-------------+-----------+
//   | next | prev | level | free | count | wide | totals x 16 | tags x 16 |
//   |      |      |       | tags |       |      |             |           |
//   |  4   |  4   |   4   |  2   |   1   |  1   |  32 bytes   | 16 bytes  |
//   +------+------+-------+------+-------+------+-------------+-----------+
//
//   slot       0   1   2
//   sizes      5   3  10      what the orders are
//   totals     5   8  18      what the node stores
//
// Why running totals. A trade for 6 lots must find where it stops. One
// compare of the whole row against 6 shows that the first entry of at least 6
// is the second (8). So order 1 fills, order 2 fills 1 of its 3, and the node
// is left holding orders of 2 and 10. A cancel is one subtract from every
// later entry. Neither loops over the orders. (Each is a few instructions,
// with AVX-512 or AVX2.)
//
//   trade 6 lots:
//
//   slot             0   1   2
//   totals           5   8  18
//   <= 6?            1   0   0     one order fills whole (the 5)
//   subtract 6       0   2  12     stopping at 0
//   drop 1 slot      2  12         sizes now 2 and 10
//
// Tags. When an order joins a node it gets a tag, a small fixed number that
// it keeps while it stays in that node. A second row holds each slot's tag.
// An order is found by (node, tag), never by slot. When a cancel or a fill
// closes a gap, the orders behind shuffle down a slot, but their tags do not
// change. So nothing else has to be told that they moved.
//
//   cancel the order with tag 0:
//
//   slot     0  1  2  3            slot     0  1  2
//   tags     2  0  7  5     ->     tags     2  7  5
//
//   The orders tagged 7 and 5 each moved down a slot. They are still found
//   as (node, 7) and (node, 5).
//
// Wide nodes. The totals are 16-bit, so one order above 65,535 lots cannot
// share a node. It gets a node to itself, called wide, which keeps the
// order's size as one 32-bit number across the first two entries.
// Example: a 100,000-lot order gets a node with count 1, tag 0, and 100,000
// stored across totals[0] and totals[1]. Every path that reads sizes checks
// the node's wide flag first, because the running-total arithmetic would
// misread that number as two 16-bit totals.
//
// Why keep them. Measured 9 Dec 2026 (results/wide_local), 500 books:
// with no wide orders, a build with the wide checks compiled out showed no
// difference that held across all five seeds. The flag sits on a line
// already loaded, and the branch always goes the same way. With 1% of orders
// and matches at 65,536 to 262,143 lots (lob_bench wide=0.01), throughput was
// unchanged, matches stayed about 1.8x faster than classic, and memory rose
// 89 to 102 MB.
//
//
// Two builds of the node operations. The row operations on a node (close a
// gap, subtract from the later orders, count the orders a trade fills) are
// written twice: once with AVX-512 mask and compress instructions, once with
// AVX2 only. The compiler picks the AVX-512 version when BW, VL and VBMI2 are
// all on, and the AVX2 version otherwise. Defining LOB_RT16_FORCE_AVX2 picks
// the AVX2 version even where AVX-512 exists, so both can be tested and
// timed on one machine. Both leave every byte of the node identical.
#pragma once

// LOB_RT16_HAVE_AVX512: the compiler may emit the AVX-512 forms used below.
// LOB_RT16_AVX512: the engine uses them (not when LOB_RT16_FORCE_AVX2 is set).
#if defined(__AVX512BW__) && defined(__AVX512VL__) && defined(__AVX512VBMI2__)
#define LOB_RT16_HAVE_AVX512 1
#else
#define LOB_RT16_HAVE_AVX512 0
#endif
#if LOB_RT16_HAVE_AVX512 && !defined(LOB_RT16_FORCE_AVX2)
#define LOB_RT16_AVX512 1
#else
#define LOB_RT16_AVX512 0
#endif
#if !LOB_RT16_HAVE_AVX512 && !defined(__AVX2__)
#error \
    "lob/rt16/node.hpp (used by rt16/engine.hpp) needs AVX-512 BW, VL and VBMI2 (-mavx512bw -mavx512vl -mavx512vbmi2, or an -march= that implies them, e.g. icelake-server), or else AVX2 (-mavx2, e.g. -march=x86-64-v3)"
#endif

#include <immintrin.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "lob/common/contract.hpp"

namespace lob::detail {

// A node holds up to 16 orders.
//
// An order's location is stored as one u32: (node number << 4) | tag. The top
// bit must stay clear, because the ticket table uses it to mark a free
// ticket. That caps the node count at 2^27.
inline constexpr std::size_t rt16_slots_per_node = 16;
inline constexpr std::size_t rt16_max_nodes =
    std::size_t{1} << (std::numeric_limits<std::uint32_t>::digits - 1 -
                       static_cast<std::uint32_t>(
                           std::countr_zero(rt16_slots_per_node)));
// A node is exactly one cache line (std::hardware_destructive_interference_size
// is not used: it varies with compiler flags and warns when used in a header).
inline constexpr std::size_t rt16_node_bytes = 64;
// The mask with one bit per slot set: 0xFFFF for 16 slots.
inline constexpr std::uint32_t rt16_all_slots_mask =
    (std::uint32_t{1} << rt16_slots_per_node) - 1;
// A node keeps one u16 running total and one u8 tag per slot, and every row
// operation loads or stores a whole row as one register: the totals row is a
// 256-bit register, the tags row a 128-bit one.
inline constexpr std::size_t rt16_totals_row_bytes =
    rt16_slots_per_node * sizeof(std::uint16_t);
inline constexpr std::size_t rt16_tags_row_bytes =
    rt16_slots_per_node * sizeof(std::uint8_t);
static_assert(rt16_totals_row_bytes == sizeof(__m256i),
              "a totals row must fill one 256-bit register");
static_assert(rt16_tags_row_bytes == sizeof(__m128i),
              "a tags row must fill one 128-bit register");

// The node's row operations, in two versions that give byte-identical nodes.
//
// A node keeps its running totals as 16 u16 (one 32-byte row) and its tags as
// 16 u8 (one 16-byte row). Every operation here works on those two rows in
// registers and writes them back: no loop over the orders. Entries past the
// node's count are junk that nothing reads, but both versions treat them the
// same way, so a test can compare whole nodes.
//
// The AVX-512 version uses masked subtract and compress. AVX2 has neither, so
// the AVX2 version builds each mask as a vector (compare a row of slot numbers
// 0..15 against the slot) and closes a gap by sliding the later entries down
// and blending. Each function names the example it follows.
//
// Both versions are always defined where the compiler allows, so the check
// bench/node_ops_check.cpp can run them side by side; the engine uses
// node_ops, which names one of them.
namespace node_ops_avx2 {

// The numbers 0, 1, 2, ... in `Count` lanes of type `Lane`. Built when the
// program is compiled, from the node's slot count, so a node of another size
// cannot leave a hand-written row behind.
template <class Lane, std::size_t Count>
constexpr std::array<Lane, Count> counting_row() noexcept {
  std::array<Lane, Count> row{};
  for (std::size_t position = 0; position < Count; ++position) {
    row[position] = static_cast<Lane>(position);
  }
  return row;
}
// How many u16 totals share a 32-bit lane, and so how many such lanes a
// totals row has.
inline constexpr std::size_t totals_per_pair = sizeof(std::uint32_t) / sizeof(std::uint16_t);
inline constexpr std::size_t pairs_per_node = rt16_slots_per_node / totals_per_pair;

alignas(rt16_totals_row_bytes) inline constexpr auto slot_number_row_u16 =
    counting_row<std::uint16_t, rt16_slots_per_node>();
alignas(rt16_tags_row_bytes) inline constexpr auto slot_number_row_u8 =
    counting_row<std::uint8_t, rt16_slots_per_node>();
alignas(rt16_totals_row_bytes) inline constexpr auto pair_number_row_u32 =
    counting_row<std::uint32_t, pairs_per_node>();

// Slot numbers 0..15 as 16 u16, the base of every AVX2 mask below.
[[gnu::always_inline]] inline __m256i slot_numbers_u16() noexcept {
  return _mm256_load_si256(
      reinterpret_cast<const __m256i*>(slot_number_row_u16.data()));
}
// Slot numbers 0..15 as 16 u8.
[[gnu::always_inline]] inline __m128i slot_numbers_u8() noexcept {
  return _mm_load_si128(
      reinterpret_cast<const __m128i*>(slot_number_row_u8.data()));
}
// The control byte of the 256-bit permute below: bits 0-1 pick the low half
// of the result from the second source's high half (1), and bit 7 of the high
// nibble zeroes the high half.
inline constexpr int permute_high_half_into_low_and_zero_high = 0x81;
// What a byte shuffle control byte with its top bit set writes: zero.
inline constexpr std::uint8_t shuffle_writes_zero = 0x80;
// One u16 entry, in bytes: the distance a 256-bit alignr slides a row to move
// every entry one place.
inline constexpr int bytes_per_total = sizeof(std::uint16_t);
// All 16 u16 of a row moved one place towards slot 0, with 0 shifted in at
// the end: entry i of the result is entry i + 1 of the row.
//
// Example: 5 8 18 20 ... -> 8 18 20 ... 0. A 256-bit byte shift works inside
// each 128-bit half, so the high half's first entry is first copied beside the
// low half (permute2x128), which lets one alignr carry it across.
[[gnu::always_inline]] inline __m256i shift_down_one_u16(__m256i row) noexcept {
  const __m256i high_half_then_zero = _mm256_permute2x128_si256(
      row, row, permute_high_half_into_low_and_zero_high);
  return _mm256_alignr_epi8(high_half_then_zero, row, bytes_per_total);
}
// The entries at slot and later, as an all-ones/all-zero mask per u16.
[[gnu::always_inline]] inline __m256i slots_from_u16(std::uint32_t slot) noexcept {
  return _mm256_cmpgt_epi16(
      slot_numbers_u16(),
      _mm256_set1_epi16(static_cast<short>(static_cast<int>(slot) - 1)));
}

// Takes the order in `slot` out of the running totals: every later total
// drops by its size, then the row closes the gap.
//
// Example: orders of 5, 3, 10 and 2; cancel the 3 in slot 1 (qty 3).
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   step 1: subtract 3 from slots after 1
//                  5   8  15  17
//   step 2: close the gap at slot 1
//                  5  15  17   0
//
// How: step 1 ANDs the quantity with an "after slot" mask, then does a plain
// subtract (so a junk entry may wrap, as in the AVX-512 version). Step 2
// slides the whole row down one place and keeps the slid entry from `slot` on,
// the original before it. The entry that slid in at the end is 0.
[[gnu::always_inline]] inline void remove_totals_slot(std::uint16_t* totals,
                                                      std::uint32_t slot,
                                                      std::uint32_t qty) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  const __m256i after_slot = _mm256_cmpgt_epi16(
      slot_numbers_u16(), _mm256_set1_epi16(static_cast<short>(slot)));
  row = _mm256_sub_epi16(
      row, _mm256_and_si256(after_slot,
                            _mm256_set1_epi16(static_cast<short>(qty))));
  const __m256i closed =
      _mm256_blendv_epi8(row, shift_down_one_u16(row), slots_from_u16(slot));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), closed);
}
// Makes the order in `slot` smaller by `diff`: subtracts it from that slot's
// total and every later total.
//
// Example: orders of 5, 3, 10 and 2; the 10 in slot 2 becomes 6 (diff 4).
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   subtract 4 from slot 2 on
//                  5   8  14  16     sizes now 5, 3, 6, 2
//
// How: AND the difference with a "slot and later" mask, then a plain subtract.
[[gnu::always_inline]] inline void reduce_totals_slot(std::uint16_t* totals,
                                                      std::uint32_t slot,
                                                      std::uint32_t diff) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  row = _mm256_sub_epi16(
      row, _mm256_and_si256(slots_from_u16(slot),
                            _mm256_set1_epi16(static_cast<short>(diff))));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
}
// Closes the gap that removing `slot` leaves in the tag row.
//
// Example: remove slot 1.
//
//   tags     2  0  7  5    ->    2  7  5  0
//
// How: slide the row down one byte and keep the slid byte from `slot` on, the
// original before it. The byte that slid in at the end is 0.
[[gnu::always_inline]] inline void remove_tag_slot(std::uint8_t* tags,
                                                   std::uint32_t slot) noexcept {
  const __m128i tag_row = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
  const __m128i from_slot = _mm_cmpgt_epi8(
      slot_numbers_u8(),
      _mm_set1_epi8(static_cast<char>(static_cast<int>(slot) - 1)));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(tags),
                   _mm_blendv_epi8(tag_row, _mm_srli_si128(tag_row, 1),
                                   from_slot));
}
// How many whole orders a trade of `qty` lots fills: the number of the first
// `count` totals that are at or below qty.
//
// Example: orders of 5, 3, 10 and 2, and a trade of 12 (count 4).
//
//   totals         5   8  18  20 | 0 ...   junk past count
//   <= 12?         1   1   0   0 | 1
//   & count        1   1   0   0 | 0       answer 2
//
// How: AVX2 has no unsigned 16-bit "<=", but min(total, qty) == total says
// the same. The byte movemask of that compare has two bits per entry, so the
// count mask has two bits per entry and the popcount is halved.
[[nodiscard, gnu::always_inline]] inline std::uint32_t count_at_or_below(
    const std::uint16_t* totals, std::uint32_t count,
    std::uint32_t qty) noexcept {
  const __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  const __m256i qty_row = _mm256_set1_epi16(static_cast<short>(qty));
  const __m256i at_or_below =
      _mm256_cmpeq_epi16(_mm256_min_epu16(row, qty_row), row);
  const std::uint64_t movemask_bits_per_total = bytes_per_total;  // one bit per byte
  const std::uint64_t all_bits_of_the_counted_totals =
      (std::uint64_t{1} << (movemask_bits_per_total * count)) - 1;
  return static_cast<std::uint32_t>(std::popcount(
             static_cast<std::uint32_t>(_mm256_movemask_epi8(at_or_below)) &
             static_cast<std::uint32_t>(all_bits_of_the_counted_totals))) /
         bytes_per_total;
}
// After a trade of `qty` lots that stops part way through the node: removes
// the `whole_slots` slots that filled whole and takes qty off the totals that
// remain.
//
// Example: orders of 5, 3, 10 and 2, a trade of 12, so whole_slots = 2.
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   step 1: subtract 12 from every slot, stopping at 0
//                  0   0   6   8
//   step 2: drop the first 2 slots
//                  6   8   0   0     sizes now 6 and 2
//   tags     2  0  7  5   ->   7  5  0  0   (same drop)
//
// How: step 1 is the same saturating subtract as AVX-512. Step 2 slides the
// row down by whole_slots entries: first by whole_slots / 2 pairs of entries
// (a 32-bit permute across the whole register, entries past the end zeroed),
// then by one more entry when whole_slots is odd. The tags slide down by
// whole_slots bytes with one byte shuffle whose control row is read from a
// table of 0..15 followed by 16 "write zero" bytes, starting at whole_slots.
[[gnu::always_inline]] inline void drop_first_k_slots(std::uint16_t* totals,
                                                      std::uint8_t* tags,
                                                      std::uint32_t whole_slots,
                                                      std::uint32_t qty) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  row = _mm256_subs_epu16(row, _mm256_set1_epi16(static_cast<short>(qty)));
  if (whole_slots != 0) {
    // Slide down by whole pairs: entry pair p takes pair p + whole_slots / 2,
    // or 0 when that is past the end (permutevar8x32 only reads the low three
    // bits of each control, so the past-the-end pairs are masked afterwards).
    const __m256i pair_numbers = _mm256_load_si256(
        reinterpret_cast<const __m256i*>(pair_number_row_u32.data()));
    const __m256i source_pair = _mm256_add_epi32(
        pair_numbers, _mm256_set1_epi32(static_cast<int>(whole_slots / totals_per_pair)));
    const __m256i in_range =
        _mm256_cmpgt_epi32(
            _mm256_set1_epi32(static_cast<int>(pairs_per_node)), source_pair);
    const __m256i by_pairs = _mm256_and_si256(
        _mm256_permutevar8x32_epi32(row, source_pair), in_range);
    // One more entry when whole_slots is odd.
    const __m256i is_odd =
        _mm256_set1_epi16(static_cast<short>(-static_cast<int>(whole_slots & 1U)));
    row = _mm256_blendv_epi8(by_pairs, shift_down_one_u16(by_pairs), is_odd);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);

    // Control bytes 0..15 (keep the byte at that position), then as many
    // "write zero" bytes: starting at whole_slots (up to 16) reads
    // 16 - whole_slots kept bytes and zero-fills the rest.
    alignas(2 * rt16_tags_row_bytes) static constexpr auto tag_shuffle = [] {
      std::array<std::uint8_t, 2 * rt16_slots_per_node> control{};
      for (std::size_t position = 0; position < control.size(); ++position) {
        control[position] = position < rt16_slots_per_node
                                ? static_cast<std::uint8_t>(position)
                                : shuffle_writes_zero;
      }
      return control;
    }();
    LOB_INVARIANT(whole_slots <= rt16_slots_per_node);
    const __m128i tag_row =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
    const __m128i control = _mm_loadu_si128(
        reinterpret_cast<const __m128i*>(tag_shuffle.data() + whole_slots));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tags),
                     _mm_shuffle_epi8(tag_row, control));
  } else {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
  }
}

}  // namespace node_ops_avx2

#if LOB_RT16_HAVE_AVX512
namespace node_ops_avx512 {

// The same operations with AVX-512 masked subtract and compress. A mask has
// one bit per slot; "compress" packs the slots whose bit is set to the front
// in order and zeroes the rest.

// Takes the order in `slot` out of the running totals: every later total
// drops by its size, then the row closes the gap. Two instructions, no
// loop over the orders.
//
// Example: orders of 5, 3, 10 and 2; cancel the 3 in slot 1 (qty 3).
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   step 1: subtract 3 from slots after 1 (mask 0011...)
//                  5   8  15  17
//   step 2: compress, keeping every slot but 1 (mask 1011...)
//                  5  15  17   0
//
// Step 2 packs the kept entries to the front in order and fills the end
// with zeros. The tag row needs the same compress (remove_tag_slot).
// Entries past count are junk and never read; step 1 may wrap them.
[[gnu::always_inline]] inline void remove_totals_slot(std::uint16_t* totals,
                                                      std::uint32_t slot,
                                                      std::uint32_t qty) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  row = _mm256_mask_sub_epi16(
      row, static_cast<__mmask16>(rt16_all_slots_mask << (slot + 1)), row,
      _mm256_set1_epi16(static_cast<short>(qty)));
  _mm256_storeu_si256(
      reinterpret_cast<__m256i*>(totals),
      _mm256_maskz_compress_epi16(static_cast<__mmask16>(~(1U << slot)), row));
}
// Makes the order in `slot` smaller by `diff`: subtracts it from that
// slot's total and every later total. No gap to close. This is amend()'s
// in-place size reduction, which keeps the order's place in the queue.
//
// Example: orders of 5, 3, 10 and 2; the 10 in slot 2 becomes 6 (diff 4).
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   subtract 4 from slot 2 on (mask 0011...)
//                  5   8  14  16     sizes now 5, 3, 6, 2
[[gnu::always_inline]] inline void reduce_totals_slot(std::uint16_t* totals,
                                                      std::uint32_t slot,
                                                      std::uint32_t diff) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  row = _mm256_mask_sub_epi16(
      row, static_cast<__mmask16>(rt16_all_slots_mask << slot), row,
      _mm256_set1_epi16(static_cast<short>(diff)));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
}
// Closes the gap that removing `slot` leaves in the tag row, the same
// compress as step 2 of remove_totals_slot but on 16 bytes.
//
// Example: remove slot 1.
//
//   tags     2  0  7  5    ->    2  7  5  0
[[gnu::always_inline]] inline void remove_tag_slot(std::uint8_t* tags,
                                                   std::uint32_t slot) noexcept {
  const __m128i tag_row = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
  _mm_storeu_si128(
      reinterpret_cast<__m128i*>(tags),
      _mm_maskz_compress_epi8(static_cast<__mmask16>(~(1U << slot)), tag_row));
}
// How many whole orders a trade of `qty` lots fills. Because the totals
// run upwards, the orders it fills whole are exactly those whose total
// is at or below qty, so one compare of the row answers it.
//
// Example: orders of 5, 3, 10 and 2, and a trade of 12.
//
//   slot           0   1   2   3 | 4 ...
//   totals         5   8  18  20 | 0      junk past count
//   <= 12?         1   1   0   0 | 1
//   & count        1   1   0   0 | 0
//   count bits     2  -> the 5 and the 3 fill whole; the 10 fills 4 of 10
//
// Without the count mask the junk 0 past the end would be counted.
[[nodiscard, gnu::always_inline]] inline std::uint32_t count_at_or_below(
    const std::uint16_t* totals, std::uint32_t count,
    std::uint32_t qty) noexcept {
  const __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  const __m256i qty_row = _mm256_set1_epi16(static_cast<short>(qty));
  return static_cast<std::uint32_t>(std::popcount(
      static_cast<std::uint32_t>(_mm256_cmple_epu16_mask(row, qty_row)) &
      ((1U << count) - 1)));
}
// After a trade of `qty` lots that stops part way through the node:
// removes the whole_slots slots that filled whole (count_at_or_below gave
// it) and takes qty off the totals that remain.
//
// Example: orders of 5, 3, 10 and 2, a trade of 12, so whole_slots = 2.
//
//   slot           0   1   2   3
//   totals         5   8  18  20
//   step 1: subtract 12 from every slot, stopping at 0
//                  0   0   6   8
//   step 2: compress, dropping the first 2 slots (mask 0011...)
//                  6   8   0   0     sizes now 6 and 2
//   tags     2  0  7  5   ->   7  5  0  0   (same compress)
//
// The 10 that filled in part keeps its place at the front with 6 left.
// Step 1 stops at 0 (a saturating subtract) only to keep the junk tidy:
// the slots it clamps are the ones step 2 drops. When whole_slots is 0
// there is nothing to drop, so only step 1 is stored.
[[gnu::always_inline]] inline void drop_first_k_slots(std::uint16_t* totals,
                                                      std::uint8_t* tags,
                                                      std::uint32_t whole_slots,
                                                      std::uint32_t qty) noexcept {
  __m256i row = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(totals));
  row = _mm256_subs_epu16(row, _mm256_set1_epi16(static_cast<short>(qty)));
  if (whole_slots != 0) {
    const auto keep =
        static_cast<__mmask16>(rt16_all_slots_mask << whole_slots);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals),
                        _mm256_maskz_compress_epi16(keep, row));
    const __m128i tag_row =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tags),
                     _mm_maskz_compress_epi8(keep, tag_row));
  } else {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(totals), row);
  }
}

}  // namespace node_ops_avx512
#endif  // LOB_RT16_HAVE_AVX512

#if LOB_RT16_AVX512
namespace node_ops = node_ops_avx512;
#else
namespace node_ops = node_ops_avx2;
#endif

// A node: up to 16 orders at one price, in exactly one cache line, so the
// totals, tags and counts of a run of orders arrive together in one read.
//  - next, prev: the neighbouring nodes in this price level's list.
//  - level: the level this node belongs to.
//  - count: how many orders it holds.
//  - totals[slot]: the running total up to and including that slot.
//  - tags[slot]: the tag of the order in that slot.
//  - free_tags: one bit per tag, set while no order holds that tag.
//  - wide: 1 if this is a wide node, which keeps its one order's size as a
//    single u32 across totals[0] and totals[1].
// Example: orders of 5, 3 and 10 give count 3 and totals 5, 8, 18.
//
// The member functions that touch a row are a few instructions each, used
// inside add, cancel and match. They are forced inline so that none can
// become a call on those paths. Leaving the attribute off was not measured.
struct alignas(rt16_node_bytes) rt16_node {
  using u8 = std::uint8_t;
  using u16 = std::uint16_t;
  using u32 = std::uint32_t;

  u32 next, prev, level;
  u16 free_tags;
  u8 count, wide;
  u16 totals[rt16_slots_per_node];
  u8 tags[rt16_slots_per_node];

  // The running total of the last order, which is the size of the whole
  // node.
  [[nodiscard]] u32 last_total() const noexcept { return totals[count - 1]; }
  // The size of the order in a slot: its running total less the one before.
  [[nodiscard]] u32 slot_qty(u32 slot) const noexcept {
    return static_cast<u32>(totals[slot]) -
           ((slot != 0U) ? static_cast<u32>(totals[slot - 1]) : 0U);
  }
  // Finds the slot (0 up to count - 1) that holds `tag`. An order is known
  // by its tag, not its slot, so every cancel and amend looks the slot up
  // here.
  //
  // How: compare all 16 tags with `tag` at once, one bit per slot that
  // matches, and take the lowest. Example, looking for tag 7 with count 4:
  //
  //   slot     0  1  2  3 | 4  5 ...
  //   tags     2  0  7  5 | 7  .      slots 4 on are empty but can still
  //   == 7?    0  0  1  0 | 1  0      hold an old tag, like this 7
  //   & count  0  0  1  0 | 0  0      so keep only the first `count` bits
  //   answer   slot 2
  //
  // Without the count mask a stale 7 in an empty slot could be found first.
  [[gnu::always_inline]] u32 find_tag_slot(u32 tag) const noexcept {
    const __m128i tag_row =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(tags));
    const u32 hits = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(
                         tag_row, _mm_set1_epi8(static_cast<char>(tag))))) &
                     ((1U << count) - 1);
    // The caller looked up a live ticket, so its tag is here.
    LOB_INVARIANT(hits != 0);
    return static_cast<u32>(std::countr_zero(hits));
  }
  // Takes the order in `slot` out of the running totals: every later total
  // drops by its size, then the row closes the gap. See
  // detail::node_ops_avx2::remove_totals_slot (AVX2) and
  // detail::node_ops_avx512::remove_totals_slot for the worked example.
  [[gnu::always_inline]] void remove_totals_slot(u32 slot, u32 qty) noexcept {
    node_ops::remove_totals_slot(totals, slot, qty);
  }
  // Makes the order in `slot` smaller by `diff` (amend()'s in-place size
  // reduction, which keeps the order's place in the queue): subtracts it
  // from that slot's total and every later total. Example in
  // detail::node_ops_avx512::reduce_totals_slot.
  [[gnu::always_inline]] void reduce_totals_slot(u32 slot, u32 diff) noexcept {
    node_ops::reduce_totals_slot(totals, slot, diff);
  }
  // Closes the gap that removing `slot` leaves in the tag row, the same
  // close as remove_totals_slot's on 16 bytes. Example: removing slot 1
  // turns tags 2 0 7 5 into 2 7 5 0.
  [[gnu::always_inline]] void remove_tag_slot(u32 slot) noexcept {
    node_ops::remove_tag_slot(tags, slot);
  }
  // How many whole orders a trade of `qty` lots fills. Because the totals
  // run upwards, the orders it fills whole are exactly those whose total
  // is at or below qty, so one compare of the row answers it. Entries past
  // count are junk, so only the first `count` are counted. Example in
  // detail::node_ops_avx512::count_at_or_below.
  [[gnu::always_inline]] u32 count_at_or_below(u32 qty) const noexcept {
    return node_ops::count_at_or_below(totals, count, qty);
  }
  // After a trade of `qty` lots that stops part way through the node:
  // removes the whole_slots slots that filled whole (count_at_or_below gave
  // it) and takes qty off the totals that remain, in both rows. Example in
  // detail::node_ops_avx512::drop_first_k_slots.
  [[gnu::always_inline]] void drop_first_k_slots(u32 whole_slots,
                                                u32 qty) noexcept {
    node_ops::drop_first_k_slots(totals, tags, whole_slots, qty);
  }
  // A wide node holds one order, whose size is one u32 stored across totals[0]
  // and totals[1].
  [[nodiscard]] u32 wide_qty() const noexcept {
    return std::bit_cast<u32>(std::array<u16, 2>{totals[0], totals[1]});
  }
  void set_wide_qty(u32 qty) noexcept {
    const auto halves = std::bit_cast<std::array<u16, 2>>(qty);
    totals[0] = halves[0];
    totals[1] = halves[1];
  }
};

static_assert(sizeof(rt16_node) == rt16_node_bytes,
              "rt16_node: node must be exactly one 64-byte cache line");
static_assert(alignof(rt16_node) == rt16_node_bytes,
              "rt16_node: node must be cache-line aligned");
static_assert(std::has_single_bit(rt16_slots_per_node),
              "rt16_node: slots per node must be a power of two");
static_assert(sizeof(rt16_node::totals) == rt16_totals_row_bytes &&
                  sizeof(rt16_node::tags) == rt16_tags_row_bytes,
              "rt16_node: its two rows must be what the row operations load "
              "and store as one register each");
static_assert(rt16_slots_per_node ==
                  static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::digits),
              "rt16_node: slots per node must equal the free-tag mask's "
              "bit width (u16 free_tags, one bit per slot)");

}  // namespace lob::detail
