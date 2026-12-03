// tests/rt16_engine_fuzz.cpp - randomised differential test for
// include/lob/rt16_engine.hpp: drives lob::rt16_engine<Config> and a trivially
// correct reference model (instruments, two sides, price-time priority) with
// the same add()/cancel()/amend() calls and requires identical observable
// behaviour (fill sequences, filled/remaining, resting lots). Header + stdlib
// only.
//
// ponytail: random, not coverage-guided -- GCC has no libFuzzer and Clang has
// no contracts yet; build with -fsanitize=fuzzer -DLOB_LIBFUZZER once Clang
// gains contracts. ponytail: no structural invariant walker over the book's
// nodes; the end-of-input drain (cancel everything, then an
// immediate_or_cancel probe at the most aggressive price on each side) is what
// surfaces latent corruption.
//
// Build:  g++ -std=c++26 -fcontracts -O1 -march=native -Iinclude
// tests/rt16_engine_fuzz.cpp -o /tmp/f Run:    /tmp/f [inputs=20000] [seed=1]
// or /tmp/f <path-to-one-input-file>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <print>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "lob/rt16_engine.hpp"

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

// Price generation: most of the time cluster near each book's middle tick
// (so a buy and a sell land on overlapping prices often enough that roughly a
// third of adds cross), the rest of the time pick fully at random.
constexpr std::uint32_t k_cluster_cap = 8;
constexpr std::uint32_t k_cluster_denominator = 16;
constexpr std::uint32_t k_cluster_numerator = 14;
constexpr std::uint32_t k_rest_denominator = 8;  // ~1/8 of adds are IOC
constexpr std::uint32_t k_qty_up_jitter = 1000;
constexpr std::uint32_t k_amend_kinds = 4;
constexpr std::size_t k_cancel_pick_window = 4;
constexpr std::uint32_t k_drain_probe_qty = 1000000;
constexpr std::uint8_t k_side_bit_mask = 0x1;
constexpr std::uint8_t k_byte_high_bit_shift = 7;
constexpr std::uint32_t k_op_bias_count = 10;  // k_bias's row width
constexpr std::uint32_t k_qty_index_mask = 0x7FU;
constexpr std::uint64_t k_u32_max = 0xFFFFFFFFULL;
constexpr std::uint8_t k_config_count =
    7;  // dispatch()'s config selector modulus
constexpr std::uint8_t k_cfg_small_levels_sel = 5;
constexpr int k_strtoull_base = 10;
constexpr std::size_t k_default_inputs = 20000;
constexpr std::size_t k_min_input_len = 4;
constexpr std::size_t k_max_input_len = 4096;
constexpr int k_byte_max = 255;

enum OpKind : std::uint8_t { OP_ADD, OP_CANCEL, OP_AMEND, OP_PREFETCH };
// Index by [mix_bias][opcode % 10].
constexpr OpKind k_bias[4][10] = {
    {OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_ADD, OP_CANCEL, OP_CANCEL,
     OP_AMEND, OP_PREFETCH},
    {OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_ADD,
     OP_ADD, OP_AMEND, OP_PREFETCH},
    {OP_AMEND, OP_AMEND, OP_AMEND, OP_AMEND, OP_AMEND, OP_AMEND, OP_ADD, OP_ADD,
     OP_CANCEL, OP_PREFETCH},
    {OP_ADD, OP_ADD, OP_ADD, OP_CANCEL, OP_CANCEL, OP_CANCEL, OP_AMEND,
     OP_AMEND, OP_AMEND, OP_PREFETCH},
};

[[noreturn]] void fail(std::size_t op_index, const char* what) {
  std::println(stderr, "rt16_engine_fuzz: mismatch at op {}: {}", op_index,
               what);
  std::abort();
}

// Runs one input against lob::rt16_engine<Config>. Returns the number of
// engine calls made (for the summary line), or aborts via fail() on any
// divergence from the reference model.
template <class Config>
std::size_t run(const std::uint8_t* data, std::size_t size) {
  // NOLINTNEXTLINE(readability-identifier-naming): "book" is taken
  using Book = lob::rt16_engine<Config>;
  // NOLINTNEXTLINE(readability-identifier-naming): "id" is taken
  using Id = Config::order_id;
  using side_t = Book::side;
  using tif_t = Book::time_in_force;
  constexpr std::uint8_t k_buy = 0;
  constexpr std::uint8_t k_sell = 1;

  std::uint32_t num_instruments = 1U + (data[1] % 3U);
  std::size_t const node_capacity = k_node_caps[data[2] % 3];
  std::uint32_t mix = data[3] % 4U;
  Book book(num_instruments, node_capacity, k_id_capacity);
  std::uint32_t const levels = Book::levels_per_book;

  struct model_order {
    Id id;
    std::uint32_t qty;
  };
  // model[instrument][side][price] -> FIFO deque of resting orders.
  std::vector<std::array<std::vector<std::deque<model_order>>, 2>> model(
      num_instruments);
  std::vector<std::array<std::vector<std::uint64_t>, 2>> level_total(
      num_instruments);
  for (std::uint32_t i = 0; i < num_instruments; ++i) {
    model[i][k_buy].resize(levels);
    model[i][k_sell].resize(levels);
    level_total[i][k_buy].assign(levels, 0);
    level_total[i][k_sell].assign(levels, 0);
  }
  std::uint64_t model_total = 0;

  struct Live {  // NOLINT(readability-identifier-naming): "live" is taken
    Id id;
    std::uint32_t instrument;
    std::uint8_t side;
    std::uint32_t price;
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

  using fill_t = std::pair<Id, std::pair<std::uint32_t, std::uint32_t>>;

  // Consumes resting orders at model[instrument][side][price], FIFO, up to
  // `remaining`; removes fully-consumed orders from `live` as it goes.
  auto const consume_level = [&](std::uint32_t instrument, std::uint8_t side,
                                 std::uint32_t price, std::uint32_t& remaining,
                                 std::vector<fill_t>& fills) {
    auto& dq = model[instrument][side][price];
    while (!dq.empty() && remaining != 0) {
      model_order& front = dq.front();
      std::uint32_t const take = front.qty < remaining ? front.qty : remaining;
      fills.push_back({front.id, {take, price}});
      remaining -= take;
      level_total[instrument][side][price] -= take;
      model_total -= take;
      if (take == front.qty) {
        Id const finished = front.id;
        dq.pop_front();
        for (std::size_t i = 0; i < live.size(); ++i) {
          if (live[i].id == finished) {
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
            break;
          }
        }
        free_ids.push_back(static_cast<std::uint32_t>(finished));
      } else {
        front.qty -= take;
      }
    }
  };

  // Reference add(): crosses the opposite side first (buy consumes sell
  // prices 0..price ascending; sell consumes buy prices levels-1..price
  // descending -- the best opposite price first either way), then rests any
  // remainder unless `ioc`. Returns (fills, filled, remaining, resting).
  auto const ref_add = [&](std::uint32_t instrument, std::uint8_t side,
                           std::uint32_t price, std::uint32_t qty, Id id,
                           bool ioc) {
    std::vector<fill_t> fills;
    std::uint32_t remaining = qty;
    std::uint8_t const opp = side == k_buy ? k_sell : k_buy;
    if (side == k_buy) {
      for (std::uint32_t pp = 0; pp < levels && remaining != 0; ++pp) {
        if (pp > price) {
          break;
        }
        consume_level(instrument, opp, pp, remaining, fills);
      }
    } else {
      for (std::uint32_t pp = levels; pp-- > 0 && remaining != 0;) {
        if (pp < price) {
          break;
        }
        consume_level(instrument, opp, pp, remaining, fills);
      }
    }
    std::uint32_t const filled = qty - remaining;
    bool resting = false;
    if (remaining != 0 && !ioc) {
      model[instrument][side][price].push_back({id, remaining});
      level_total[instrument][side][price] += remaining;
      model_total += remaining;
      resting = true;
    }
    return std::tuple{fills, filled, remaining, resting};
  };

  auto const pick_live_index = [](std::uint8_t a, std::uint8_t b,
                                  std::size_t n) {
    std::size_t idx;
    std::size_t const window =
        n < k_cancel_pick_window ? n : k_cancel_pick_window;
    if (b % 3 == 0) {
      idx = a % window;
    } else if (b % 3 == 1) {
      idx = n - 1 - (a % window);
    } else {
      idx = ((n / 2) + a) % n;
    }
    return idx % n;
  };

  auto const cluster_price = [&](std::uint8_t b) {
    std::uint32_t const first_few =
        levels < k_cluster_cap ? levels : k_cluster_cap;
    std::uint32_t const half = levels / 2;
    std::uint32_t const mid_base =
        half >= first_few / 2 ? half - (first_few / 2) : 0;
    std::uint32_t price = (b % k_cluster_denominator < k_cluster_numerator)
                              ? mid_base + (b % first_few)
                              : (b % levels);
    return price >= levels ? levels - 1 : price;
  };

  std::size_t ops = 0;
  const std::uint8_t* recs = data + 4;
  std::size_t const nrecs = (size - 4) / 4;
  for (std::size_t r = 0; r < nrecs; ++r) {
    std::uint8_t op = recs[(r * 4) + 0];
    std::uint8_t a = recs[(r * 4) + 1];
    std::uint8_t b = recs[(r * 4) + 2];
    std::uint8_t c = recs[(r * 4) + 3];
    switch (k_bias[mix][op % k_op_bias_count]) {
      case OP_ADD: {
        std::uint32_t id32;
        if (!book.can_add() || !alloc_id(id32)) {
          break;
        }
        std::uint32_t inst = a % num_instruments;
        std::uint8_t side_u8 = (c >> k_byte_high_bit_shift) & k_side_bit_mask;
        std::uint32_t price = cluster_price(b);
        std::uint32_t qty =
            k_qty_table[(c & k_qty_index_mask) % k_qty_table_len];
        tif_t const tif = (((a ^ b ^ c) % k_rest_denominator) == 0)
                              ? tif_t::immediate_or_cancel
                              : tif_t::rest;
        bool const ioc = tif == tif_t::immediate_or_cancel;
        // add()'s precondition (when it may rest): the level's total after
        // the add must not exceed 0xFFFFFFFF.
        if (!ioc && qty > k_u32_max - level_total[inst][side_u8][price]) {
          free_ids.push_back(id32);
          break;
        }
        Id const id = static_cast<Id>(id32);
        std::vector<fill_t> actual_fills;
        auto const res = book.add(
            inst, static_cast<side_t>(side_u8), price, qty, id,
            [&](Id rid, std::uint32_t rqty, std::uint32_t rprice) {
              actual_fills.push_back({rid, {rqty, rprice}});
            },
            tif);
        auto [ref_fills, ref_filled, ref_remaining, ref_resting] =
            ref_add(inst, side_u8, price, qty, id, ioc);
        if (res.filled != ref_filled) {
          fail(r, "add() filled != reference");
        }
        if (res.remaining != ref_remaining) {
          fail(r, "add() remaining != reference");
        }
        if (actual_fills != ref_fills) {
          fail(r, "add() fill sequence != reference");
        }
        if (ref_resting) {
          live.push_back({id, inst, side_u8, price, res.resting});
        } else {
          free_ids.push_back(id32);
        }
        ++ops;
        break;
      }
      case OP_CANCEL: {
        if (live.empty()) {
          break;
        }
        std::size_t const idx = pick_live_index(a, b, live.size());
        Live const entry = live[idx];
        book.cancel(entry.instrument, entry.h);
        auto& dq = model[entry.instrument][entry.side][entry.price];
        auto const it = std::find_if(
            dq.begin(), dq.end(),
            [&](const model_order& o) { return o.id == entry.id; });
        std::uint32_t const qty = it->qty;
        dq.erase(it);
        level_total[entry.instrument][entry.side][entry.price] -= qty;
        model_total -= qty;
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
        free_ids.push_back(static_cast<std::uint32_t>(entry.id));
        ++ops;
        break;
      }
      case OP_AMEND: {
        if (live.empty() || !book.can_add()) {
          break;
        }
        std::size_t const idx = pick_live_index(a, b, live.size());
        Live const entry = live[idx];
        auto& dq = model[entry.instrument][entry.side][entry.price];
        auto const it = std::find_if(
            dq.begin(), dq.end(),
            [&](const model_order& o) { return o.id == entry.id; });
        std::uint32_t const qty_cur = it->qty;
        std::uint32_t const kind = c % k_amend_kinds;
        std::uint32_t new_price = entry.price;
        std::uint32_t new_qty = qty_cur;
        if (kind == 1 && qty_cur > 1) {
          new_qty = 1U + (b % (qty_cur - 1));
        } else if (kind == 2) {
          new_qty = qty_cur + 1U +
                    (k_qty_table[c % k_qty_table_len] % k_qty_up_jitter);
        } else if (kind == 3) {
          new_price = cluster_price(static_cast<std::uint8_t>(b ^ c));
          new_qty = k_qty_table[(a ^ c) % k_qty_table_len];
        }
        bool const in_place = new_price == entry.price && new_qty <= qty_cur;
        if (!in_place) {
          // Mirrors add()'s own precondition at the destination level, plus
          // the capacity this cancel-then-add may need; if either would be
          // violated, fall back to a harmless no-op rather than risk it.
          std::uint64_t const dest_total =
              level_total[entry.instrument][entry.side][new_price];
          if (!book.can_add() || new_qty > k_u32_max - dest_total) {
            new_price = entry.price;
            new_qty = qty_cur;
          }
        }
        bool const final_in_place =
            new_price == entry.price && new_qty <= qty_cur;
        std::vector<fill_t> ref_fills;
        std::uint32_t ref_filled = 0;
        std::uint32_t ref_remaining = new_qty;
        bool ref_resting = true;
        if (final_in_place) {
          std::uint32_t const diff = qty_cur - new_qty;
          if (diff != 0) {
            it->qty = new_qty;
            level_total[entry.instrument][entry.side][entry.price] -= diff;
            model_total -= diff;
          }
        } else {
          std::uint32_t const removed = it->qty;
          dq.erase(it);
          level_total[entry.instrument][entry.side][entry.price] -= removed;
          model_total -= removed;
          auto [fills2, filled2, remaining2, resting2] =
              ref_add(entry.instrument, entry.side, new_price, new_qty,
                      entry.id, false);
          ref_fills = fills2;
          ref_filled = filled2;
          ref_remaining = remaining2;
          ref_resting = resting2;
        }
        std::vector<fill_t> actual_fills;
        auto const res =
            book.amend(entry.instrument, entry.h, new_price, new_qty,
                       [&](Id rid, std::uint32_t rqty, std::uint32_t rprice) {
                         actual_fills.push_back({rid, {rqty, rprice}});
                       });
        if (res.filled != ref_filled) {
          fail(r, "amend() filled != reference");
        }
        if (res.remaining != ref_remaining) {
          fail(r, "amend() remaining != reference");
        }
        if (actual_fills != ref_fills) {
          fail(r, "amend() fill sequence != reference");
        }
        if (final_in_place) {
          if (!(res.resting == entry.h)) {
            fail(r, "amend() in-place reduce changed the handle");
          }
        } else if (ref_resting) {
          for (auto& lv : live) {
            if (lv.id == entry.id) {
              lv.price = new_price;
              lv.h = res.resting;
              break;
            }
          }
        } else {
          for (std::size_t i = 0; i < live.size(); ++i) {
            if (live[i].id == entry.id) {
              live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
              break;
            }
          }
          free_ids.push_back(static_cast<std::uint32_t>(entry.id));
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
  // require empty books on both sides of every instrument.
  bool const reverse_drain = (data[0] & 1) != 0;
  while (!live.empty()) {
    std::size_t const idx = reverse_drain ? 0 : live.size() - 1;
    Live const entry = live[idx];
    book.cancel(entry.instrument, entry.h);
    auto& dq = model[entry.instrument][entry.side][entry.price];
    auto const it =
        std::find_if(dq.begin(), dq.end(),
                     [&](const model_order& o) { return o.id == entry.id; });
    model_total -= it->qty;
    dq.erase(it);
    live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
    ++ops;
  }
  if (book.resting_lots() != 0) {
    fail(nrecs, "resting_lots() != 0 after draining every order");
  }
  for (std::uint32_t inst = 0; inst < num_instruments; ++inst) {
    for (std::uint8_t side_u8 : {k_buy, k_sell}) {
      std::uint32_t const aggressive_price = side_u8 == k_buy ? levels - 1 : 0;
      bool filled_anything = false;
      book.add(
          inst, static_cast<side_t>(side_u8), aggressive_price,
          k_drain_probe_qty, Id{0},
          [&](Id, std::uint32_t, std::uint32_t) { filled_anything = true; },
          tif_t::immediate_or_cancel);
      if (filled_anything) {
        fail(nrecs, "add() filled something after draining every order");
      }
    }
  }
  return ops;
}

std::size_t dispatch(const std::uint8_t* data, std::size_t size) {
  if (size < 4) {
    return 0;
  }
  switch (data[0] % k_config_count) {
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
    case k_cfg_small_levels_sel:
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
  std::size_t inputs = argc > 1
                           ? std::strtoull(argv[1], nullptr, k_strtoull_base)
                           : k_default_inputs;
  std::uint64_t seed =
      argc > 2 ? std::strtoull(argv[2], nullptr, k_strtoull_base) : 1;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::size_t> len_dist(k_min_input_len,
                                                      k_max_input_len);
  std::uniform_int_distribution<int> byte_dist(0, k_byte_max);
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
  std::println("rt16_engine_fuzz: {} inputs, {} ops, {:.2f}s", inputs,
               static_cast<unsigned long long>(total_ops), secs);
  return 0;
}
#endif
