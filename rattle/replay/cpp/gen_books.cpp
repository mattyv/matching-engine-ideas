// gen_books: writes a replay workload that does not fit in the cache: many instruments, hundreds of thousands of resting
// orders, in the same ESREQ001 format the replay twins and the Rattle replay read (see scripts/es_to_requests.py).
//
//   gen_books OUTPUT_PREFIX [seed=1] [instruments=500] [requests=15000000] [target=500000] [band=300] [size_factor=1]
//   writes OUTPUT_PREFIX.req and OUTPUT_PREFIX.meta.json, each under a temporary name and renamed when complete (the .meta.json
//   last, so a file with that name means the whole workload was written); every write and close is checked
//
// The generator drives a real engine (rt16, the twin's caps) as the book, so a cancel or amend always names an order
// that is live, fills are known, and "no refusals for room" is checked: it stops with an error if the engine refuses.
//  - Each request picks an instrument at random (an add), or a live order at random (cancel, amend): all instruments
//    and both sides in play. Prices sit in a band of `band` ticks each side of the middle (2,048): half the resting
//    orders within the first 12 ticks (dense levels, tens of orders, so nodes fill, half-empty and merge), half spread
//    over the whole band (about one order per level, so the book spreads over many nodes and exceeds a cache).
//  - Build phase until `target` orders rest: 80% adds, 4% cancels, 14% amends, 2% aggressors. Then steady: 20% amends,
//    3% aggressors, and adds and cancels in proportion to keep the resting count near `target`.
//  - Amends: 30% shrink in place, 50% move the price a few ticks (re-add, loses time priority), 20% grow (re-add).
//  - Aggressors cross the book: 75% IOC with a limit past the whole band and a size meant to sweep n orders, n drawn
//    from 1 (55%), 2-3 (25%), 4-7 (10%), 8-15 (5%), 16-31 (3%), 32-63 (1.5%), 64-127 (0.5%); 25% are limit orders
//    that cross by a tick or two and rest the remainder. The sweeps actually achieved are printed.
//  - Sizes: 55% one lot, 25% 2-5, 12% 6-30, 6% 31-150, 2% 151-400; a grown amend goes up to 4,095 at most.
//  - Time stamps: 1 us per request from 1 s past midnight, so "from=00:00:00" starts the window at
//    first_non_snapshot_request, the end of the build phase; everything before it is the untimed start of the day.
//  - size_factor=N multiplies every quantity written to the file by N, and nothing else: the book is run and every choice
//    made at the unscaled sizes, so the stream is the same requests and (price-time priority does not depend on the unit)
//    the same fills, N times larger. size_factor=70000 is the "big sizes" workload: every order is above 65,535 lots, which
//    needs rt32 or wide nodes. The generator stops if a quantity or the lots at a price level, times N, passes a u32
//    (the engines' precondition), and prints the largest of each.
// Prints orders resting, nodes and levels used and the memory they cover, so the workload can be judged against a cache.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "lob/rt/engine.hpp"

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct policy : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 4096;
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
  static constexpr bool allow_wide_orders = false;
};

namespace {

constexpr u32 middle_price = 2048;

struct live_order {
  u16 price;
  u16 qty;
  u32 instrument;
  u8 side;
  u32 slot;  // position in the live list, or empty_slot when the order is gone
};
constexpr u32 empty_slot = ~0u;

}  // namespace

[[noreturn]] void die(const char* what) {
  perror(what);
  exit(1);
}
void checked_write(const void* data, size_t size, size_t count, FILE* file) {
  if (fwrite(data, size, count, file) != count) die("write output");
}

int main(int argc, char** argv) {
  std::string prefix;
  u64 seed = 1, request_target = 15'000'000, resting_target = 500'000;
  u32 instruments = 500, band = 300;
  u64 size_factor = 1;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    const auto value_of = [&](const char* key) -> const char* {
      const std::string head = std::string(key) + "=";
      return argument.rfind(head, 0) == 0 ? argument.c_str() + head.size() : nullptr;
    };
    if (const char* value = value_of("seed")) seed = strtoull(value, nullptr, 10);
    else if (const char* value = value_of("instruments")) instruments = (u32)atoi(value);
    else if (const char* value = value_of("requests")) request_target = strtoull(value, nullptr, 10);
    else if (const char* value = value_of("target")) resting_target = strtoull(value, nullptr, 10);
    else if (const char* value = value_of("band")) band = (u32)atoi(value);
    else if (const char* value = value_of("size_factor")) size_factor = strtoull(value, nullptr, 10);
    else if (argument.find('=') == std::string::npos && prefix.empty()) prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  if (prefix.empty()) {
    fprintf(stderr, "usage: gen_books PREFIX [seed=1] [instruments=500] [requests=15000000] [target=500000] [band=300] [size_factor=1]\n");
    return 2;
  }
  if (size_factor < 1 || size_factor > 0xFFFFFFFFull) {
    fprintf(stderr, "size_factor must be 1 to 4294967295\n");
    return 2;
  }
  std::mt19937_64 random(seed);
  const auto below = [&](u64 limit) { return (u64)(random() % limit); };
  const auto chance = [&](double fraction) { return (double)(random() >> 11) * (1.0 / 9007199254740992.0) < fraction; };

  lob::rt_engine<policy> engine(instruments);
  std::vector<live_order> orders;       // by replay index
  std::vector<u64> handle_of;           // by replay index
  std::vector<u32> live;                // replay indices of the orders that rest
  const std::string request_path = prefix + ".req", meta_path = prefix + ".meta.json";
  const std::string request_temp = request_path + ".tmp", meta_temp = meta_path + ".tmp";
  FILE* output = fopen(request_temp.c_str(), "wb");
  if (!output) {
    perror("open output");
    return 1;
  }
  char header[32] = {};
  memcpy(header, "ESREQ001", 8);
  checked_write(header, 1, 32, output);  // the count is patched at the end
  std::vector<char> buffer;
  buffer.reserve(40 * 65536);

  u64 request_count = 0, build_end = 0;
  u64 type_counts[3] = {}, refused = 0;
  u64 sweep_counts[8] = {};
  u64 resting_lots_sum = 0;  // sizes of the live orders, for the sweep target
  u32 fills_this_request = 0;

  u64 largest_qty = 0, largest_level = 0;  // unscaled: of any request, and of any price level after a change to it
  const auto check_fits = [&](u64 lots, const char* what) {
    if (lots * size_factor > 0xFFFFFFFFull) {
      fprintf(stderr, "%s of %llu lots times size_factor %llu passes a u32: choose a smaller size_factor\n", what,
              (unsigned long long)lots, (unsigned long long)size_factor);
      exit(1);
    }
  };
  const auto note_level = [&](u32 instrument, u8 side, u32 price) {
    const u64 lots = engine.level_total(instrument, (lob::side)side, price);
    largest_level = std::max(largest_level, lots);
    check_fits(lots, "a price level");
  };
  const auto emit = [&](u8 type, u64 handle, u32 owner, u32 instrument, u32 price, u32 qty, u8 side, u8 tif) {
    lob::request request{};
    request.handle = handle;
    request.owner = owner;
    request.instrument = instrument;
    request.price = price;
    largest_qty = std::max<u64>(largest_qty, qty);
    check_fits(qty, "a quantity");
    request.qty = (u32)(qty * size_factor);
    request.type = type;
    request.side = side;
    request.tif = tif;
    u64 timestamp = 1'000'000'000ull + request_count * 1000ull;
    buffer.insert(buffer.end(), reinterpret_cast<const char*>(&request), reinterpret_cast<const char*>(&request) + sizeof request);
    buffer.insert(buffer.end(), reinterpret_cast<const char*>(&timestamp), reinterpret_cast<const char*>(&timestamp) + 8);
    if (buffer.size() >= 40 * 65536) {
      checked_write(buffer.data(), 1, buffer.size(), output);
      buffer.clear();
    }
    ++request_count;
  };
  const auto remove_live = [&](u32 replay_index) {
    live_order& order = orders[replay_index];
    const u32 last = live.back();
    live[order.slot] = last;
    orders[last].slot = order.slot;
    live.pop_back();
    order.slot = empty_slot;
    resting_lots_sum -= order.qty;
  };
  const auto fill = [&](u32, u32 owner, u32 qty, u32, u32 leaves) {
    ++fills_this_request;
    live_order& order = orders[owner];
    if (leaves == 0) {
      remove_live(owner);  // takes the order's lots off the running sum
    } else {
      resting_lots_sum -= qty;
      order.qty = (u16)leaves;
    }
  };
  const auto size_draw = [&]() -> u32 {
    const double roll = (double)(random() >> 11) * (1.0 / 9007199254740992.0);
    if (roll < 0.55) return 1;
    if (roll < 0.80) return 2 + (u32)below(4);
    if (roll < 0.92) return 6 + (u32)below(25);
    if (roll < 0.98) return 31 + (u32)below(120);
    return 151 + (u32)below(250);
  };
  const auto resting_price = [&](u8 side) -> u32 {
    const u32 distance = chance(0.5) ? (u32)below(12) : (u32)below(band);  // half the orders crowd the first 12 ticks
    return side == 1 ? middle_price + 1 + distance : middle_price - distance;
  };
  const auto note_result = [&](const lob::result& result, u32 replay_index, u32 instrument, u32 price, u8 side, bool is_add) {
    if (result.rejected) {
      fprintf(stderr, "add refused: instrument %u price %u side %d\n", instrument, price, side);
      ++refused;
      return;
    }
    if (is_add) {
      handle_of[replay_index] = result.resting.value();
      if (result.resting.value() != 0) {
        live_order& order = orders[replay_index];
        order = live_order{(u16)price, (u16)result.remaining, instrument, side, (u32)live.size()};
        live.push_back(replay_index);
        resting_lots_sum += result.remaining;
      }
    }
  };
  const auto do_add = [&](u32 instrument, u8 side, u32 price, u32 qty, u8 tif) {
    const u32 replay_index = (u32)orders.size();
    orders.push_back(live_order{0, 0, instrument, side, empty_slot});
    handle_of.push_back(0);
    emit(0, 0, replay_index, instrument, price, qty, side, tif);
    fills_this_request = 0;
    const lob::result result = engine.add(instrument, (lob::side)side, price, qty, replay_index, fill, (lob::time_in_force)tif);
    note_result(result, replay_index, instrument, price, side, true);
    note_level(instrument, side, std::min<u32>(price, policy::levels_per_book - 1));
    if (tif == 1 && fills_this_request > 0) ++sweep_counts[std::min<u32>(7, 1 + (31 - (u32)__builtin_clz(fills_this_request)))];
    ++type_counts[0];
  };
  const auto sweep_orders_draw = [&]() -> u32 {
    const double roll = (double)(random() >> 11) * (1.0 / 9007199254740992.0);
    if (roll < 0.55) return 1;
    if (roll < 0.80) return 2 + (u32)below(2);
    if (roll < 0.90) return 4 + (u32)below(4);
    if (roll < 0.95) return 8 + (u32)below(8);
    if (roll < 0.98) return 16 + (u32)below(16);
    if (roll < 0.995) return 32 + (u32)below(32);
    return 64 + (u32)below(64);
  };

  bool building = true;
  const auto started = std::chrono::steady_clock::now();
  while (request_count < request_target) {
    if (building && live.size() >= resting_target) {
      building = false;
      build_end = request_count;
    }
    const double roll = (double)(random() >> 11) * (1.0 / 9007199254740992.0);
    const double amend_share = building ? 0.14 : 0.20, aggressor_share = building ? 0.02 : 0.03;
    const double cancel_cut_base = building ? 0.04 : 0.0;
    if (roll < aggressor_share) {
      const u8 side = (u8)below(2);  // the side of the aggressor: 0 buys (sweeps the asks), 1 sells
      const u32 instrument = (u32)below(instruments);
      if (chance(0.75)) {
        const double mean_size = live.empty() ? 1.0 : (double)resting_lots_sum / (double)live.size();
        const u32 qty = (u32)(sweep_orders_draw() * mean_size * 0.45 * (0.5 + (double)below(100) / 100.0)) + 1;
        const u32 limit = side == 0 ? middle_price + band + 1 : middle_price - band - 1;
        do_add(instrument, side, limit, qty, 1);
      } else {
        const u32 limit = side == 0 ? middle_price + 1 + (u32)below(3) : middle_price - (u32)below(3);
        do_add(instrument, side, limit, 1 + (u32)below(60), 0);
      }
    } else if (roll < aggressor_share + amend_share && !live.empty()) {
      const u32 replay_index = live[below(live.size())];
      live_order& order = orders[replay_index];
      const double kind = (double)below(100) / 100.0;
      u32 new_price = order.price, new_qty = order.qty;
      if (kind < 0.30 && order.qty > 1) {
        new_qty = 1 + (u32)below(order.qty - 1);
      } else if (kind < 0.80) {
        const u32 low = order.side == 1 ? middle_price + 1 : middle_price - band + 1;
        const u32 high = order.side == 1 ? middle_price + band : middle_price;
        const int step = (1 + (int)below(5)) * (below(2) ? 1 : -1);
        new_price = (u32)std::clamp<int>((int)order.price + step, (int)low, (int)high);
        if (new_price == order.price) new_price = order.price == low ? low + 1 : order.price - 1;
      } else {
        new_qty = std::min<u32>(4095, order.qty + 1 + (u32)below(50));
        if (new_qty == order.qty) new_qty = order.qty - 1 ? order.qty - 1 : 1;
      }
      emit(2, replay_index, 0, order.instrument, new_price, new_qty, order.side, 0);
      fills_this_request = 0;
      const lob::result result = engine.amend(lob::handle{handle_of[replay_index]}, new_price, new_qty, fill);
      note_level(order.instrument, order.side, new_price);
      ++type_counts[2];
      if (result.rejected || result.stale) {
        fprintf(stderr, "amend of replay index %u refused: rejected %d stale %d, price %u qty %u (was %u at %u)\n", replay_index, result.rejected, result.stale, new_price, new_qty, order.qty, order.price);
        ++refused;
      } else if (result.resting.value() == 0) {
        remove_live(replay_index);  // the re-add crossed and traded all of it
      } else {
        // the order stays live under the same replay index (a re-add changes its place in the queue only); a re-add
        // that crossed may have traded part of it
        order.price = (u16)new_price;
        resting_lots_sum += result.remaining;
        resting_lots_sum -= order.qty;
        order.qty = (u16)result.remaining;
      }
    } else {
      const double share_add = building ? 1.0 - cancel_cut_base / (1.0 - aggressor_share - amend_share)
                                        : std::clamp(0.52 + 2.0 * ((double)resting_target - (double)live.size()) / (double)resting_target, 0.40, 0.65);
      if (!live.empty() && !chance(share_add)) {
        const u32 replay_index = live[below(live.size())];
        const live_order order = orders[replay_index];
        emit(1, replay_index, 0, order.instrument, 0, 0, order.side, 0);
        const bool cancelled = engine.cancel(lob::handle{handle_of[replay_index]});
        ++type_counts[1];
        if (!cancelled) {
          fprintf(stderr, "cancel of replay index %u was stale\n", replay_index);
          ++refused;
        }
        remove_live(replay_index);
      } else {
        const u8 side = (u8)below(2);
        do_add((u32)below(instruments), side, resting_price(side), size_draw(), 0);
      }
    }
    if (refused != 0) {
      fprintf(stderr, "the engine refused or called stale a request that should be valid, at request %llu\n", (unsigned long long)request_count);
      return 1;
    }
  }
  checked_write(buffer.data(), 1, buffer.size(), output);
  if (fseek(output, 8, SEEK_SET) != 0) die("seek in output");
  const u64 header_fields[3] = {request_count, 40, 0};
  checked_write(header_fields, 8, 3, output);
  if (fclose(output) != 0) die("close output");
  if (rename(request_temp.c_str(), request_path.c_str()) != 0) die("rename output");
  FILE* meta = fopen(meta_temp.c_str(), "w");
  if (!meta) die("open meta");
  if (fprintf(meta,
          "{\"requests\": %llu, \"replay_indices\": %zu, \"levels_per_book\": 4096, \"first_non_snapshot_request\": %llu, "
          "\"midnight_utc_ns\": 0, \"instruments\": %u, \"seed\": %llu}\n",
          (unsigned long long)request_count, orders.size(), (unsigned long long)build_end, instruments, (unsigned long long)seed) < 0)
    die("write meta");
  if (fclose(meta) != 0) die("close meta");
  if (rename(meta_temp.c_str(), meta_path.c_str()) != 0) die("rename meta");

  // What the final book covers in memory: nodes and id rows in use, the ticket entries ever issued, the level entries
  // on cache lines that hold a used level.
  u64 levels_used = 0;
  std::vector<bool> level_line_used((size_t)instruments * 2 * 4096 / 4, false);
  for (u32 instrument = 0; instrument < instruments; ++instrument)
    for (u32 side = 0; side < 2; ++side)
      for (u32 price = 0; price < 4096; ++price)
        if (engine.level_total(instrument, (lob::side)side, price) != 0) {
          ++levels_used;
          // book * levels + ladder position: sells store a price as is, buys upside down
          const u64 ladder = side == 1 ? price : 4095 - price;
          level_line_used[((u64)(instrument * 2 + side) * 4096 + ladder) / 4] = true;
        }
  u64 level_lines = 0;
  for (bool used : level_line_used) level_lines += used;
  const u64 nodes_in_use = policy::node_capacity - engine.free_nodes();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  printf("gen_books: %llu requests in %.1f s (adds %llu, cancels %llu, amends %llu), %zu replay indices\n", (unsigned long long)request_count,
         seconds, (unsigned long long)type_counts[0], (unsigned long long)type_counts[1], (unsigned long long)type_counts[2],
         orders.size());
  printf("build phase: first %llu requests (until %llu orders rest); window from there: %llu requests\n", (unsigned long long)build_end,
         (unsigned long long)resting_target, (unsigned long long)(request_count - build_end));
  printf("size_factor %llu: largest quantity %llu lots (written as %llu), largest price level %llu lots (%llu scaled); u32 max %llu\n",
         (unsigned long long)size_factor, (unsigned long long)largest_qty, (unsigned long long)(largest_qty * size_factor),
         (unsigned long long)largest_level, (unsigned long long)(largest_level * size_factor), 0xFFFFFFFFull);
  printf("orders resting at the end: %zu (%llu lots); nodes in use %llu (high water %zu); levels with orders %llu of %llu\n", live.size(),
         (unsigned long long)engine.resting_lots(), (unsigned long long)nodes_in_use, engine.node_high_water(), (unsigned long long)levels_used,
         (unsigned long long)instruments * 2 * 4096);
  const double node_mb = (double)nodes_in_use * 64 / 1048576.0, row_mb = (double)nodes_in_use * 128 / 1048576.0;
  const u64 tickets_issued = engine.census().tickets_issued;
  const double ticket_mb = (double)tickets_issued * 8 / 1048576.0, level_mb = (double)level_lines * 64 / 1048576.0;
  printf("memory the book covers: nodes %.1f MB + id rows %.1f MB + ticket entries %.1f MB (%zu issued) + level lines %.1f MB = %.1f MB\n",
         node_mb, row_mb, ticket_mb, (size_t)tickets_issued, level_mb, node_mb + row_mb + ticket_mb + level_mb);
  printf("IOC aggressors that swept, by orders swept (1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+; index 0 is unused):");
  for (int bucket = 0; bucket < 8; ++bucket) printf(" %llu", (unsigned long long)sweep_counts[bucket]);
  printf("\n");
  return 0;
}
