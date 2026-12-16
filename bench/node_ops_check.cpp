// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Equivalence test of the node row operations of lob/rt16/node.hpp, for both
// widths of running total (16-bit nodes of 16 slots, 32-bit nodes of 8 slots):
// the AVX-512 version (detail::node_ops_avx512) and the AVX2 version
// (detail::node_ops_avx2) must leave a node's bytes the same, and return the
// same counts, for every input.
//
// Each case builds a random node image (the totals row, the tags row, and a
// guard area around them to catch stray writes: a 32-bit node's 8-byte tag row
// is followed by guard bytes that a 16-byte store would overwrite), runs both
// versions on copies and compares every byte. The totals and tags are random,
// not just sensible running totals, so junk past the node's count and wrapping
// subtracts are covered. For each operation every slot (or number of slots
// dropped, or count) is tried, against quantities chosen to hit the edges: 0,
// 1, the largest total (65535 or 0xFFFFFFFF), the values either side of the
// signed limit (0x7FFF, 0x8000 for 16 bits; 0x7FFFFFFF, 0x80000000, 0x80000001
// for 32), a value equal to one of the totals, and random. The 32-bit totals
// run past 2^31, where a signed compare would go wrong.
//
// Second, independent oracle: a plain scalar model of what each operation
// means (loops over the orders, no vectors), run against every body this build
// has, on valid nodes only (a count, running totals that rise and fit in the
// width, arguments as the engine passes them). Two vector bodies that share a
// mistake agree with each other, but not with the model; and a build with only
// AVX2 (-march=x86-64-v3, no AVX-512) has no second body to compare with, but
// still has the model.
//
// Prints ALL OK, or the first mismatch, and exits non-zero on a mismatch.
//
// Build and run: make check (GCC 16.2), make check-clang (Clang 22); see toolchain.mk.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include "lob/rt16/node.hpp"

namespace {

namespace avx2 = lob::detail::node_ops_avx2;
#if LOB_RT16_HAVE_AVX512
namespace avx512 = lob::detail::node_ops_avx512;
#endif

// What differs between the two widths of total.
template <class Total>
struct width {
  static constexpr std::size_t slots = lob::detail::rt_slots_per_node<Total>;
  static constexpr std::uint32_t largest_total = std::numeric_limits<Total>::max();
  // A quantity at the signed limit: the first one a signed compare calls negative.
  static constexpr std::uint32_t top_bit = std::uint32_t{1} << (std::numeric_limits<Total>::digits - 1);
  // A valid node's orders: mostly this size or less, sometimes the big one.
  static constexpr std::uint32_t small_size = 20;
  static constexpr std::uint32_t big_size =
      sizeof(Total) == sizeof(std::uint16_t) ? 4000U : 400'000'000U;
  static constexpr const char* name = sizeof(Total) == sizeof(std::uint16_t) ? "16-bit" : "32-bit";
};

// Guard bytes either side so a store outside the two rows shows up. The image is
// 128 bytes with no padding: the guard after the tags fills it, so a store past
// a short tag row lands in the guard.
template <class Total>
struct image {
  static constexpr std::size_t slots = width<Total>::slots;
  static constexpr std::size_t guard_before = 32;
  static constexpr std::size_t guard_after = 128 - guard_before - 32 - slots;
  alignas(32) std::uint8_t before[guard_before];
  Total totals[slots];
  std::uint8_t tags[slots];
  std::uint8_t after[guard_after];
};
static_assert(sizeof(image<std::uint16_t>) == 128);
static_assert(sizeof(image<std::uint32_t>) == 128);

std::mt19937_64 generator{20261215};

// A uniform number from 0 up to `limit` (exclusive).
std::uint64_t below(std::uint64_t limit) { return generator() % limit; }

// Everything from here to the scalar model compares the two vector bodies with
// each other, so it exists only where both do.
#if LOB_RT16_HAVE_AVX512
template <class Total>
bool same(const image<Total>& left, const image<Total>& right) {
  return std::memcmp(&left, &right, sizeof(left)) == 0;
}

template <class Total>
void print_image(const char* label, const image<Total>& value) {
  std::printf("  %s totals:", label);
  for (const auto total : value.totals) std::printf(" %u", static_cast<unsigned>(total));
  std::printf("\n  %s tags:  ", label);
  for (const auto tag : value.tags) std::printf(" %u", tag);
  std::printf("\n  %s after: ", label);
  for (std::size_t position = 0; position < 4; ++position) std::printf(" %u", value.after[position]);
  std::printf("\n");
}

template <class Total>
image<Total> random_image() {
  image<Total> value{};
  for (auto& byte : value.before) byte = static_cast<std::uint8_t>(generator());
  for (auto& byte : value.after) byte = static_cast<std::uint8_t>(generator());
  for (auto& byte : value.tags) byte = static_cast<std::uint8_t>(generator());
  const auto style = below(3);
  std::uint64_t running = 0;
  for (auto& total : value.totals) {
    if (style == 0) {
      total = static_cast<Total>(generator());  // arbitrary junk
    } else if (style == 1) {  // small sizes: sensible running totals
      running += below(20);
      total = static_cast<Total>(running);
    } else {  // big sizes: running totals that wrap past the largest total
      running += below(width<Total>::largest_total / 3);
      total = static_cast<Total>(running);
    }
  }
  return value;
}

template <class Total>
std::uint32_t random_qty(const image<Total>& value) {
  using traits = width<Total>;
  switch (below(9)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return traits::largest_total;
    case 3: return value.totals[below(traits::slots)];
    case 4: return static_cast<std::uint32_t>(below(40));
    case 5: return traits::top_bit - 1;
    case 6: return traits::top_bit;
    case 7: return traits::top_bit + 1;
    default: return static_cast<std::uint32_t>(below(std::uint64_t{traits::largest_total} + 1));
  }
}

int failures = 0;

template <class Total>
void report(const char* name, std::uint32_t slot, std::uint32_t qty,
            const image<Total>& before, const image<Total>& from_512,
            const image<Total>& from_2) {
  std::printf("MISMATCH (%s) %s slot/k/count=%u qty=%u\n", width<Total>::name, name, slot, qty);
  print_image("input ", before);
  print_image("avx512", from_512);
  print_image("avx2  ", from_2);
  ++failures;
}
#endif

// ---------------------------------------------------------------- scalar model
// The bodies as callable objects, so one function can check each of them.
template <class Total>
struct avx2_body {
  static constexpr const char* name = "avx2";
  static void remove_totals_slot(Total* totals, std::uint32_t slot, std::uint32_t qty) {
    avx2::remove_totals_slot(totals, slot, qty);
  }
  static void remove_tag_slot(std::uint8_t* tags, std::uint32_t slot) {
    avx2::remove_tag_slot<Total>(tags, slot);
  }
  static void reduce_totals_slot(Total* totals, std::uint32_t slot, std::uint32_t diff) {
    avx2::reduce_totals_slot(totals, slot, diff);
  }
  static void drop_first_k_slots(Total* totals, std::uint8_t* tags,
                                 std::uint32_t whole_slots, std::uint32_t remaining) {
    avx2::drop_first_k_slots(totals, tags, whole_slots, remaining);
  }
  static std::uint32_t count_at_or_below(const Total* totals, std::uint32_t count,
                                         std::uint32_t qty) {
    return avx2::count_at_or_below(totals, count, qty);
  }
};
#if LOB_RT16_HAVE_AVX512
template <class Total>
struct avx512_body {
  static constexpr const char* name = "avx512";
  static void remove_totals_slot(Total* totals, std::uint32_t slot, std::uint32_t qty) {
    avx512::remove_totals_slot(totals, slot, qty);
  }
  static void remove_tag_slot(std::uint8_t* tags, std::uint32_t slot) {
    avx512::remove_tag_slot<Total>(tags, slot);
  }
  static void reduce_totals_slot(Total* totals, std::uint32_t slot, std::uint32_t diff) {
    avx512::reduce_totals_slot(totals, slot, diff);
  }
  static void drop_first_k_slots(Total* totals, std::uint8_t* tags,
                                 std::uint32_t whole_slots, std::uint32_t remaining) {
    avx512::drop_first_k_slots(totals, tags, whole_slots, remaining);
  }
  static std::uint32_t count_at_or_below(const Total* totals, std::uint32_t count,
                                         std::uint32_t qty) {
    return avx512::count_at_or_below(totals, count, qty);
  }
};
#endif

// One valid node: `count` orders of the given sizes, their running totals (all
// within the width), junk in the entries past the count, and arbitrary tags.
template <class Total>
struct valid_node {
  image<Total> bytes{};
  std::uint32_t count = 0;
  std::uint32_t sizes[width<Total>::slots] = {};
};

// Draws a valid node: 1 to `slots` orders, mostly small, sometimes big (but the
// total always fits in the width). One time in eight the total is pushed to the
// width's largest value.
template <class Total>
valid_node<Total> random_valid_node() {
  using traits = width<Total>;
  for (;;) {
    valid_node<Total> node;
    for (auto& byte : node.bytes.before) byte = static_cast<std::uint8_t>(generator());
    for (auto& byte : node.bytes.after) byte = static_cast<std::uint8_t>(generator());
    node.count = 1 + static_cast<std::uint32_t>(below(traits::slots));
    const std::uint32_t largest_size = below(3) == 0 ? traits::big_size : traits::small_size;
    const bool fill_to_the_top = below(8) == 0;
    std::uint64_t running = 0;
    for (std::uint32_t slot = 0; slot < traits::slots; ++slot) {
      if (slot < node.count) {
        node.sizes[slot] = 1 + static_cast<std::uint32_t>(below(largest_size));
        if (fill_to_the_top && slot + 1 == node.count) {
          node.sizes[slot] = static_cast<std::uint32_t>(traits::largest_total - running);
          if (node.sizes[slot] == 0) node.sizes[slot] = 1;  // retried below if over
        }
        running += node.sizes[slot];
        node.bytes.totals[slot] = static_cast<Total>(running);
      } else {
        node.bytes.totals[slot] = static_cast<Total>(generator());
      }
      node.bytes.tags[slot] = static_cast<std::uint8_t>(below(traits::slots));
    }
    if (running <= traits::largest_total) return node;
  }
}

// Does `got` agree with `expected` on the first `live` entries (the rest of a
// node is don't-care: nothing reads past a node's count), and are the guard
// bytes around the two rows untouched (a store outside the rows is a bug even
// where the entries look right)?
template <class Total>
bool agree_on_live(const image<Total>& got, const image<Total>& expected, std::uint32_t live) {
  if (std::memcmp(got.before, expected.before, sizeof got.before) != 0 ||
      std::memcmp(got.after, expected.after, sizeof got.after) != 0) {
    return false;
  }
  for (std::uint32_t slot = 0; slot < live; ++slot) {
    if (got.totals[slot] != expected.totals[slot] ||
        got.tags[slot] != expected.tags[slot]) {
      return false;
    }
  }
  return true;
}

// Runs every operation of one body on `rounds` valid nodes and compares with
// the scalar model. Returns the number of mismatches.
template <class Total, class Body>
int check_against_model(int rounds) {
  using traits = width<Total>;
  int mismatches = 0;
  const auto fail = [&](const char* operation) {
    if (++mismatches <= 4) {
      std::printf("MISMATCH (%s) %s: %s differs from the scalar model\n", traits::name,
                  operation, Body::name);
    }
  };
  for (int round = 0; round < rounds; ++round) {
    const valid_node<Total> node = random_valid_node<Total>();
    const std::uint32_t count = node.count;
    const std::uint32_t total = node.bytes.totals[count - 1];
    const std::uint32_t slot = static_cast<std::uint32_t>(below(count));

    // Remove the order in `slot`: later entries move down one and lose its size.
    image<Total> removed = node.bytes;
    Body::remove_totals_slot(removed.totals, slot, node.sizes[slot]);
    Body::remove_tag_slot(removed.tags, slot);
    image<Total> expected = node.bytes;
    for (std::uint32_t at = slot; at + 1 < count; ++at) {
      expected.totals[at] = static_cast<Total>(node.bytes.totals[at + 1] - node.sizes[slot]);
      expected.tags[at] = node.bytes.tags[at + 1];
    }
    if (!agree_on_live(removed, expected, count - 1)) fail("remove");

    // Shrink the order in `slot` by `diff` (less than its size): its total and
    // every later one drop by diff.
    if (node.sizes[slot] > 1) {
      const std::uint32_t diff = 1 + static_cast<std::uint32_t>(below(node.sizes[slot] - 1));
      image<Total> reduced = node.bytes;
      Body::reduce_totals_slot(reduced.totals, slot, diff);
      expected = node.bytes;
      for (std::uint32_t at = slot; at < count; ++at) {
        expected.totals[at] = static_cast<Total>(node.bytes.totals[at] - diff);
      }
      if (!agree_on_live(reduced, expected, count)) fail("reduce");
    }

    // A trade of `remaining` lots, fewer than the node holds: it empties the
    // `whole` first orders and leaves the rest with `remaining` taken off.
    if (total > 1) {
      const std::uint32_t remaining = 1 + static_cast<std::uint32_t>(below(total - 1));
      std::uint32_t whole = 0;
      while (node.bytes.totals[whole] <= remaining) ++whole;
      if (Body::count_at_or_below(node.bytes.totals, count, remaining) != whole) {
        fail("count_at_or_below");
      }
      image<Total> dropped = node.bytes;
      Body::drop_first_k_slots(dropped.totals, dropped.tags, whole, remaining);
      expected = node.bytes;
      for (std::uint32_t at = whole; at < count; ++at) {
        expected.totals[at - whole] = static_cast<Total>(node.bytes.totals[at] - remaining);
        expected.tags[at - whole] = node.bytes.tags[at];
      }
      if (!agree_on_live(dropped, expected, count - whole)) fail("drop");
    }

    // Quantities above the signed limit (the top bit of the width), and the
    // largest quantity there is, which every total is at or below.
    const std::uint32_t big_qty =
        traits::top_bit + static_cast<std::uint32_t>(below(traits::top_bit));
    for (const std::uint32_t qty : {big_qty, traits::largest_total}) {
      std::uint32_t expected_count = 0;
      for (std::uint32_t at = 0; at < count; ++at) {
        expected_count += node.bytes.totals[at] <= qty ? 1U : 0U;
      }
      if (Body::count_at_or_below(node.bytes.totals, count, qty) != expected_count) {
        fail("count_at_or_below (above the signed limit)");
      }
    }

    // Dropping every slot: a trade that empties the node (the engine takes the
    // whole-node path for this, but the operation must still be sound).
    image<Total> emptied = node.bytes;
    Body::drop_first_k_slots(emptied.totals, emptied.tags, traits::slots, 1);
    if (!agree_on_live(emptied, node.bytes, 0)) fail("drop all slots (guards)");
  }
  return mismatches;
}

// The values a running total or a quantity can take that go wrong in a signed
// compare or a saturating subtract: just under, at and just over half the range
// (2^15 at 16 bits, 2^31 at 32), and the largest value and the one below it.
// A fixed set of nodes whose totals take those values is run through every
// operation, at every slot, with every quantity of the set, against the scalar
// model. Returns the number of mismatches.
template <class Total, class Body>
int check_edge_totals() {
  using traits = width<Total>;
  const std::uint32_t top = traits::top_bit;
  const std::uint32_t largest = traits::largest_total;
  const std::vector<std::vector<std::uint32_t>> node_totals = {
      {1, top - 1, top, top + 1, largest - 1, largest},
      {top + 1, largest},
      {top - 1, top, largest},
      {largest},
      {top},
      {1, 2, top + 1}};
  const std::vector<std::uint32_t> quantities = {0,       1,           2,       top - 1,
                                                 top,     top + 1,     largest - 1, largest};
  int mismatches = 0;
  const auto fail = [&](const char* operation, std::uint32_t slot, std::uint32_t qty) {
    if (++mismatches <= 4) {
      std::printf("MISMATCH (%s) edge totals, %s: %s slot=%u qty=%u differs from the scalar model\n",
                  traits::name, operation, Body::name, slot, qty);
    }
  };
  for (const std::vector<std::uint32_t>& totals : node_totals) {
    valid_node<Total> node;
    node.count = static_cast<std::uint32_t>(totals.size());
    for (auto& byte : node.bytes.before) byte = 0xA5;
    for (auto& byte : node.bytes.after) byte = 0x5A;
    std::uint32_t previous = 0;
    for (std::uint32_t slot = 0; slot < traits::slots; ++slot) {
      if (slot < node.count) {
        node.sizes[slot] = totals[slot] - previous;
        previous = totals[slot];
        node.bytes.totals[slot] = static_cast<Total>(totals[slot]);
      } else {
        node.bytes.totals[slot] = static_cast<Total>(largest - slot);  // junk, but not zero
      }
      node.bytes.tags[slot] = static_cast<std::uint8_t>(slot + 1);
    }
    for (std::uint32_t slot = 0; slot < node.count; ++slot) {
      image<Total> removed = node.bytes;
      Body::remove_totals_slot(removed.totals, slot, node.sizes[slot]);
      Body::remove_tag_slot(removed.tags, slot);
      image<Total> expected = node.bytes;
      for (std::uint32_t at = slot; at + 1 < node.count; ++at) {
        expected.totals[at] = static_cast<Total>(node.bytes.totals[at + 1] - node.sizes[slot]);
        expected.tags[at] = node.bytes.tags[at + 1];
      }
      if (!agree_on_live(removed, expected, node.count - 1)) fail("remove", slot, node.sizes[slot]);
      for (const std::uint32_t diff : quantities) {
        if (diff == 0 || diff >= node.sizes[slot]) continue;
        image<Total> reduced = node.bytes;
        Body::reduce_totals_slot(reduced.totals, slot, diff);
        expected = node.bytes;
        for (std::uint32_t at = slot; at < node.count; ++at) {
          expected.totals[at] = static_cast<Total>(node.bytes.totals[at] - diff);
        }
        if (!agree_on_live(reduced, expected, node.count)) fail("reduce", slot, diff);
      }
    }
    for (const std::uint32_t qty : quantities) {
      std::uint32_t whole = 0;
      for (std::uint32_t at = 0; at < node.count; ++at) whole += node.bytes.totals[at] <= qty ? 1U : 0U;
      if (Body::count_at_or_below(node.bytes.totals, node.count, qty) != whole) {
        fail("count_at_or_below", node.count, qty);
      }
      if (whole < node.count && qty != 0) {  // a trade smaller than the node
        image<Total> dropped = node.bytes;
        Body::drop_first_k_slots(dropped.totals, dropped.tags, whole, qty);
        image<Total> expected = node.bytes;
        for (std::uint32_t at = whole; at < node.count; ++at) {
          expected.totals[at - whole] = static_cast<Total>(node.bytes.totals[at] - qty);
          expected.tags[at - whole] = node.bytes.tags[at];
        }
        if (!agree_on_live(dropped, expected, node.count - whole)) fail("drop", whole, qty);
      }
    }
  }
  return mismatches;
}

#if LOB_RT16_HAVE_AVX512
// The two bodies against each other on random images (junk included), every
// slot and count. Returns the number of cases run, or -1 after a mismatch.
template <class Total>
std::int64_t compare_bodies(int rounds) {
  using traits = width<Total>;
  std::int64_t cases = 0;
  for (int round = 0; round < rounds && failures == 0; ++round) {
    const image<Total> input = random_image<Total>();
    const std::uint32_t qty = random_qty(input);
    for (std::uint32_t slot = 0; slot <= traits::slots && failures == 0; ++slot) {
      ++cases;
      if (slot < traits::slots) {
        image<Total> from_512 = input, from_2 = input;
        avx512::remove_totals_slot(from_512.totals, slot, qty);
        avx2::remove_totals_slot(from_2.totals, slot, qty);
        if (!same(from_512, from_2)) report("remove_totals_slot", slot, qty, input, from_512, from_2);

        from_512 = input; from_2 = input;
        avx512::reduce_totals_slot(from_512.totals, slot, qty);
        avx2::reduce_totals_slot(from_2.totals, slot, qty);
        if (!same(from_512, from_2)) report("reduce_totals_slot", slot, qty, input, from_512, from_2);

        from_512 = input; from_2 = input;
        avx512::remove_tag_slot<Total>(from_512.tags, slot);
        avx2::remove_tag_slot<Total>(from_2.tags, slot);
        if (!same(from_512, from_2)) report("remove_tag_slot", slot, qty, input, from_512, from_2);
      }
      // slot doubles as the number of slots dropped (0..slots) and as count.
      image<Total> from_512 = input, from_2 = input;
      avx512::drop_first_k_slots(from_512.totals, from_512.tags, slot, qty);
      avx2::drop_first_k_slots(from_2.totals, from_2.tags, slot, qty);
      if (!same(from_512, from_2)) report("drop_first_k_slots", slot, qty, input, from_512, from_2);

      const auto count_512 = avx512::count_at_or_below(input.totals, slot, qty);
      const auto count_2 = avx2::count_at_or_below(input.totals, slot, qty);
      if (count_512 != count_2) {
        std::printf("MISMATCH (%s) count_at_or_below count=%u qty=%u: avx512 %u avx2 %u\n",
                    traits::name, slot, qty, count_512, count_2);
        print_image("input ", input);
        ++failures;
      }
    }
  }
  return failures == 0 ? cases : -1;
}
#endif

}  // namespace

int main() {
  constexpr int model_rounds = 100000;
  int model_mismatches = 0;
  model_mismatches += check_against_model<std::uint16_t, avx2_body<std::uint16_t>>(model_rounds);
  model_mismatches += check_against_model<std::uint32_t, avx2_body<std::uint32_t>>(model_rounds);
#if LOB_RT16_HAVE_AVX512
  model_mismatches += check_against_model<std::uint16_t, avx512_body<std::uint16_t>>(model_rounds);
  model_mismatches += check_against_model<std::uint32_t, avx512_body<std::uint32_t>>(model_rounds);
#endif
  model_mismatches += check_edge_totals<std::uint16_t, avx2_body<std::uint16_t>>();
  model_mismatches += check_edge_totals<std::uint32_t, avx2_body<std::uint32_t>>();
#if LOB_RT16_HAVE_AVX512
  model_mismatches += check_edge_totals<std::uint16_t, avx512_body<std::uint16_t>>();
  model_mismatches += check_edge_totals<std::uint32_t, avx512_body<std::uint32_t>>();
#endif
  if (model_mismatches != 0) return 1;
#if !LOB_RT16_HAVE_AVX512
  std::puts("node_ops_check: AVX2 body against the scalar model, both widths, ALL OK "
            "(no AVX-512 here, so no body-to-body comparison)");
  return 0;
#else
  constexpr int rounds = 6000;  // times (slots + 1) times 5 operations, per width
  const std::int64_t cases_16 = compare_bodies<std::uint16_t>(rounds);
  const std::int64_t cases_32 = compare_bodies<std::uint32_t>(rounds);
  if (failures != 0) return 1;
  std::printf("node_ops_check: %lld cases at 16 bits, %lld at 32 bits, ALL OK\n",
              static_cast<long long>(cases_16), static_cast<long long>(cases_32));
  return 0;
#endif
}
