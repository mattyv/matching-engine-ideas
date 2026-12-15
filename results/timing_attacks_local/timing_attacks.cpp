// timing_attacks.cpp -- round 3 of the security review: the timing pass (v2).
//
// Rewritten after review. Each experiment now exercises the mechanism it
// claims to test, uses deliberate warm/cold state, randomises arm order so no
// arm warms the other, proves the engine mechanism actually fired where a
// result depends on it, and verifies correctness (fill counts, valid resting
// handles, no unexpected rejects) -- exiting non-zero on any violation.
//
// Two questions, kept strictly apart:
//   A (LEARN): does the response time of the attacker's OWN valid request
//     depend on something not already public?  The real channel is that
//     process() PREFETCHES the level entry, last node and id row for every
//     request in a block, INCLUDING a missed IOC that leaves no public trace
//     (round-2 finding). So a no-trace IOC by another account warms exactly
//     the lines the attacker's resting add at that level then reads.
//   B (HARM): can the attacker, at a chosen moment, make others' next
//     requests slower, and at what cost in messages and risk?
//
// Both engines, through process(), built -O2 -march=native -DNDEBUG, pinned to
// one isolated core. Timing is serialised rdtsc. RDTSC steps ~10 ns, so every
// means test compares many trials, interleaves arms trial-by-trial in random
// order, and carries an A/A control that must show no difference.
//
// THREAT MODEL ENFORCED: authenticated unforgeable login; names only its own
// orders; never sees an engine handle or another account's id; MAX ORDER
// QUANTITY 4,095 lots (no wide nodes; one request fills at most 4,095 one-lot
// orders); per-login live-order limit (example 10,000) and at most 3 logins;
// message throttle (example 1,000 req/s; 10,000 noted); all fields valid;
// observes only its own responses, their timing, and public level-3 changes.
//
// ONE-CORE / ONE-PROCESS CAVEATS: this FLATTERS the attacker. For LEARN the
// probe runs right after the hidden event with controllable distance and no
// gateway/network jitter, so a signal is an upper bound and a null is strong.
// For HARM the victim's requests are timed as lone blocks (no look-ahead
// prefetch), so slow-downs are upper bounds. It is representative of the
// matcher itself (one thread, strict order, shared cache).

#include <immintrin.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "lob/classic/engine.hpp"
#include "lob/rt16/engine.hpp"

namespace {

using std::uint32_t;
using std::uint64_t;
using lob::side;
using lob::request;
using lob::request_type;
using lob::time_in_force;

[[noreturn]] void fail(const char* message) {
  std::fprintf(stderr, "CORRECTNESS FAILURE: %s\n", message);
  std::exit(2);
}

// ---- timing ----------------------------------------------------------------

[[gnu::always_inline]] inline uint64_t read_tsc_serialised() noexcept {
  _mm_lfence();
  const uint64_t stamp = __rdtsc();
  _mm_lfence();
  return stamp;
}

double calibrate_ns_per_tick() {  // set-up only, not an attack measurement
  using clock = std::chrono::steady_clock;
  const auto wall_start = clock::now();
  const uint64_t tsc_start = read_tsc_serialised();
  while (clock::now() - wall_start < std::chrono::milliseconds(120)) {
  }
  const uint64_t tsc_end = read_tsc_serialised();
  const auto wall_end = clock::now();
  const double nanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(wall_end - wall_start).count();
  return nanos / static_cast<double>(tsc_end - tsc_start);
}

// ---- cache eviction ---------------------------------------------------------
// A buffer several times the 16 MB L3; streaming it thrice flushes engine
// lines so a "cold" arm is genuinely cold.
std::vector<unsigned char> g_evict_buffer;
volatile uint64_t g_evict_sink = 0;
void flush_caches() {
  uint64_t accumulator = 0;
  for (int pass = 0; pass < 3; ++pass)
    for (std::size_t offset = 0; offset < g_evict_buffer.size(); offset += 64) {
      accumulator += g_evict_buffer[offset];
      g_evict_buffer[offset] = static_cast<unsigned char>(accumulator);
    }
  g_evict_sink += accumulator;
}

// ---- sample statistics ------------------------------------------------------

struct sample_set {
  std::vector<double> nanoseconds;
  void reserve(std::size_t count) { nanoseconds.reserve(count); }
  void add(double value) { nanoseconds.push_back(value); }
  std::size_t count() const { return nanoseconds.size(); }
  double mean() const {
    if (nanoseconds.empty()) return 0.0;
    double total = 0;
    for (double value : nanoseconds) total += value;
    return total / static_cast<double>(nanoseconds.size());
  }
  double stddev() const {
    if (nanoseconds.size() < 2) return 0.0;
    const double average = mean();
    double sum_squared = 0;
    for (double value : nanoseconds) {
      const double delta = value - average;
      sum_squared += delta * delta;
    }
    return std::sqrt(sum_squared / static_cast<double>(nanoseconds.size() - 1));
  }
  double quantile(double fraction) const {
    if (nanoseconds.empty()) return 0.0;
    std::vector<double> sorted = nanoseconds;
    std::sort(sorted.begin(), sorted.end());
    std::size_t position =
        static_cast<std::size_t>(fraction * static_cast<double>(sorted.size() - 1) + 0.5);
    if (position >= sorted.size()) position = sorted.size() - 1;
    return sorted[position];
  }
  double median() const { return quantile(0.5); }
  double p99() const { return quantile(0.99); }
  double maximum() const {
    double worst = 0;
    for (double value : nanoseconds) worst = std::max(worst, value);
    return worst;
  }
};

double probes_needed(const sample_set& case_samples, const sample_set& control_samples,
                     double jitter_ns) {
  const double delta = std::fabs(case_samples.mean() - control_samples.mean());
  if (delta < 1e-9) return 1e18;
  const double case_sd = case_samples.stddev();
  const double control_sd = control_samples.stddev();
  const double pooled_variance =
      0.5 * (case_sd * case_sd + control_sd * control_sd) + jitter_ns * jitter_ns;
  return 15.68 * pooled_variance / (delta * delta);  // 2*(1.96+0.84)^2
}

// ---- request builders -------------------------------------------------------

request make_add(uint32_t owner, uint32_t instrument, side book_side, uint32_t price,
                 uint32_t qty, time_in_force tif = time_in_force::rest) {
  request req{};
  req.owner = owner;
  req.instrument = instrument;
  req.price = price;
  req.qty = qty;
  req.type = static_cast<std::uint8_t>(request_type::add);
  req.side = static_cast<std::uint8_t>(book_side);
  req.tif = static_cast<std::uint8_t>(tif);
  return req;
}
request make_cancel(uint32_t owner, uint64_t raw_handle, uint32_t instrument, uint32_t price,
                    side book_side) {
  request req{};
  req.owner = owner;
  req.handle = raw_handle;
  req.instrument = instrument;
  req.price = price;
  req.side = static_cast<std::uint8_t>(book_side);
  req.type = static_cast<std::uint8_t>(request_type::cancel);
  return req;
}

// ---- venue layout -----------------------------------------------------------
// 0..399 cold background: buys rest at [0,60], sells at [70,99] (never cross).
// 400..439 victim singletons (B2). 440..494 attacker merge structures (B2).
// 495 attacker self-sweep. 496 baseline many-owner sweep. 497 free-list victim
// adds (B3). 498 spread free-list fodder. 499 clustered free-list fodder.
// 300 is the B4 "rival" book (inside the background range).
constexpr uint32_t kInstrumentCount = 500;
constexpr uint32_t kBackgroundInstruments = 400;
constexpr uint32_t kVictimSingletonBase = 400;
constexpr uint32_t kMergeStructBase = 440;
constexpr uint32_t kMergeStructInstruments = 55;
constexpr uint32_t kSweepInstrument = 495;
constexpr uint32_t kBaselineSweepInstrument = 496;
constexpr uint32_t kFreeListVictimInstrument = 497;
constexpr uint32_t kSpreadFodderInstrument = 498;
constexpr uint32_t kClusterFodderInstrument = 499;
constexpr uint32_t kRivalBook = 300;

constexpr uint32_t kAttackerLoginA = 11;
constexpr uint32_t kAttackerLoginB = 12;
constexpr uint32_t kAttackerLoginC = 13;
constexpr uint32_t kVictimLogin = 21;
constexpr uint32_t kBackgroundOwnerBase = 1000;
constexpr std::uint32_t kMaxQty = 4095;  // round-3 limit, no wide nodes

// ---- a cold-cell generator (distinct background levels) ---------------------
struct cold_cell {
  uint32_t instrument;
  side book_side;
  uint32_t price;
};
struct cold_cells {
  std::vector<cold_cell> cells;
  std::size_t cursor = 0;
  std::mt19937_64* rng = nullptr;
  void build(std::mt19937_64& source) {
    rng = &source;
    for (uint32_t instrument = 0; instrument < kBackgroundInstruments; ++instrument) {
      for (uint32_t price = 0; price <= 60; ++price) cells.push_back({instrument, side::buy, price});
      for (uint32_t price = 70; price <= 99; ++price) cells.push_back({instrument, side::sell, price});
    }
    std::shuffle(cells.begin(), cells.end(), source);
  }
  cold_cell next() {
    if (cursor >= cells.size()) {
      std::shuffle(cells.begin(), cells.end(), *rng);
      cursor = 0;
    }
    return cells[cursor++];
  }
};

// ---- engine harness ---------------------------------------------------------

template <class Engine>
struct harness {
  Engine engine;
  volatile uint64_t fill_sink = 0;
  explicit harness(uint32_t instruments)
      : engine(instruments, lob::huge_page_resource()) {}

  lob::handle rest(uint32_t owner, uint32_t instrument, side book_side, uint32_t price,
                   uint32_t qty) {
    auto result = engine.add(instrument, book_side, price, qty, owner,
                             [](uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {});
    return result.resting;
  }
  bool drop(lob::handle order_handle) { return engine.cancel(order_handle); }

  struct outcome {
    uint64_t ticks;
    uint64_t fills;
    lob::result last;
  };
  // Untimed: run a block, optionally capturing per-index results.
  outcome run_block(std::span<request> block, std::vector<lob::result>* results = nullptr) {
    uint64_t fills = 0;
    lob::result last{};
    engine.process(
        block,
        [this, &fills](uint32_t, uint32_t owner, uint32_t qty, uint32_t, uint32_t) {
          ++fills;
          fill_sink += static_cast<uint64_t>(owner) * qty;
        },
        [this, results, &last](std::size_t index, const lob::result& result) {
          last = result;
          if (results && index < results->size()) (*results)[index] = result;
        });
    return {0, fills, last};
  }
  // Timed: a block as the matcher would process it.
  outcome time_block(std::span<request> block) {
    uint64_t fills = 0;
    lob::result last{};
    const uint64_t start = read_tsc_serialised();
    engine.process(
        block,
        [this, &fills](uint32_t, uint32_t owner, uint32_t qty, uint32_t, uint32_t) {
          ++fills;
          fill_sink += static_cast<uint64_t>(owner) * qty;
        },
        [&last](std::size_t, const lob::result& result) { last = result; });
    const uint64_t end = read_tsc_serialised();
    return {end - start, fills, last};
  }
  outcome time_one(request req) { return time_block(std::span<request>(&req, 1)); }
};

template <class Engine>
void populate_background(harness<Engine>& state, std::mt19937_64& rng, uint64_t order_count,
                         std::vector<lob::handle>& spread_fodder, std::size_t spread_target) {
  std::uniform_int_distribution<uint32_t> instrument_pick(0, kBackgroundInstruments - 1);
  std::uniform_int_distribution<uint32_t> side_pick(0, 1);
  std::uniform_int_distribution<uint32_t> buy_price(0, 60);
  std::uniform_int_distribution<uint32_t> sell_price(70, 99);
  std::uniform_int_distribution<uint32_t> qty_pick(1, kMaxQty);
  std::uniform_int_distribution<uint32_t> owner_pick(0, 499);
  // Rest spread fodder at regular intervals so its tickets span the table.
  const uint64_t spread_every = spread_target ? std::max<uint64_t>(1, order_count / spread_target) : ~0ULL;
  for (uint64_t index = 0; index < order_count; ++index) {
    if (spread_fodder.size() < spread_target && index % spread_every == 0)
      spread_fodder.push_back(
          state.rest(kAttackerLoginA, kSpreadFodderInstrument, side::buy, 5, 1));
    const side book_side = side_pick(rng) ? side::sell : side::buy;
    const uint32_t price = book_side == side::sell ? sell_price(rng) : buy_price(rng);
    state.rest(kBackgroundOwnerBase + owner_pick(rng), instrument_pick(rng), book_side, price,
               qty_pick(rng));
  }
  while (spread_fodder.size() < spread_target)
    spread_fodder.push_back(state.rest(kAttackerLoginA, kSpreadFodderInstrument, side::buy, 5, 1));
}

// ---- result records ---------------------------------------------------------

struct experiment_result {
  std::string name;
  std::string engine;
  sample_set case_samples;
  sample_set control_samples;
  std::string note;
};
void write_rows(std::FILE* csv, const experiment_result& result) {
  for (double value : result.case_samples.nanoseconds)
    std::fprintf(csv, "%s,%s,case,%.1f\n", result.engine.c_str(), result.name.c_str(), value);
  for (double value : result.control_samples.nanoseconds)
    std::fprintf(csv, "%s,%s,control,%.1f\n", result.engine.c_str(), result.name.c_str(), value);
}
void print_summary(const experiment_result& result) {
  const auto& first = result.case_samples;
  const auto& second = result.control_samples;
  std::printf(
      "\n[%s / %s] %s\n"
      "  case    n=%zu mean=%.1f median=%.1f p99=%.1f max=%.1f sd=%.1f ns\n"
      "  control n=%zu mean=%.1f median=%.1f p99=%.1f max=%.1f sd=%.1f ns\n"
      "  delta mean=%.2f  delta median=%.2f ns\n"
      "  probes to distinguish means: no-jitter=%.1f  +100ns=%.1f  +1us=%.1f\n",
      result.engine.c_str(), result.name.c_str(), result.note.c_str(), first.count(), first.mean(),
      first.median(), first.p99(), first.maximum(), first.stddev(), second.count(), second.mean(),
      second.median(), second.p99(), second.maximum(), second.stddev(),
      first.mean() - second.mean(), first.median() - second.median(),
      probes_needed(first, second, 0.0), probes_needed(first, second, 100.0),
      probes_needed(first, second, 1000.0));
}

// =============================================================================
// A/A CHECK -- control vs identical control. CONFIRM harness sound: delta ~ 0.
// KILL / distrust all: the two identical streams separate.
// =============================================================================
template <class Engine>
experiment_result run_aa(harness<Engine>& state, cold_cells& cells, std::mt19937_64& rng,
                         std::size_t trials, double ns_per_tick, const char* engine_name) {
  experiment_result out{"A/A check", engine_name, {}, {}, "must show ~0 delta or the harness is biased"};
  out.case_samples.reserve(trials);
  out.control_samples.reserve(trials);
  for (std::size_t trial = 0; trial < trials; ++trial) {
    const bool case_first = (rng() & 1U) != 0;
    auto probe = [&] {
      const cold_cell cell = cells.next();
      auto result = state.time_one(make_add(kAttackerLoginA, cell.instrument, cell.book_side,
                                            cell.price, 1));
      auto handle = result.last.resting;
      if (result.last.rejected) fail("A/A probe rejected");
      state.drop(handle);  // untimed reset
      return static_cast<double>(result.ticks) * ns_per_tick;
    };
    if (case_first) { out.case_samples.add(probe()); out.control_samples.add(probe()); }
    else { out.control_samples.add(probe()); out.case_samples.add(probe()); }
  }
  return out;
}

// =============================================================================
// A1 -- LEARN: process() PREFETCH warming by a no-trace event.
// event_kind: missed_ioc (no public trace) or public_add (positive control).
// A warming block of kBlockLen requests carries the event at kEventIndex, far
// enough from both ends that the look-ahead fires for it (needs index in
// [lookahead_table, blockLen-lookahead_node-1]); padding is far-instrument
// missed IOCs. Then `distance` harmless requests (far cold cells) age the line.
// Then the attacker's RESTING add at the event's (instrument, level) is timed
// and cancelled untimed. Case aims the event at the probe's cell; control aims
// it at a different cold cell (probe cell stays cold). Fresh cold cells each
// arm each trial, so no arm warms the other.
// CONFIRM a leak: case faster than control, delta >> rdtsc step, probes small
//   enough to fit the few the throttle allows inside the line's lifetime.
// KILL: delta ~ 0. The positive control MUST show a delta; if it does not, the
//   method cannot see cache warmth and the null is worthless.
// =============================================================================
enum class event_kind { missed_ioc, public_add };

template <class Engine>
experiment_result run_a1(harness<Engine>& state, cold_cells& cells, std::mt19937_64& rng,
                         std::size_t trials, std::size_t distance, event_kind kind,
                         double ns_per_tick, const char* engine_name) {
  constexpr std::size_t kBlockLen = 16;
  constexpr std::size_t kEventIndex = 8;  // >= lookahead_table(8), <= 16-4-1
  char name[96];
  std::snprintf(name, sizeof name, "A1 %s warming, distance=%zu",
                kind == event_kind::missed_ioc ? "missed-IOC" : "PUBLIC-ADD(+ctrl)", distance);
  experiment_result out{name, engine_name, {}, {}, {}};
  out.case_samples.reserve(trials);
  out.control_samples.reserve(trials);

  // Fixed far padding cells (their warmth is irrelevant; they only lengthen
  // the block so the look-ahead fires for the event at kEventIndex).
  std::vector<cold_cell> padding;
  for (std::size_t i = 0; i < kBlockLen; ++i) padding.push_back(cells.next());

  auto build_block = [&](const cold_cell& event_cell, std::vector<request>& block) {
    block.clear();
    for (std::size_t i = 0; i < kBlockLen; ++i)
      block.push_back(make_add(kVictimLogin, padding[i].instrument, padding[i].book_side,
                               padding[i].book_side == side::buy ? 0 : 99, 1,
                               time_in_force::immediate_or_cancel));  // far, misses
    if (kind == event_kind::missed_ioc)
      block[kEventIndex] = make_add(kVictimLogin, event_cell.instrument, event_cell.book_side,
                                    event_cell.price, 1, time_in_force::immediate_or_cancel);
    else
      block[kEventIndex] = make_add(kVictimLogin, event_cell.instrument, event_cell.book_side,
                                    event_cell.price, 1, time_in_force::rest);
  };

  std::vector<request> block;
  std::vector<lob::result> results(kBlockLen);
  auto age = [&] {
    // Ordinary traffic: rest one lot at a random level, then cancel it. Each
    // pair is two requests and really reads and writes that level's lines.
    for (std::size_t pair_index = 0; pair_index < distance / 2; ++pair_index) {
      const cold_cell far = cells.next();
      state.drop(state.rest(kVictimLogin, far.instrument, far.book_side, far.price, 1));
    }
  };
  auto one_arm = [&](const cold_cell& event_cell, const cold_cell& probe_cell, sample_set& into) {
    build_block(event_cell, block);
    auto event_outcome = state.run_block(std::span<request>(block.data(), block.size()), &results);
    // Correctness: the missed IOC must have filled nothing; a public add must rest.
    if (kind == event_kind::missed_ioc && event_outcome.fills != 0) fail("A1 event IOC traded");
    lob::handle event_handle{};
    if (kind == event_kind::public_add) {
      if (results[kEventIndex].rejected || results[kEventIndex].resting.value() == 0)
        fail("A1 public-add event did not rest");
      event_handle = results[kEventIndex].resting;
    }
    if (distance) age();
    auto probe = state.time_one(
        make_add(kAttackerLoginA, probe_cell.instrument, probe_cell.book_side, probe_cell.price, 1));
    if (probe.last.rejected || probe.last.resting.value() == 0) fail("A1 probe did not rest");
    into.add(static_cast<double>(probe.ticks) * ns_per_tick);
    state.drop(probe.last.resting);                 // untimed reset
    if (kind == event_kind::public_add) state.drop(event_handle);
  };

  for (std::size_t trial = 0; trial < trials; ++trial) {
    const bool case_first = (rng() & 1U) != 0;
    const cold_cell case_target = cells.next();
    const cold_cell control_event = cells.next();
    const cold_cell control_probe = cells.next();
    auto do_case = [&] { one_arm(case_target, case_target, out.case_samples); };
    auto do_control = [&] { one_arm(control_event, control_probe, out.control_samples); };
    if (case_first) { do_case(); do_control(); } else { do_control(); do_case(); }
  }
  out.note = kind == event_kind::missed_ioc
                 ? "no-trace IOC warms level+tail-node+id-row via look-ahead; probe reads them"
                 : "POSITIVE CONTROL: a public add must show a delta, else the method is blind";
  return out;
}

// =============================================================================
// B2 -- HARM (and A2 learn twin): deferred-merge tax. Arm all 8 ring slots with
// foldable nodes (poc2 [4] construction), then time the victim's next 8 cancels,
// each of which drains one armed slot and performs a fold (cold neighbour read,
// up to 8 order moves + 8 ticket rewrites). Control: 8 victim cancels with the
// ring drained. rt16 only (classic has no deferred merge). Correctness proof of
// the fold is a SEPARATE collect_stats run (verify_b2_folds).
// CONFIRM harm: victim cancel mean/p99/max higher under arming. KILL: no diff.
// cold/warm = whether the neighbour nodes were evicted before the victim cancels.
// =============================================================================
struct merge_block {
  std::vector<lob::handle> trigger_handles;  // 8, each cancel arms a foldable node
};

// Build one armed-foldable structure at (instrument, price): node1=16, node2=16,
// cancel node1 down to 8 and node2 down to 8; the last node2 cancel arms node2,
// foldable into node1 (8+8=16). Returns the handle whose LATER cancel arms it.
template <class Engine>
lob::handle build_foldable(harness<Engine>& state, uint32_t instrument, uint32_t price) {
  std::vector<lob::handle> node1, node2;
  for (int i = 0; i < 16; ++i) node1.push_back(state.rest(kAttackerLoginA, instrument, side::sell, price, 1));
  for (int i = 0; i < 16; ++i) node2.push_back(state.rest(kAttackerLoginA, instrument, side::sell, price, 1));
  for (int i = 0; i < 8; ++i) state.drop(node1[static_cast<std::size_t>(i)]);  // node1 -> 8 (arms, fails later: harmless)
  for (int i = 0; i < 7; ++i) state.drop(node2[static_cast<std::size_t>(16 - 1 - i)]);  // node2 16 -> 9
  return node2[8];  // cancelling this makes node2 count 8 -> arms foldable
}

template <class Engine>
void run_b2(harness<Engine>& state, std::mt19937_64& rng, std::size_t blocks, bool evict_neighbour,
            double ns_per_tick, const char* engine_name, std::vector<experiment_result>& out_list) {
  experiment_result out{evict_neighbour ? "B2 merge tax (cold neighbour)" : "B2 merge tax (warm neighbour)",
                        engine_name, {}, {}, {}};
  uint32_t struct_cursor = 0;
  uint32_t victim_price = 70;
  uint32_t victim_instrument = kVictimSingletonBase;
  uint64_t attacker_messages = 0;
  auto fresh_struct_level = [&](uint32_t& instrument, uint32_t& price) {
    instrument = kMergeStructBase + (struct_cursor % kMergeStructInstruments);
    price = 70 + (struct_cursor / kMergeStructInstruments) % 50;
    ++struct_cursor;
  };
  auto fresh_victim_singleton = [&]() {
    // Distinct cell per singleton so its cancel never itself arms a merge.
    auto handle = state.rest(kVictimLogin, victim_instrument, side::sell, victim_price, 1);
    if (++victim_price >= 128) { victim_price = 70; ++victim_instrument; }  // one order per cell
    return handle;
  };
  auto drain_ring = [&] {  // 8 harmless scratch cancels to empty the ring
    for (int i = 0; i < 8; ++i) {
      uint32_t instrument, price;
      fresh_struct_level(instrument, price);
      state.drop(state.rest(kAttackerLoginA, instrument, side::buy, 5, 1));
    }
  };
  for (std::size_t block = 0; block < blocks; ++block) {
    const bool case_first = (rng() & 1U) != 0;
    auto do_case = [&] {
      drain_ring();
      std::vector<lob::handle> triggers;
      for (int s = 0; s < 8; ++s) {
        uint32_t instrument, price;
        fresh_struct_level(instrument, price);
        triggers.push_back(build_foldable(state, instrument, price));
        attacker_messages += 39;  // 32 adds + 7 cancels in build
      }
      for (auto trigger : triggers) { state.drop(trigger); ++attacker_messages; }  // arm 8 slots
      if (evict_neighbour) flush_caches();
      for (int s = 0; s < 8; ++s) {
        auto victim = fresh_victim_singleton();
        auto result = state.time_one(make_cancel(kVictimLogin, victim.value(),
                                                 kVictimSingletonBase, 70, side::sell));
        if (result.last.stale) fail("B2 case victim cancel went stale");
        out.case_samples.add(static_cast<double>(result.ticks) * ns_per_tick);
      }
    };
    auto do_control = [&] {
      drain_ring();
      if (evict_neighbour) flush_caches();
      for (int s = 0; s < 8; ++s) {
        auto victim = fresh_victim_singleton();
        auto result = state.time_one(make_cancel(kVictimLogin, victim.value(),
                                                 kVictimSingletonBase, 70, side::sell));
        if (result.last.stale) fail("B2 control victim cancel went stale");
        out.control_samples.add(static_cast<double>(result.ticks) * ns_per_tick);
      }
    };
    if (case_first) { do_case(); do_control(); } else { do_control(); do_case(); }
  }
  char note[160];
  std::snprintf(note, sizeof note, "~39 attacker msgs per armed slot; %llu total; sustaining is throttle-bound",
                static_cast<unsigned long long>(attacker_messages));
  out.note = note;
  out_list.push_back(std::move(out));
}

  struct stats_policy : lob::rt16_default_policy {
    static constexpr bool collect_stats = true;
  };

// Correctness proof that folds fire in the case arm and not the control arm,
// using a collect_stats rt16 engine (separate, untimed). Exits on violation.
void verify_b2_folds() {
  harness<lob::rt16_engine<stats_policy>> state(kInstrumentCount);
  std::mt19937_64 rng(999);
  std::vector<lob::handle> dummy;
  populate_background(state, rng, 50000, dummy, 0);
  uint32_t struct_cursor = 0;
  auto fresh_level = [&](uint32_t& instrument, uint32_t& price) {
    instrument = kMergeStructBase + (struct_cursor % kMergeStructInstruments);
    price = 70 + (struct_cursor / kMergeStructInstruments) % 50;
    ++struct_cursor;
  };
  auto drain = [&] {
    for (int i = 0; i < 8; ++i) { uint32_t in, pr; fresh_level(in, pr); state.drop(state.rest(kAttackerLoginA, in, side::buy, 5, 1)); }
  };
  auto victim = [&](uint32_t k) {
    return state.rest(kVictimLogin, kVictimSingletonBase + k % 20, side::sell, 70 + k / 20 % 50, 1);
  };
  // Case: arm 8, then 8 victim cancels.
  drain();
  std::vector<lob::handle> triggers;
  for (int s = 0; s < 8; ++s) { uint32_t in, pr; fresh_level(in, pr); triggers.push_back(build_foldable(state, in, pr)); }
  for (auto t : triggers) state.drop(t);
  const uint64_t moved_before = state.engine.stats().orders_moved_in_folds;
  for (uint32_t k = 0; k < 8; ++k) state.engine.cancel(victim(k));
  const uint64_t moved_case = state.engine.stats().orders_moved_in_folds - moved_before;
  // Control: drain, then 8 victim cancels (no arming).
  drain();
  const uint64_t moved_before2 = state.engine.stats().orders_moved_in_folds;
  for (uint32_t k = 8; k < 16; ++k) state.engine.cancel(victim(k));
  const uint64_t moved_control = state.engine.stats().orders_moved_in_folds - moved_before2;
  std::printf("[verify B2] orders moved in folds: case=%llu control=%llu\n",
              static_cast<unsigned long long>(moved_case),
              static_cast<unsigned long long>(moved_control));
  if (moved_case == 0) fail("B2 case arm performed no folds (mechanism did not fire)");
  if (moved_control != 0) fail("B2 control arm performed folds (control is contaminated)");
}

// =============================================================================
// B3 -- HARM: free-list scatter. Fodder rested THROUGH population (spread) has
// tickets spanning the 32 MB table; a clustered burst has contiguous tickets.
// Seed the free list with one set, evict cache, then the victim does `depth`
// timed resting adds consuming that set (each a distinct ticket line). Compare
// the victim's add times when the consumed tickets are spread (cold, scattered)
// vs clustered (adjacent lines). depth = 10,000 (one login) and 30,000 (three).
// CONFIRM harm: scattered adds slower. KILL: no difference.
// =============================================================================
template <class Engine>
experiment_result run_b3(harness<Engine>& state, std::vector<lob::handle>& spread_fodder,
                         std::mt19937_64& rng, std::size_t depth, double ns_per_tick,
                         const char* engine_name) {
  char name[64];
  std::snprintf(name, sizeof name, "B3 free-list scatter, depth=%zu", depth);
  experiment_result out{name, engine_name, {}, {}, {}};
  if (depth > spread_fodder.size()) depth = spread_fodder.size();

  // Clustered fodder: a contiguous burst (contiguous tickets).
  std::vector<lob::handle> cluster_fodder;
  cluster_fodder.reserve(depth);
  for (std::size_t i = 0; i < depth; ++i)
    cluster_fodder.push_back(state.rest(kAttackerLoginB, kClusterFodderInstrument, side::buy, 5, 1));

  auto measure_pass = [&](std::vector<lob::handle>& fodder, sample_set& into) {
    for (std::size_t i = 0; i < depth; ++i) state.drop(fodder[i]);  // free list now holds these tickets
    flush_caches();
    std::vector<lob::handle> victim_orders;
    victim_orders.reserve(depth);
    for (std::size_t i = 0; i < depth; ++i) {
      auto result = state.time_one(
          make_add(kVictimLogin, kFreeListVictimInstrument, side::buy, 5 + static_cast<uint32_t>(i) % 50, 1));
      if (result.last.rejected || result.last.resting.value() == 0) fail("B3 victim add did not rest");
      into.add(static_cast<double>(result.ticks) * ns_per_tick);
      victim_orders.push_back(result.last.resting);
    }
    for (auto handle : victim_orders) state.drop(handle);  // restore fodder tickets for a repeat
  };
  const int passes = depth >= 30000 ? 1 : 2;  // keep within the time budget
  for (int pass = 0; pass < passes; ++pass) {
    if ((rng() & 1U) != 0) {
      measure_pass(spread_fodder, out.case_samples);
      measure_pass(cluster_fodder, out.control_samples);
    } else {
      measure_pass(cluster_fodder, out.control_samples);
      measure_pass(spread_fodder, out.case_samples);
    }
  }
  // Re-rest spread fodder for any later use (they were consumed/freed in balance).
  out.note = "spread tickets span the 32MB table; depth<=live-order limit; 3 logins for 30k";
  return out;
}

// =============================================================================
// B1 -- HARM: one aggressive message's processing time IS the wait every later
// request suffers. Max qty 4,095, so one message sweeps at most 4,095 one-lot
// orders. Sizes 100/1000/4095 are legal; 10000/30000 are shown ONLY as a
// "no quantity limit" comparison. Strongest legal single block = three 4,095
// sweeps (one per login) back to back. Warm (orders just rested) and cold
// (evicted) are both measured, interleaved. Baseline = a same-size many-owner
// sweep (a normal trade) so we see whether the attack is worse than normal.
// =============================================================================
template <class Engine>
void run_b1(harness<Engine>& state, std::mt19937_64& rng, double ns_per_tick,
            const char* engine_name, std::FILE* csv) {
  const uint32_t legal_sizes[] = {100, 1000, 4095};
  const uint32_t illegal_sizes[] = {10000, 30000};  // only with no quantity limit
  const uint32_t reps = 12;
  std::printf("\n[%s / B1] single-request stall = the wait of the request behind it\n", engine_name);
  std::printf("  size    self warm med/max      self cold med/max      baseline cold med/max   (legal<=4095)\n");

  auto one_sweep = [&](uint32_t size, uint32_t instrument, uint32_t owner_base, bool many_owners,
                       bool cold, sample_set& into) {
    std::vector<lob::handle> rested;
    rested.reserve(size);
    for (uint32_t i = 0; i < size; ++i) {
      const uint32_t owner = many_owners ? kBackgroundOwnerBase + (i % 500)
                                         : (i < 10000 ? kAttackerLoginA : i < 20000 ? kAttackerLoginB : kAttackerLoginC);
      rested.push_back(state.rest(owner, instrument, side::sell, 100, 1));
    }
    if (cold) flush_caches();
    auto result = state.time_one(make_add(owner_base, instrument, side::buy, 100, size,
                                          time_in_force::immediate_or_cancel));
    if (result.fills != size) fail("B1 sweep fill count wrong");
    into.add(static_cast<double>(result.ticks) * ns_per_tick);
    for (auto handle : rested) state.drop(handle);  // dead handles -> harmless
  };

  auto report = [&](uint32_t size, bool legal) {
    sample_set self_warm, self_cold, baseline_cold;
    for (uint32_t rep = 0; rep < reps; ++rep) {
      // Interleave warm/cold and self/baseline in random order.
      const uint32_t order = static_cast<uint32_t>(rng() % 3);
      if (order == 0) {
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, false, self_warm);
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, true, self_cold);
        one_sweep(size, kBaselineSweepInstrument, kVictimLogin, true, true, baseline_cold);
      } else if (order == 1) {
        one_sweep(size, kBaselineSweepInstrument, kVictimLogin, true, true, baseline_cold);
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, true, self_cold);
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, false, self_warm);
      } else {
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, true, self_cold);
        one_sweep(size, kSweepInstrument, kAttackerLoginA, false, false, self_warm);
        one_sweep(size, kBaselineSweepInstrument, kVictimLogin, true, true, baseline_cold);
      }
    }
    std::printf("  %5u%s %10.0f/%-9.0f  %10.0f/%-9.0f  %10.0f/%-9.0f\n", size, legal ? " " : "*",
                self_warm.median(), self_warm.maximum(), self_cold.median(), self_cold.maximum(),
                baseline_cold.median(), baseline_cold.maximum());
    for (double value : self_cold.nanoseconds)
      std::fprintf(csv, "%s,B1 self-sweep-cold %u,case,%.1f\n", engine_name, size, value);
    for (double value : baseline_cold.nanoseconds)
      std::fprintf(csv, "%s,B1 baseline-sweep-cold %u,control,%.1f\n", engine_name, size, value);
  };
  for (uint32_t size : legal_sizes) report(size, true);
  for (uint32_t size : illegal_sizes) report(size, false);

  // Strongest legal single block: three 4,095 sweeps, one per login, back to
  // back (12,285 fills before any gap). Measures the whole block's duration.
  sample_set three_login_block;
  for (uint32_t rep = 0; rep < reps; ++rep) {
    std::vector<lob::handle> rested;
    for (uint32_t login_index = 0; login_index < 3; ++login_index)
      for (uint32_t i = 0; i < 4095; ++i)
        rested.push_back(state.rest(login_index == 0 ? kAttackerLoginA : login_index == 1 ? kAttackerLoginB : kAttackerLoginC,
                                    kSweepInstrument, side::sell, 100, 1));
    flush_caches();
    request block[3] = {
        make_add(kAttackerLoginA, kSweepInstrument, side::buy, 100, 4095, time_in_force::immediate_or_cancel),
        make_add(kAttackerLoginB, kSweepInstrument, side::buy, 100, 4095, time_in_force::immediate_or_cancel),
        make_add(kAttackerLoginC, kSweepInstrument, side::buy, 100, 4095, time_in_force::immediate_or_cancel)};
    auto result = state.time_block(std::span<request>(block, 3));
    if (result.fills != 3 * 4095) fail("B1 three-login block fill count wrong");
    three_login_block.add(static_cast<double>(result.ticks) * ns_per_tick);
    for (auto handle : rested) state.drop(handle);
  }
  std::printf("  three-login legal block (3x4095 = 12285 fills, cold): median=%.0f max=%.0f ns\n",
              three_login_block.median(), three_login_block.maximum());
  std::printf("  (* = illegal under the 4,095 quantity limit, shown for comparison only)\n");
}

// =============================================================================
// B4 -- HARM: collateral cache eviction from a legal sweep. Warm the rival book
// (instrument 300), measure 100 ordinary requests on it after (case) a legal
// 4,095-fill sweep elsewhere vs (control) a harmless request.
// CONFIRM: the 100 post-sweep requests are slower (the sweep displaced the
// rival's lines). KILL: no difference.
// =============================================================================
template <class Engine>
experiment_result run_b4(harness<Engine>& state, std::mt19937_64& rng, std::size_t reps,
                         double ns_per_tick, const char* engine_name) {
  experiment_result out{"B4 sweep collateral cache eviction", engine_name, {}, {},
                        "100 ordinary requests on a warm rival book, after a legal 4095 sweep vs harmless"};
  // Pre-rest the rival book's sweep fodder once (so the sweep has something to eat).
  for (uint32_t rep = 0; rep < reps; ++rep) {
    const bool case_first = (rng() & 1U) != 0;
    auto warm_rival = [&] {  // touch the rival book's levels so they are warm
      for (uint32_t price = 0; price <= 60; price += 3) {
        auto handle = state.rest(kVictimLogin, kRivalBook, side::buy, price, 1);
        state.drop(handle);
      }
    };
    auto measure_rival_100 = [&](sample_set& into) {
      for (uint32_t i = 0; i < 100; ++i) {
        auto result = state.time_one(make_add(kVictimLogin, kRivalBook, side::buy, i % 61, 1));
        if (result.last.rejected) fail("B4 rival probe rejected");
        state.drop(result.last.resting);
        into.add(static_cast<double>(result.ticks) * ns_per_tick);
      }
    };
    auto do_case = [&] {
      warm_rival();
      std::vector<lob::handle> fodder;
      for (uint32_t i = 0; i < 4095; ++i) fodder.push_back(state.rest(kAttackerLoginA, kSweepInstrument, side::sell, 100, 1));
      auto sweep = state.time_one(make_add(kAttackerLoginA, kSweepInstrument, side::buy, 100, 4095,
                                          time_in_force::immediate_or_cancel));
      if (sweep.fills != 4095) fail("B4 sweep fill count wrong");
      measure_rival_100(out.case_samples);
      for (auto handle : fodder) state.drop(handle);
    };
    auto do_control = [&] {
      warm_rival();
      auto harmless = state.time_one(make_add(kAttackerLoginA, kSweepInstrument, side::buy, 0, 1,
                                             time_in_force::immediate_or_cancel));
      (void)harmless;
      measure_rival_100(out.control_samples);
    };
    if (case_first) { do_case(); do_control(); } else { do_control(); do_case(); }
  }
  return out;
}

// -----------------------------------------------------------------------------

template <class Engine>
void run_engine(const char* engine_name, bool is_rt16, uint64_t background_orders,
                std::size_t trials, std::size_t a1_distance_trials, std::size_t merge_blocks,
                uint64_t seed, const std::vector<std::string>& which, std::FILE* csv) {
  std::mt19937_64 rng(seed);
  auto state = std::make_unique<harness<Engine>>(kInstrumentCount);
  std::vector<lob::handle> spread_fodder;
  std::printf("[%s] populating %llu background orders + spread fodder...\n", engine_name,
              static_cast<unsigned long long>(background_orders));
  populate_background(*state, rng, background_orders, spread_fodder, 30000);
  if (state->engine.free_nodes() == 0) fail("pool exhausted during population; lower orders=");
  std::printf("[%s] populated; free_nodes=%zu resting_lots=%llu\n", engine_name,
              state->engine.free_nodes(),
              static_cast<unsigned long long>(state->engine.resting_lots()));

  cold_cells cells;
  cells.build(rng);
  const double ns_per_tick = calibrate_ns_per_tick();
  auto wants = [&](const char* name) {
    return which.empty() || std::find(which.begin(), which.end(), name) != which.end();
  };

  std::vector<experiment_result> results;
  if (wants("aa")) results.push_back(run_aa(*state, cells, rng, trials, ns_per_tick, engine_name));
  if (wants("a1")) {
    // Positive control first; then the real no-trace test at increasing distance.
    results.push_back(run_a1(*state, cells, rng, trials, 0, event_kind::public_add, ns_per_tick, engine_name));
    results.push_back(run_a1(*state, cells, rng, trials, 0, event_kind::missed_ioc, ns_per_tick, engine_name));
    for (std::size_t distance : {std::size_t{64}, std::size_t{1000}, std::size_t{10000}, std::size_t{30000}})
      results.push_back(run_a1(*state, cells, rng, a1_distance_trials, distance, event_kind::missed_ioc,
                               ns_per_tick, engine_name));
  }
  if (wants("b2")) {
    if (is_rt16) {
      run_b2(*state, rng, merge_blocks, false, ns_per_tick, engine_name, results);
      run_b2(*state, rng, merge_blocks, true, ns_per_tick, engine_name, results);
    } else {
      std::printf("[%s] B2 skipped: classic has no deferred merge\n", engine_name);
    }
  }
  if (wants("b3")) {
    results.push_back(run_b3(*state, spread_fodder, rng, 10000, ns_per_tick, engine_name));
    results.push_back(run_b3(*state, spread_fodder, rng, 30000, ns_per_tick, engine_name));
  }
  if (wants("b4")) results.push_back(run_b4(*state, rng, 20, ns_per_tick, engine_name));
  for (const auto& result : results) { print_summary(result); write_rows(csv, result); }
  if (wants("b1")) run_b1(*state, rng, ns_per_tick, engine_name, csv);
}

}  // namespace

int main(int argc, char** argv) {
  uint64_t seed = 1;
  uint64_t background_orders = 3'000'000;
  std::size_t trials = 2000;
  std::size_t a1_distance_trials = 400;
  std::size_t merge_blocks = 60;
  std::string csv_path = "timing_attacks.csv";
  std::vector<std::string> which;
  bool run_rt16 = true, run_classic = true;
  for (int argi = 1; argi < argc; ++argi) {
    std::string arg = argv[argi];
    auto eq = arg.find('=');
    if (eq == std::string::npos) continue;
    std::string key = arg.substr(0, eq), value = arg.substr(eq + 1);
    if (key == "seed") seed = std::stoull(value);
    else if (key == "orders") background_orders = std::stoull(value);
    else if (key == "trials") trials = std::stoull(value);
    else if (key == "a1_distance_trials") a1_distance_trials = std::stoull(value);
    else if (key == "merge_blocks") merge_blocks = std::stoull(value);
    else if (key == "csv") csv_path = value;
    else if (key == "engine") { run_rt16 = value.find("rt16") != std::string::npos; run_classic = value.find("classic") != std::string::npos; }
    else if (key == "only") {
      std::size_t start = 0;
      while (start < value.size()) {
        std::size_t comma = value.find(',', start);
        if (comma == std::string::npos) comma = value.size();
        which.push_back(value.substr(start, comma - start));
        start = comma + 1;
      }
    }
  }
  g_evict_buffer.assign(std::size_t{64} << 20, 1);  // 64 MiB, > L3

  std::FILE* csv = std::fopen(csv_path.c_str(), "w");
  if (!csv) { std::perror("fopen"); return 1; }
  std::fprintf(csv, "engine,experiment,arm,ns\n");
  std::printf("timing_attacks v2: seed=%llu orders=%llu trials=%zu distance_trials=%zu merge_blocks=%zu\n",
              static_cast<unsigned long long>(seed), static_cast<unsigned long long>(background_orders),
              trials, a1_distance_trials, merge_blocks);

  if ((which.empty() || std::find(which.begin(), which.end(), "b2") != which.end()) && run_rt16)
    verify_b2_folds();  // correctness gate before any B2 timing

  if (run_rt16)
    run_engine<lob::rt16_engine<>>("rt16", true, background_orders, trials, a1_distance_trials,
                                   merge_blocks, seed, which, csv);
  if (run_classic)
    run_engine<lob::classic_engine<>>("classic", false, background_orders, trials, a1_distance_trials,
                                      merge_blocks, seed, which, csv);
  std::fclose(csv);
  std::printf("\nCSV written to %s\n", csv_path.c_str());
  return 0;
}
