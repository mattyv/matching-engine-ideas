// tests/rt16_books_fuzz.cpp - randomised differential test for
// include/lob/rt16_books.hpp: drives lob::rt16_books<Config> and a trivially
// correct reference model with the same operations and requires identical
// observable behaviour (fills, resting lots). Header + stdlib only.
//
// ponytail: random, not coverage-guided -- GCC has no libFuzzer and Clang has
// no contracts yet; build with -fsanitize=fuzzer -DLOB_LIBFUZZER once Clang
// gains contracts. ponytail: no structural invariant walker over the book's
// nodes; the end-of-input drain (cancel everything, then match for nothing) is
// what surfaces latent corruption.
//
// Build:  g++ -std=c++26 -fcontracts -O1 -march=native -Iinclude
// tests/rt16_books_fuzz.cpp -o /tmp/f Run:    /tmp/f [inputs=20000] [seed=1] or
// /tmp/f <path-to-one-input-file>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <print>
#include <random>
#include <vector>

#include "lob/rt16_books.hpp"

namespace {

// -------------------------------------------------------------------- configs
struct cfg_default : lob::rt16_default_config {};
struct cfg_no_tail_cache : lob::rt16_default_config {
  static constexpr bool tail_cache = false;
};
struct cfg_no_merge : lob::rt16_default_config {
  static constexpr bool merge = false;
};
struct cfg_no_table : lob::rt16_default_config {
  static constexpr bool id_table = false;
  static constexpr bool merge = false;
};
struct cfg_merge_delay0 : lob::rt16_default_config {
  static constexpr std::uint32_t merge_delay = 0;
};
struct cfg_small_levels : lob::rt16_default_config {
  using order_id = std::uint64_t;
  static constexpr std::uint32_t levels_per_book = 3;
};
struct cfg_big_levels : lob::rt16_default_config {
  static constexpr std::uint32_t levels_per_book = 200;
};

constexpr std::size_t k_id_capacity = 4096;
// 65536+ are oversize (wide-node) quantities; the rest are the pre-existing
// edge values around the u16 running-total boundary.
constexpr std::uint32_t k_qty_table[] = {
    1,     2,     3,     100,   4095,  4096,   21845,   32767,
    32768, 65534, 65535, 65536, 65537, 100000, 1000000, 3000000000U};
constexpr std::size_t k_qty_table_len =
    sizeof(k_qty_table) / sizeof(k_qty_table[0]);
constexpr std::size_t k_node_caps[] = {8, 32, 128};

enum OpKind : std::uint8_t { OP_ADD, OP_CANCEL, OP_MATCH, OP_PREFETCH };
// Index by [mix_bias][opcode % 10].
constexpr OpKind k_bias[4][10] = {
    {OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_CANCEL, OP_CANCEL,
     OP_MATCH, OP_PREFETCH},
    {OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_ADD,
     OP_ADD, OP_MATCH, OP_PREFETCH},
    {OP_MATCH, OP_MATCH, OP_MATCH, OP_MATCH, OP_MATCH, OP_MATCH, OP_ADD, OP_ADD,
     OP_CANCEL, OP_PREFETCH},
    {OP_ADD, OP_ADD, OP_ADD, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_MATCH,
     OP_MATCH, OP_MATCH, OP_PREFETCH},
};

[[noreturn]] void fail(std::size_t op_index, const char* what) {
  std::println(stderr, "rt16_books_fuzz: mismatch at op {}: {}", op_index,
               what);
  std::abort();
}

// Runs one input against lob::rt16_books<Config>. Returns the number of book
// calls made (for the summary line), or aborts via fail() on any divergence
// from the reference model.
template <class Config>
std::size_t run(const std::uint8_t* data, std::size_t size) {
  // NOLINTNEXTLINE(readability-identifier-naming): "book" is taken
  using Book = lob::rt16_books<Config>;
  // NOLINTNEXTLINE(readability-identifier-naming): "id" is taken
  using Id = Config::order_id;

  std::uint32_t num_books = 1U + (data[1] % 3U);
  std::size_t const node_capacity = k_node_caps[data[2] % 3];
  std::uint32_t mix = data[3] % 4U;
  Book book(num_books, node_capacity, k_id_capacity);

  struct model_order {
    Id id;
    std::uint32_t qty;
  };
  std::vector<std::vector<std::deque<model_order>>> model(
      num_books, std::vector<std::deque<model_order>>(Book::levels_per_book));
  // Mirrors level_entry::total (32-bit, per add()'s precondition) so the
  // harness can tell, before issuing an ADD, whether it would violate that
  // precondition -- and skip it rather than let a contract fire.
  std::vector<std::vector<std::uint64_t>> level_total(
      num_books, std::vector<std::uint64_t>(Book::levels_per_book, 0));
  std::uint64_t model_total = 0;

  struct Live {  // NOLINT(readability-identifier-naming): "live" is taken
    Id id;
    std::uint32_t book, level;
    Book::handle h;
  };
  std::vector<Live> live;

  std::vector<std::uint32_t> free_ids;
  std::uint32_t fresh_id = 0;
  auto const alloc_id = [&](std::uint32_t& out) {
    if (!free_ids.empty()) {
      out = free_ids.back();
      free_ids.pop_back();
      return true;
    }
    if (fresh_id < k_id_capacity) {
      out = fresh_id++;
      return true;
    }
    return false;
  };
  // Removes the live order with this id from its level's deque and from `live`;
  // returns its qty.
  auto const remove_live = [&](Id id, std::uint32_t b, std::uint32_t lvl) {
    auto& dq = model[b][lvl];
    std::uint32_t qty = 0;
    for (auto it = dq.begin(); it != dq.end(); ++it) {
      if (it->id == id) {
        qty = it->qty;
        dq.erase(it);
        break;
      }
    }
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (live[i].id == id) {
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
    }
    free_ids.push_back(static_cast<std::uint32_t>(id));
    level_total[b][lvl] -= qty;
    return qty;
  };

  std::size_t ops = 0;
  const std::uint8_t* recs = data + 4;
  std::size_t const nrecs = (size - 4) / 4;
  for (std::size_t r = 0; r < nrecs; ++r) {
    std::uint8_t op = recs[(r * 4) + 0];
    std::uint8_t a = recs[(r * 4) + 1];
    std::uint8_t b = recs[(r * 4) + 2];
    std::uint8_t c = recs[(r * 4) + 3];
    switch (k_bias[mix][op % 10]) {
      case OP_ADD: {
        std::uint32_t id32;
        if (!book.can_add() || !alloc_id(id32)) {
          break;
        }
        std::uint32_t bk = a % num_books;
        std::uint32_t first_few =
            Book::levels_per_book < 8 ? Book::levels_per_book : 8;
        std::uint32_t lvl =
            (b % 16 < 14) ? (b % first_few) : (b % Book::levels_per_book);
        std::uint32_t qty = k_qty_table[c % k_qty_table_len];
        // add()'s precondition: the level's total after the add must not exceed
        // 0xFFFFFFFF.
        if (qty > 0xFFFFFFFFULL - level_total[bk][lvl]) {
          free_ids.push_back(id32);
          break;
        }
        Id const id = static_cast<Id>(id32);
        auto const h = book.add((bk * Book::levels_per_book) + lvl, qty, id);
        live.push_back({id, bk, lvl, h});
        model[bk][lvl].push_back({id, qty});
        level_total[bk][lvl] += qty;
        model_total += qty;
        ++ops;
        break;
      }
      case OP_CANCEL: {
        if (live.empty()) {
          break;
        }
        std::size_t const n = live.size();
        std::size_t idx;
        if (b % 3 == 0) {
          idx = a % (n < 4 ? n : 4);
        } else if (b % 3 == 1) {
          idx = n - 1 - (a % (n < 4 ? n : 4));
        } else {
          idx = ((n / 2) + a) % n;
        }
        idx %= n;
        Live const entry = live[idx];
        book.cancel(entry.h);
        std::uint32_t qty = remove_live(entry.id, entry.book, entry.level);
        model_total -= qty;
        ++ops;
        break;
      }
      case OP_MATCH: {
        std::uint32_t bk = a % num_books;
        std::uint32_t want =
            1U + ((static_cast<std::uint32_t>(b) << 8 | c) % 200000U);
        std::vector<std::pair<Id, std::uint32_t>> ref_fills;
        std::uint32_t remaining = want;
        while (remaining != 0) {
          std::uint32_t lvl = Book::levels_per_book;
          for (std::uint32_t l = 0; l < Book::levels_per_book; ++l) {
            if (!model[bk][l].empty()) {
              lvl = l;
              break;
            }
          }
          if (lvl == Book::levels_per_book) {
            break;
          }
          auto& front = model[bk][lvl].front();
          if (front.qty <= remaining) {
            ref_fills.emplace_back(front.id, front.qty);
            remaining -= front.qty;
            model_total -= front.qty;
            remove_live(front.id, bk, lvl);
          } else {
            ref_fills.emplace_back(front.id, remaining);
            front.qty -= remaining;
            level_total[bk][lvl] -= remaining;
            model_total -= remaining;
            remaining = 0;
          }
        }
        std::vector<std::pair<Id, std::uint32_t>> actual_fills;
        std::uint32_t filled =
            book.match(bk, want, [&](Id id, std::uint32_t qty) {
              actual_fills.emplace_back(id, qty);
            });
        if (filled != want - remaining) {
          fail(r, "match() return value != reference");
        }
        if (actual_fills != ref_fills) {
          fail(r, "match() fill sequence != reference");
        }
        ++ops;
        break;
      }
      case OP_PREFETCH: {
        typename Book::handle h{};
        if (!live.empty()) {
          h = live[(a ^ b ^ c) % live.size()].h;
        }
        book.prefetch_cancel(h);
        book.prefetch_cancel_stage2(h);
        ++ops;
        break;
      }
    }
    if (book.resting_lots() != model_total) {
      fail(r, "resting_lots() != reference total");
    }
  }

  // Drain: cancel every remaining live order in a data-dependent order, then
  // require empty books.
  bool const reverse_drain = (data[0] & 1) != 0;
  while (!live.empty()) {
    std::size_t const idx = reverse_drain ? 0 : live.size() - 1;
    Live const entry = live[idx];
    book.cancel(entry.h);
    std::uint32_t qty = remove_live(entry.id, entry.book, entry.level);
    model_total -= qty;
    ++ops;
  }
  if (book.resting_lots() != 0) {
    fail(nrecs, "resting_lots() != 0 after draining every order");
  }
  for (std::uint32_t bk = 0; bk < num_books; ++bk) {
    bool filled_anything = false;
    book.match(bk, 1000000U,
               [&](Id, std::uint32_t) { filled_anything = true; });
    if (filled_anything) {
      fail(nrecs, "match() filled something after draining every order");
    }
  }
  return ops;
}

std::size_t dispatch(const std::uint8_t* data, std::size_t size) {
  if (size < 4) {
    return 0;
  }
  switch (data[0] % 7) {
    case 0:
      return run<cfg_default>(data, size);
    case 1:
      return run<cfg_no_tail_cache>(data, size);
    case 2:
      return run<cfg_no_merge>(data, size);
    case 3:
      return run<cfg_no_table>(data, size);
    case 4:
      return run<cfg_merge_delay0>(data, size);
    case 5:
      return run<cfg_small_levels>(data, size);
    default:
      return run<cfg_big_levels>(data, size);
  }
}

}  // namespace

extern "C" int
LLVMFuzzerTestOneInput(  // NOLINT(readability-identifier-naming):
                         // fixed libFuzzer entry-point name
    const std::uint8_t* data, std::size_t size) {
  dispatch(data, size);
  return 0;
}

#ifndef LOB_LIBFUZZER
int main(int argc, char** argv) {  // NOLINT(bugprone-exception-escape): a test
                                   // harness aborting on an uncaught
                                   // exception is acceptable
  // Exercises huge_page_memory_resource::do_is_equal, which no book operation
  // above reaches.
  if (!lob::huge_page_resource().is_equal(lob::huge_page_resource())) {
    fail(0, "huge_page_resource() is not self-equal");
  }
  if (argc > 1) {
    std::ifstream f(argv[1], std::ios::binary);
    if (f) {
      std::vector<std::uint8_t> buf((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
      std::size_t ops = dispatch(buf.data(), buf.size());
      std::println("replayed {}: {} bytes, {} ops, OK", argv[1], buf.size(),
                   ops);
      return 0;
    }
  }
  std::size_t inputs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20000;
  std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::size_t> len_dist(4, 4096);
  std::uniform_int_distribution<int> byte_dist(0, 255);
  std::vector<std::uint8_t> buf;
  std::uint64_t total_ops = 0;
  auto const t0 = std::chrono::steady_clock::now();
  for (std::size_t i = 0; i < inputs; ++i) {
    buf.resize(len_dist(rng));
    for (auto& byte : buf) {
      byte = static_cast<std::uint8_t>(byte_dist(rng));
    }
    total_ops += dispatch(buf.data(), buf.size());
  }
  double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  std::println("rt16_books_fuzz: {} inputs, {} ops, {:.2f}s", inputs,
               static_cast<unsigned long long>(total_ops), secs);
  return 0;
}
#endif
