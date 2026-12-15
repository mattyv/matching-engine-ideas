// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Equivalence test of the node row operations of lob/rt16/node.hpp: the AVX-512 version
// (detail::node_ops_avx512) and the AVX2 version (detail::node_ops_avx2) must
// leave a node's bytes, and return the same counts, for every input.
//
// Each case builds a random node image (16 u16 totals, 16 u8 tags, and a
// guard area around them to catch stray writes), runs both versions on copies
// and compares every byte. The totals and tags are random, not just
// sensible running totals, so junk past the node's count and wrapping
// subtracts are covered. For each operation every slot (or number of slots
// dropped, or count) is tried, against quantities chosen to hit the edges:
// 0, 1, 65535, a value equal to one of the totals, and random.
//
// Needs a compiler that has AVX-512 BW, VL and VBMI2 (the AVX2 version alone
// has nothing to compare with). Prints ALL OK, or the first mismatch, and
// exits non-zero on a mismatch.
//
// g++-16 -O2 -march=native -std=c++26 -DNDEBUG -Iinclude bench/node_ops_check.cpp
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>

#include "lob/rt16/node.hpp"

#if !LOB_RT16_HAVE_AVX512
int main() {
  std::puts("node_ops_check: needs AVX-512 BW/VL/VBMI2 to compare against; skipped");
  return 0;
}
#else

namespace {

namespace avx2 = lob::detail::node_ops_avx2;
namespace avx512 = lob::detail::node_ops_avx512;

// Guard bytes either side so a store outside the two rows shows up.
struct image {
  std::uint8_t before[16];
  alignas(32) std::uint16_t totals[16];
  alignas(16) std::uint8_t tags[16];
  std::uint8_t after[16];
};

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

std::mt19937_64 generator{20261215};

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

}  // namespace

int main() {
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
}
#endif
