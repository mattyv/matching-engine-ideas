// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Equivalence test of the node row operations of lob/rt16/node.hpp: the
// AVX-512 version (detail::node_ops_avx512) and the AVX2 version
// (detail::node_ops_avx2) must leave a node's bytes the same, and return the
// same counts, for every input.
//
// Each case builds a random node image (16 u16 totals, 16 u8 tags, and a
// guard area around them to catch stray writes), runs both versions on copies
// and compares every byte. The totals and tags are random, not just
// sensible running totals, so junk past the node's count and wrapping
// subtracts are covered. For each operation every slot (or number of slots
// dropped, or count) is tried, against quantities chosen to hit the edges:
// 0, 1, 65535, a value equal to one of the totals, and random.
//
// Second, independent oracle: a plain scalar model of what each operation
// means (loops over the orders, no vectors), run against every body this build
// has, on valid nodes only (a count, running totals that rise and fit in 16
// bits, arguments as the engine passes them). Two vector bodies that share a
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
#include <random>

#include "lob/rt16/node.hpp"

namespace {

namespace avx2 = lob::detail::node_ops_avx2;
#if LOB_RT16_HAVE_AVX512
namespace avx512 = lob::detail::node_ops_avx512;
#endif

// Guard bytes either side so a store outside the two rows shows up.
struct image {
  std::uint8_t before[16];
  alignas(32) std::uint16_t totals[16];
  alignas(16) std::uint8_t tags[16];
  std::uint8_t after[16];
};

std::mt19937_64 generator{20261215};

// Everything from here to the scalar model compares the two vector bodies with
// each other, so it exists only where both do.
#if LOB_RT16_HAVE_AVX512
bool same(const image& left, const image& right) {
  return std::memcmp(&left, &right, sizeof(image)) == 0;
}

void print_image(const char* label, const image& value) {
  std::printf("  %s totals:", label);
  for (const auto total : value.totals) std::printf(" %u", total);
  std::printf("\n  %s tags:  ", label);
  for (const auto tag : value.tags) std::printf(" %u", tag);
  std::printf("\n");
}

image random_image() {
  image value{};
  for (auto& byte : value.before) byte = static_cast<std::uint8_t>(generator());
  for (auto& byte : value.after) byte = static_cast<std::uint8_t>(generator());
  for (auto& byte : value.tags) byte = static_cast<std::uint8_t>(generator());
  const auto style = generator() % 3;
  std::uint32_t running = 0;
  for (auto& total : value.totals) {
    if (style == 0) {
      total = static_cast<std::uint16_t>(generator());  // arbitrary junk
    } else if (style == 1) {  // small sizes: sensible running totals
      running += static_cast<std::uint32_t>(generator() % 20);
      total = static_cast<std::uint16_t>(running);
    } else {  // big sizes: running totals that wrap past 65535
      running += static_cast<std::uint32_t>(generator() % 20000);
      total = static_cast<std::uint16_t>(running);
    }
  }
  return value;
}

std::uint32_t random_qty(const image& value) {
  switch (generator() % 6) {
    case 0: return 0;
    case 1: return 1;
    case 2: return 65535;
    case 3: return value.totals[generator() % 16];
    case 4: return static_cast<std::uint32_t>(generator() % 40);
    default: return static_cast<std::uint32_t>(generator() % 65536);
  }
}

int failures = 0;

void report(const char* name, std::uint32_t slot, std::uint32_t qty,
            const image& before, const image& from_512, const image& from_2) {
  std::printf("MISMATCH %s slot/k/count=%u qty=%u\n", name, slot, qty);
  print_image("input ", before);
  print_image("avx512", from_512);
  print_image("avx2  ", from_2);
  ++failures;
}
#endif

// ---------------------------------------------------------------- scalar model
// The bodies as callable objects, so one function can check each of them.
struct avx2_body {
  static constexpr const char* name = "avx2";
  static void remove_totals_slot(std::uint16_t* totals, std::uint32_t slot,
                                 std::uint32_t qty) {
    avx2::remove_totals_slot(totals, slot, qty);
  }
  static void remove_tag_slot(std::uint8_t* tags, std::uint32_t slot) {
    avx2::remove_tag_slot(tags, slot);
  }
  static void reduce_totals_slot(std::uint16_t* totals, std::uint32_t slot,
                                 std::uint32_t diff) {
    avx2::reduce_totals_slot(totals, slot, diff);
  }
  static void drop_first_k_slots(std::uint16_t* totals, std::uint8_t* tags,
                                 std::uint32_t whole_slots,
                                 std::uint32_t remaining) {
    avx2::drop_first_k_slots(totals, tags, whole_slots, remaining);
  }
  static std::uint32_t count_at_or_below(const std::uint16_t* totals,
                                         std::uint32_t count,
                                         std::uint32_t qty) {
    return avx2::count_at_or_below(totals, count, qty);
  }
};
#if LOB_RT16_HAVE_AVX512
struct avx512_body {
  static constexpr const char* name = "avx512";
  static void remove_totals_slot(std::uint16_t* totals, std::uint32_t slot,
                                 std::uint32_t qty) {
    avx512::remove_totals_slot(totals, slot, qty);
  }
  static void remove_tag_slot(std::uint8_t* tags, std::uint32_t slot) {
    avx512::remove_tag_slot(tags, slot);
  }
  static void reduce_totals_slot(std::uint16_t* totals, std::uint32_t slot,
                                 std::uint32_t diff) {
    avx512::reduce_totals_slot(totals, slot, diff);
  }
  static void drop_first_k_slots(std::uint16_t* totals, std::uint8_t* tags,
                                 std::uint32_t whole_slots,
                                 std::uint32_t remaining) {
    avx512::drop_first_k_slots(totals, tags, whole_slots, remaining);
  }
  static std::uint32_t count_at_or_below(const std::uint16_t* totals,
                                         std::uint32_t count,
                                         std::uint32_t qty) {
    return avx512::count_at_or_below(totals, count, qty);
  }
};
#endif

// One valid node: `count` orders of the given sizes, their running totals (all
// below 65536), junk in the entries past the count, and arbitrary tags.
struct valid_node {
  image bytes{};
  std::uint32_t count = 0;
  std::uint32_t sizes[16] = {};
};

// Draws a valid node: 1 to 16 orders, mostly small, sometimes big (but the
// total always fits in 16 bits).
valid_node random_valid_node() {
  for (;;) {
    valid_node node;
    for (auto& byte : node.bytes.before) byte = static_cast<std::uint8_t>(generator());
    for (auto& byte : node.bytes.after) byte = static_cast<std::uint8_t>(generator());
    node.count = 1 + static_cast<std::uint32_t>(generator() % 16);
    const std::uint32_t largest_size = generator() % 3 == 0 ? 4000 : 20;
    std::uint32_t running = 0;
    for (std::uint32_t slot = 0; slot < 16; ++slot) {
      if (slot < node.count) {
        node.sizes[slot] =
            1 + static_cast<std::uint32_t>(generator() % largest_size);
        running += node.sizes[slot];
        node.bytes.totals[slot] = static_cast<std::uint16_t>(running);
      } else {
        node.bytes.totals[slot] = static_cast<std::uint16_t>(generator());
      }
      node.bytes.tags[slot] = static_cast<std::uint8_t>(generator() % 16);
    }
    if (running <= 65535) return node;
  }
}

// Does `got` agree with `expected` on the first `live` entries (the rest of a
// node is don't-care: nothing reads past a node's count), and are the guard
// bytes around the two rows untouched (a store outside the rows is a bug even
// where the entries look right)?
bool agree_on_live(const image& got, const image& expected, std::uint32_t live) {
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
template <class Body>
int check_against_model(int rounds) {
  int mismatches = 0;
  const auto fail = [&](const char* operation) {
    if (++mismatches <= 4) {
      std::printf("MISMATCH %s: %s differs from the scalar model\n", operation,
                  Body::name);
    }
  };
  for (int round = 0; round < rounds; ++round) {
    const valid_node node = random_valid_node();
    const std::uint32_t count = node.count;
    const std::uint32_t total = node.bytes.totals[count - 1];
    const std::uint32_t slot = static_cast<std::uint32_t>(generator() % count);

    // Remove the order in `slot`: later entries move down one and lose its size.
    image removed = node.bytes;
    Body::remove_totals_slot(removed.totals, slot, node.sizes[slot]);
    Body::remove_tag_slot(removed.tags, slot);
    image expected = node.bytes;
    for (std::uint32_t at = slot; at + 1 < count; ++at) {
      expected.totals[at] = static_cast<std::uint16_t>(
          node.bytes.totals[at + 1] - node.sizes[slot]);
      expected.tags[at] = node.bytes.tags[at + 1];
    }
    if (!agree_on_live(removed, expected, count - 1)) fail("remove");

    // Shrink the order in `slot` by `diff` (less than its size): its total and
    // every later one drop by diff.
    if (node.sizes[slot] > 1) {
      const std::uint32_t diff =
          1 + static_cast<std::uint32_t>(generator() % (node.sizes[slot] - 1));
      image reduced = node.bytes;
      Body::reduce_totals_slot(reduced.totals, slot, diff);
      expected = node.bytes;
      for (std::uint32_t at = slot; at < count; ++at) {
        expected.totals[at] =
            static_cast<std::uint16_t>(node.bytes.totals[at] - diff);
      }
      if (!agree_on_live(reduced, expected, count)) fail("reduce");
    }

    // A trade of `remaining` lots, fewer than the node holds: it empties the
    // `whole` first orders and leaves the rest with `remaining` taken off.
    if (total > 1) {
      const std::uint32_t remaining =
          1 + static_cast<std::uint32_t>(generator() % (total - 1));
      std::uint32_t whole = 0;
      while (node.bytes.totals[whole] <= remaining) ++whole;
      if (Body::count_at_or_below(node.bytes.totals, count, remaining) != whole) {
        fail("count_at_or_below");
      }
      image dropped = node.bytes;
      Body::drop_first_k_slots(dropped.totals, dropped.tags, whole, remaining);
      expected = node.bytes;
      for (std::uint32_t at = whole; at < count; ++at) {
        expected.totals[at - whole] =
            static_cast<std::uint16_t>(node.bytes.totals[at] - remaining);
        expected.tags[at - whole] = node.bytes.tags[at];
      }
      if (!agree_on_live(dropped, expected, count - whole)) fail("drop");
    }

    // Quantities above 32767 (the top bit of a u16), and all 16 slots.
    const std::uint32_t big_qty = 32768 + static_cast<std::uint32_t>(generator() % 32768);
    std::uint32_t expected_count = 0;
    for (std::uint32_t at = 0; at < count; ++at) {
      expected_count += node.bytes.totals[at] <= big_qty ? 1U : 0U;
    }
    if (Body::count_at_or_below(node.bytes.totals, count, big_qty) !=
        expected_count) {
      fail("count_at_or_below (above 32767)");
    }
  }
  return mismatches;
}

}  // namespace

int main() {
  constexpr int model_rounds = 100000;
  int model_mismatches = check_against_model<avx2_body>(model_rounds);
#if LOB_RT16_HAVE_AVX512
  model_mismatches += check_against_model<avx512_body>(model_rounds);
#endif
  if (model_mismatches != 0) return 1;
#if !LOB_RT16_HAVE_AVX512
  std::puts("node_ops_check: AVX2 body against the scalar model, ALL OK "
            "(no AVX-512 here, so no body-to-body comparison)");
  return 0;
#else
  constexpr int rounds = 6000;  // times 17 slots times 5 operations
  std::uint64_t cases = 0;
  for (int round = 0; round < rounds && failures == 0; ++round) {
    const image input = random_image();
    const std::uint32_t qty = random_qty(input);
    for (std::uint32_t slot = 0; slot <= 16 && failures == 0; ++slot) {
      ++cases;
      if (slot < 16) {
        image from_512 = input, from_2 = input;
        avx512::remove_totals_slot(from_512.totals, slot, qty);
        avx2::remove_totals_slot(from_2.totals, slot, qty);
        if (!same(from_512, from_2)) report("remove_totals_slot", slot, qty, input, from_512, from_2);

        from_512 = input; from_2 = input;
        avx512::reduce_totals_slot(from_512.totals, slot, qty);
        avx2::reduce_totals_slot(from_2.totals, slot, qty);
        if (!same(from_512, from_2)) report("reduce_totals_slot", slot, qty, input, from_512, from_2);

        from_512 = input; from_2 = input;
        avx512::remove_tag_slot(from_512.tags, slot);
        avx2::remove_tag_slot(from_2.tags, slot);
        if (!same(from_512, from_2)) report("remove_tag_slot", slot, qty, input, from_512, from_2);
      }
      // slot doubles as the number of slots dropped (0..16) and as count.
      image from_512 = input, from_2 = input;
      avx512::drop_first_k_slots(from_512.totals, from_512.tags, slot, qty);
      avx2::drop_first_k_slots(from_2.totals, from_2.tags, slot, qty);
      if (!same(from_512, from_2)) report("drop_first_k_slots", slot, qty, input, from_512, from_2);

      const auto count_512 = avx512::count_at_or_below(input.totals, slot, qty);
      const auto count_2 = avx2::count_at_or_below(input.totals, slot, qty);
      if (count_512 != count_2) {
        std::printf("MISMATCH count_at_or_below count=%u qty=%u: avx512 %u avx2 %u\n",
                    slot, qty, count_512, count_2);
        print_image("input ", input);
        ++failures;
      }
    }
  }
  if (failures != 0) return 1;
  std::printf("node_ops_check: %llu cases, ALL OK\n",
              static_cast<unsigned long long>(cases));
  return 0;
#endif
}
