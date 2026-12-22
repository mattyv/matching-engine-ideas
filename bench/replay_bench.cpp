// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// replay_bench -- real CME E-mini S&P order flow played through rt_engine and
// classic_engine at a chosen speed and a chosen part of the day.
//
//   build/replay_bench PREFIX [variants=rt16blk,classicblk,noopblk]   (rt32blk too, by name)
//       [from=HH:MM:SS] [to=HH:MM:SS] [speed=F|max] [max_gap=DURATION]
//       [csv=FILE] [hist=1] [blk=64] [tolerance=0.01] [keep=N] [show=N]
//
// Defaults: variants all three, from=00:00:00 to=24:00:00 (the whole day),
// speed=max (back to back), no max_gap, blk=64, tolerance=0.01, keep=8, show=0.
//   tolerance=F  how large a share of aggressors may disagree with the venue's
//                fills before the run is called a MISMATCH (see Correctness).
//   keep=N       print the first N one-line differences the oracle found.
//   show=N       for the first N mismatched aggressors, also print the full
//                fill lists (engine's and venue's) side by side.
//
// PREFIX names the files scripts/es_to_requests.py wrote: PREFIX.req (the
// requests and the venue's timestamps), PREFIX.fills (the fills the venue
// reported for each aggressor) and PREFIX.meta.json. Their layout is described
// at the top of that script.
//
// What is timed. The window from..to (UTC, of the file's day; defaults: the
// whole day). Everything before `from` is applied untimed first, to build the
// book. Requests inside the window arrive at their venue times:
//   speed=1     real time (the venue's gaps as they were),
//   speed=F     F times faster (gaps divided by F), e.g. speed=10,
//   speed=max   back to back; the report is then throughput and the per-message
//               service time, not latency (there is no arrival to measure from).
//   max_gap=D   any gap between two venue timestamps longer than D (e.g. 1ms,
//               100us, 500ns, 2s) is cut to D before the speed divisor, so a
//               quiet stretch does not eat wall time while bursts keep their
//               true shape. Default: off.
// The wall-clock length of the window is printed before it starts and written
// to the csv. Messages with the same venue timestamp arrive together.
//
// How latency is measured: as lob_bench's load mode does. Single thread, open
// loop. Each request has a scheduled arrival tick; the harness waits for it
// (or runs at once if already behind) and hands process() every request that
// has arrived, up to blk. The latency is completion (rdtsc, taken as the
// request's result is delivered) minus the scheduled arrival, so waiting behind
// a slow message counts: no coordinated omission.
//
// How the handles are kept off the timed path. cancel and amend need the
// handle add() returned. The harness first runs the whole day through the
// engine untimed, request by request, and records every add's handle (engines
// are deterministic). The timed pass then has the handles written into its
// requests, and checks that it returns the same ones (and the same fills, by a
// checksum of the fill stream). Owner = the order's replay index, so fills
// say which venue order they hit.
//
// Correctness. In that untimed pass, each aggressor's fills (resting replay
// index and quantity, in order) are compared with the fills the venue
// reported. Prints counts and the first differences. The venue's data holds
// things the engines cannot reproduce (hidden iceberg quantity, priority rules
// of the venue we do not model), so a small share of aggressors always differs.
// The verdict is therefore: OK when no request was rejected, the timed pass
// equals the untimed one, and (aggressors that differ + requests that traded
// when the venue showed no trade) / aggressors checked is at most tolerance=
// (default 1%); the rate is printed. Otherwise MISMATCH and exit code 1. With
// two engine variants, both must also produce the identical whole-day fill
// stream ("engines AGREE"). Aggressors whose fills hit an order the converter
// does not hold (dropped by the price ladder or unknown) are "tainted":
// counted and not compared. At the end of the day the engine's level totals are
// compared with the converter's (counted, not part of the verdict).
//
// Needs AVX-512 and BMI2 (the engines use them).
#define LOB_NO_MAIN
#include "lob_bench.cpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>
#include <optional>
#include <string_view>

namespace {

// ------------------------------------------------------------------ files
// This section is the only code that knows the .req and .fills file layouts.

constexpr u32 no_aggressor = 0xFFFFFFFFu;
constexpr u64 flagged_result_bit = u64{1} << 63;  // stale or rejected

// Encode a result for comparison with the reference stream.
static u64 result_word(const lob::result& result) {
  return result.resting.value() | ((result.stale || result.rejected) ? flagged_result_bit : 0);
}

struct replay_record {
  lob::request request;
  u64 ts_event;
};
static_assert(sizeof(replay_record) == 40);

struct end_level {
  u64 side, price, total;
};

struct meta_file {
  u64 requests = 0, replay_indices = 0, midnight_ns = 0, first_non_snapshot = 0,
      max_live_orders = 0, levels = 0, aggressors = 0;
  std::map<std::string, u64> counters;
  std::vector<end_level> end_levels;
};

// The meta file is written by Python's json.dump(indent=1). It is read here with
// plain string searches: the first number after "key": (top-level keys come
// before the counters block, and the counters repeat no top-level name that is
// asked for first).
std::optional<u64> number_after(const std::string& text, const std::string& key,
                                size_t from = 0) {
  size_t position = text.find("\"" + key + "\":", from);
  if (position == std::string::npos) return std::nullopt;
  position += key.size() + 3;
  return (u64)strtoull(text.c_str() + position, nullptr, 10);
}

// Read the unsigned numbers following a metadata field through the end of the file.
std::vector<u64> numbers_after(const std::string& text, const std::string& key) {
  const std::string field = "\"" + key + "\":";
  const size_t start = text.find(field);
  if (start == std::string::npos) return {};
  const char* cursor = text.c_str() + start + field.size();
  std::vector<u64> numbers;
  while (*cursor) {
    if (*cursor >= '0' && *cursor <= '9') {
      char* end = nullptr;
      numbers.push_back(strtoull(cursor, &end, 10));
      cursor = end;
    } else {
      ++cursor;
    }
  }
  return numbers;
}

meta_file read_meta(const std::string& path) {
  std::ifstream stream(path);
  if (!stream) {
    fprintf(stderr, "cannot open %s\n", path.c_str());
    exit(1);
  }
  std::string text((std::istreambuf_iterator<char>(stream)),
                   std::istreambuf_iterator<char>());
  meta_file meta;
  meta.requests = number_after(text, "requests").value();
  meta.replay_indices = number_after(text, "replay_indices").value();
  meta.midnight_ns = number_after(text, "midnight_utc_ns").value();
  meta.first_non_snapshot = number_after(text, "first_non_snapshot_request").value();
  meta.max_live_orders = number_after(text, "max_live_orders").value();
  meta.levels = number_after(text, "levels_per_book").value();
  meta.aggressors = number_after(text, "aggressor_count").value();
  const size_t counters_at = text.find("\"counters\":");
  for (const char* name :
       {"adds_dropped_by_ladder", "implied_trades_skipped", "implied_fill_records",
        "aggressors_tainted", "aggressors_order_already_live", "fills_on_unknown_order",
        "fills_exceed_remaining", "modifies_of_fully_filled_order",
        "aggressor_self_fill_records", "cancels_unknown_order"}) {
    if (auto value = number_after(text, name, counters_at)) meta.counters[name] = *value;
  }
  const auto numbers = numbers_after(text, "end_levels");
  for (size_t index = 0; index + 2 < numbers.size(); index += 3)
    meta.end_levels.push_back({numbers[index], numbers[index + 1], numbers[index + 2]});
  return meta;
}

struct mapped_file {
  const unsigned char* bytes = nullptr;
  size_t size = 0;
};

mapped_file map_file(const std::string& path) {
  int descriptor = open(path.c_str(), O_RDONLY);
  if (descriptor < 0) {
    perror(path.c_str());
    exit(1);
  }
  struct stat info;
  fstat(descriptor, &info);
  void* mapping = mmap(nullptr, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, descriptor, 0);
  if (mapping == MAP_FAILED) {
    perror("mmap");
    exit(1);
  }
  madvise(mapping, (size_t)info.st_size, MADV_SEQUENTIAL);
  close(descriptor);
  return {(const unsigned char*)mapping, (size_t)info.st_size};
}

constexpr std::string_view request_magic = "ESREQ001";
constexpr std::string_view fills_magic = "ESFIL001";
constexpr size_t request_header_size = 32;
constexpr size_t fills_header_size = 16;
constexpr u32 fill_flag_tainted = 1;
constexpr size_t aggressor_header_words = 3;
constexpr size_t words_per_fill = 2;

struct request_file_view {
  size_t count;
  const replay_record* records;
};

struct fills_file_view {
  u64 aggressor_count;
  const u32* words;
};

// Validate a mapped request file and expose its record count and records.
std::optional<request_file_view> read_request_file(const mapped_file& file,
                                                    const std::string& prefix) {
  if (file.size < request_header_size ||
      memcmp(file.bytes, request_magic.data(), request_magic.size()) != 0) {
    fprintf(stderr, "%s.req is not an ESREQ001 file\n", prefix.c_str());
    return std::nullopt;
  }
  return request_file_view{*(const u64*)(file.bytes + request_magic.size()),
          (const replay_record*)(file.bytes + request_header_size)};
}

// Validate a mapped fills file and expose its aggressor count and word stream.
std::optional<fills_file_view> read_fills_file(const mapped_file& file,
                                               const std::string& prefix) {
  if (file.size < fills_header_size ||
      memcmp(file.bytes, fills_magic.data(), fills_magic.size()) != 0) {
    fprintf(stderr, "%s.fills is not an ESFIL001 file\n", prefix.c_str());
    return std::nullopt;
  }
  return fills_file_view{*(const u64*)(file.bytes + fills_magic.size()),
          (const u32*)(file.bytes + fills_header_size)};
}

// View the venue's ordered fills and whether they can be checked.
struct aggressor_entry {
  u32 position, pair_count, flags;
  const u32* pairs;

  bool tainted() const { return (flags & fill_flag_tainted) != 0; }
  u32 resting(size_t index) const { return pairs[words_per_fill * index]; }
  u32 qty(size_t index) const { return pairs[words_per_fill * index + 1]; }
};

// Read one aggressor entry at its offset in the fills word stream.
aggressor_entry entry_at(const u32* fills, size_t word) {
  return {fills[word], fills[word + 1], fills[word + 2],
          fills + word + aggressor_header_words};
}

// Give the span of one aggressor entry in words.
size_t words_of(const aggressor_entry& entry) {
  return aggressor_header_words + words_per_fill * entry.pair_count;
}

// ------------------------------------------------------------------ options

double parse_duration_ns(const std::string& text) {
  char* end = nullptr;
  const double value = strtod(text.c_str(), &end);
  const std::string unit = end;
  if (unit == "ns" || unit.empty()) return value;
  if (unit == "us") return value * 1e3;
  if (unit == "ms") return value * 1e6;
  if (unit == "s") return value * 1e9;
  fprintf(stderr, "bad duration '%s' (use ns, us, ms or s)\n", text.c_str());
  exit(1);
}

u64 parse_clock_seconds(const std::string& text) {
  unsigned hours = 0, minutes = 0, seconds = 0;
  if (sscanf(text.c_str(), "%u:%u:%u", &hours, &minutes, &seconds) != 3) {
    fprintf(stderr, "bad time '%s' (use HH:MM:SS)\n", text.c_str());
    exit(1);
  }
  return (u64)hours * 3600 + minutes * 60 + seconds;
}

// ------------------------------------------------------------------ engines

// The widest price ladder a file may use: every engine here has at least this
// many levels.
constexpr u32 file_levels = 4096;

struct rt16_replay_policy : lob::rt16_default_policy {
  // Staggered, not file_levels: see lob::staggered_levels. The file's prices are
  // below file_levels (fits_the_ladder), so the spare levels are never used.
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(file_levels);
  static constexpr std::size_t node_capacity = std::size_t{1} << 18;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
#ifdef LOB_RT16_NO_WIDE_ORDERS
  // -DLOB_RT16_NO_WIDE_ORDERS: wide nodes compiled out. ES orders are at most 1,000 lots.
  static constexpr bool allow_wide_orders = false;
#endif
};
// 32-bit running totals (8 orders to a node, no wide nodes): an experiment, run by
// name (variants=rt32blk), not in the default list. Twice the nodes, since each
// holds half as many orders.
struct rt32_replay_policy : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(file_levels, 32);
  static constexpr std::size_t node_capacity = std::size_t{1} << 19;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
};
struct classic_replay_policy : lob::classic_default_policy {
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(file_levels);
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
};
// Every policy for the file's ladder must have staggered level tables.
static_assert(lob::staggered_levels(rt16_replay_policy::levels_per_book) ==
              rt16_replay_policy::levels_per_book);
static_assert(lob::staggered_levels(rt32_replay_policy::levels_per_book, 32) ==
              rt32_replay_policy::levels_per_book);
static_assert(lob::staggered_levels(classic_replay_policy::levels_per_book) ==
              classic_replay_policy::levels_per_book);

// The harness floor: reads each request and keeps no book.
struct noop_engine {
  static constexpr bool is_noop = true;
  static const char* name() { return "noopblk"; }
  u64 sink = 0;
  explicit noop_engine(u32) {}
  template <class Block, class Fill, class Done>
  void process(Block&& block, Fill&&, Done&& done) {
    const lob::result empty{};
    size_t index = 0;
    for (const lob::request& request : block) {
      sink += (u64)request.qty + request.price + request.type + request.side;
      done(index++, empty);
    }
    keep(sink);
  }
};

// ------------------------------------------------------------------ the replay

// What the untimed pass learns about a day, one entry per request.
struct pass_result {
  std::vector<u64> handle_of;       // replay index -> engine handle value
  std::vector<u64> result_word;     // per request: resting handle | flag bit
  u64 window_fill_hash = 0;         // hash of the fill stream inside the window
  u64 window_fill_count = 0;
  u64 day_fill_hash = 0, day_fill_count = 0;  // the whole day's fill stream
  // oracle
  u64 aggressors_checked = 0, aggressors_tainted = 0, aggressors_mismatched = 0;
  u64 mismatch_count_differs = 0, mismatch_resting_differs = 0, mismatch_qty_differs = 0;
  u64 unexpected_fill_requests = 0;  // a request not expected to trade, that traded
  u64 stale_cancels = 0, stale_amends = 0, rejected = 0;
  u64 mismatched_in_window = 0;
  u64 level_total_differences = 0, levels_compared = 0;
  std::vector<std::string> first_differences;
  bool ok = false;            // exact: nothing differed at all
  double mismatch_rate = 0;   // (mismatched aggressors + unexpected trades) / checked
  bool within_tolerance = false;
  double seconds = 0;
};

// show=N: print the full fill lists of the first N mismatched aggressors.
size_t g_show_mismatches = 0;
double g_tolerance = 0.01;  // tolerance=F: the oracle's allowed mismatch rate
size_t g_keep_differences = 8;  // keep=N: how many one-line differences to print

struct replay_input {
  const replay_record* records = nullptr;
  size_t count = 0;
  const u32* fills = nullptr;                  // the fills file's word stream
  std::vector<u32> aggressor_at;               // request position -> word offset
  const meta_file* meta = nullptr;
  size_t window_begin = 0, window_end = 0;     // request positions
};

// Does the file's price ladder fit the engines here, and does every price it
// adds or amends to lie on that ladder? A price above it would be refused by a
// narrower engine but taken by one with spare staggered levels.
inline bool fits_the_ladder(const replay_input& input, const meta_file& meta) {
  if (meta.levels > file_levels) return false;
  for (size_t position = 0; position < input.count; ++position) {
    const lob::request& request = input.records[position].request;
    if (request.type != (u8)lob::request_type::cancel && request.price >= meta.levels) return false;
  }
  return true;
}

// The hash both passes use over the fill stream: order-sensitive.
inline void hash_fill(u64& hash, u32 owner, u32 qty) {
  hash = (hash + ((u64)owner << 32 | qty) + 1) * 0x9E3779B97F4A7C15ULL;
  hash ^= hash >> 29;
}

lob::request patched_request(const replay_record& record,
                             const std::vector<u64>& handle_of) {
  lob::request request = record.request;
  if (request.type != (u8)lob::request_type::add) request.handle = handle_of[request.handle];
  return request;
}

template <class Engine>
pass_result untimed_pass(const replay_input& input) {
  using engine_handle = typename Engine::handle;
  pass_result outcome;
  const double started = now_ns();
  outcome.handle_of.assign(input.meta->replay_indices, 0);
  outcome.result_word.assign(input.count, 0);
  Engine engine(1);
  std::vector<std::pair<u32, u32>> fills_now;
  u64 hash = 0;
  u64 day_hash = 0;
  const auto fill = [&](u32, u32 owner, u32 qty, u32, u32) {
    fills_now.emplace_back(owner, qty);
  };
  for (size_t position = 0; position < input.count; ++position) {
    const replay_record& record = input.records[position];
    const lob::request& request = record.request;
    if (position == input.window_begin) {
      hash = 0;
      outcome.window_fill_count = 0;
    }
    fills_now.clear();
    lob::result result{};
    switch ((lob::request_type)request.type) {
      case lob::request_type::add:
        result = engine.add(0, (lob::side)request.side, request.price, request.qty,
                            request.owner, fill, (lob::time_in_force)request.tif);
        outcome.handle_of[request.owner] = result.resting.value();
        break;
      case lob::request_type::cancel:
        result.stale = !engine.cancel(engine_handle{outcome.handle_of[request.handle]});
        if (result.stale) ++outcome.stale_cancels;
        break;
      case lob::request_type::amend:
        result = engine.amend(engine_handle{outcome.handle_of[request.handle]},
                              request.price, request.qty, fill);
        if (result.stale) ++outcome.stale_amends;
        break;
    }
    if (result.rejected) ++outcome.rejected;
    outcome.result_word[position] = result_word(result);
    const bool inside_window = position >= input.window_begin && position < input.window_end;
    for (const auto& [owner, qty] : fills_now) {
      hash_fill(day_hash, owner, qty);
      ++outcome.day_fill_count;
    }
    if (inside_window)
      for (const auto& [owner, qty] : fills_now) {
        hash_fill(hash, owner, qty);
        ++outcome.window_fill_count;
      }
    // The oracle: compare with what the venue reported.
    const u32 offset = input.aggressor_at[position];
    if (offset == no_aggressor) {
      if (!fills_now.empty()) {
        ++outcome.unexpected_fill_requests;
        if (outcome.first_differences.size() < g_keep_differences) {
          char text[200];
          snprintf(text, sizeof text,
                   "request %zu (type %u) traded %zu fill(s), the venue showed none; first hit "
                   "order %u qty %u",
                   position, request.type, fills_now.size(), fills_now[0].first,
                   fills_now[0].second);
          outcome.first_differences.push_back(text);
        }
      }
      continue;
    }
    const auto expected = entry_at(input.fills, offset);
    const u32 pairs = expected.pair_count;
    if (expected.tainted()) {
      ++outcome.aggressors_tainted;
      continue;
    }
    ++outcome.aggressors_checked;
    const char* cause = nullptr;
    size_t at = 0;
    if (fills_now.size() != pairs) {
      cause = "count";
    } else {
      for (; at < pairs; ++at) {
        if (fills_now[at].first != expected.resting(at)) {
          cause = "resting";
          break;
        }
        if (fills_now[at].second != expected.qty(at)) {
          cause = "qty";
          break;
        }
      }
    }
    if (cause) {
      ++outcome.aggressors_mismatched;
      if (inside_window) ++outcome.mismatched_in_window;
      if (cause[0] == 'c') ++outcome.mismatch_count_differs;
      if (cause[0] == 'r') ++outcome.mismatch_resting_differs;
      if (cause[0] == 'q') ++outcome.mismatch_qty_differs;
      if (outcome.first_differences.size() < g_keep_differences) {
        char text[300];
        snprintf(text, sizeof text,
                 "aggressor at request %zu (venue ts %llu): %s differs at fill %zu; engine %zu "
                 "fills, venue %u fills; engine first=(%u,%u) venue first=(%u,%u)",
                 position, (unsigned long long)record.ts_event, cause, at,
                 fills_now.size(), pairs,
                 fills_now.empty() ? 0 : fills_now[0].first,
                 fills_now.empty() ? 0 : fills_now[0].second, pairs ? expected.resting(0) : 0,
                 pairs ? expected.qty(0) : 0);
        outcome.first_differences.push_back(text);
      }
      if (outcome.aggressors_mismatched <= g_show_mismatches) {
        std::string text = "full lists for the aggressor at request " + std::to_string(position) +
                           "\n      engine:";
        for (const auto& [owner, qty] : fills_now)
          text += " (" + std::to_string(owner) + "," + std::to_string(qty) + ")";
        text += "\n      venue: ";
        for (u32 pair = 0; pair < pairs; ++pair)
          text += " (" + std::to_string(expected.resting(pair)) + "," +
                  std::to_string(expected.qty(pair)) + ")";
        outcome.first_differences.push_back(text);
      }
    }
  }
  outcome.window_fill_hash = hash;
  outcome.day_fill_hash = day_hash;
  // Level totals at the end of the day against the converter's book.
  std::map<std::pair<u64, u64>, u64> venue_levels;
  for (const auto& level : input.meta->end_levels) venue_levels[{level.side, level.price}] = level.total;
  for (u32 side = 0; side < 2; ++side)
    for (u32 price = 0; price < Engine::levels_per_book; ++price) {
      const u64 engine_total = engine.level_total(0, (lob::side)side, price);
      const auto found = venue_levels.find({side, price});
      const u64 venue_total = found == venue_levels.end() ? 0 : found->second;
      if (engine_total != 0 || venue_total != 0) ++outcome.levels_compared;
      if (engine_total != venue_total) {
        ++outcome.level_total_differences;
        if (outcome.first_differences.size() < g_keep_differences + 4) {
          char text[160];
          snprintf(text, sizeof text, "end-of-day level side %u price %u: engine %llu, venue %llu",
                   side, price, (unsigned long long)engine_total, (unsigned long long)venue_total);
          outcome.first_differences.push_back(text);
        }
      }
    }
  outcome.ok = outcome.aggressors_mismatched == 0 && outcome.unexpected_fill_requests == 0 &&
               outcome.rejected == 0 && outcome.level_total_differences == 0;
  outcome.mismatch_rate =
      (double)(outcome.aggressors_mismatched + outcome.unexpected_fill_requests) /
      (double)std::max<u64>(1, outcome.aggressors_checked);
  outcome.within_tolerance = outcome.rejected == 0 && outcome.mismatch_rate <= g_tolerance;
  outcome.seconds = (now_ns() - started) / 1e9;
  return outcome;
}

// The latency and volume numbers of one timed run.
struct summary {
  size_t count = 0;
  PctFull stats;
};
summary summarize(std::vector<u64>& ticks, double ns_per_tick) {
  summary result;
  result.count = ticks.size();
  result.stats = pct_full(ticks, ns_per_tick);
  return result;
}

constexpr int sweep_bin_count = 7;
const char* const sweep_bin_names[sweep_bin_count] = {"1",     "2-3",   "4-7",  "8-15",
                                                      "16-31", "32-63", "64+"};
// A match always swept at least one order.
int sweep_bin_of(u32 swept) {
  int bin = 0;
  for (u32 limit = 2; swept >= limit && bin < sweep_bin_count - 1; limit <<= 1) ++bin;
  return bin;
}

struct timed_result {
  bool ok = false;
  std::string problem;
  size_t count = 0;
  double wall_seconds = 0;            // how long the timed loop actually took
  double late_fraction = 0;
  u64 max_backlog = 0;
  summary all, add, cancel, amend, match;
  summary bins[sweep_bin_count];
  // Non-match messages "behind a big sweep" (16+ orders), by two definitions:
  // arrived within 10 us of replay time after it, or among the next 64 messages.
  summary behind_time, other_time, behind_count, other_count;
  RunHist hist;
};

// Replay's sample kind order puts amend before match, unlike the synthetic harness.
enum replay_kind : u8 { kind_add = 0, kind_cancel = 1, kind_amend = 2, kind_match = 3 };

// Classify replay requests using venue fills to identify aggressors.
replay_kind kind_of(const lob::request& request, bool is_match) {
  if (is_match) return kind_match;
  if (request.type == (u8)lob::request_type::cancel) return kind_cancel;
  if (request.type == (u8)lob::request_type::amend) return kind_amend;
  return kind_add;
}

// Give each replay kind its summary label.
const char* kind_name(replay_kind kind) {
  switch (kind) {
    case kind_add: return "add";
    case kind_cancel: return "cancel";
    case kind_amend: return "amend";
    case kind_match: return "match";
  }
  return "";
}

}  // namespace

// instrument_bench.cpp includes this file for the loaders and the untimed pass and
// has its own main; it defines REPLAY_NO_MAIN first.
#ifndef REPLAY_NO_MAIN
int main(int argc, char** argv) {
  std::string prefix;
  std::string variants_text = "rt16blk,classicblk,noopblk";
  std::string csv_name;
  std::string from_text = "00:00:00", to_text = "24:00:00";
  std::string speed_text = "max";
  std::string gap_text;
  bool want_hist = false;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (auto value = option_value(argv[index], "variants=")) variants_text = value;
    else if (auto value = option_value(argv[index], "from=")) from_text = value;
    else if (auto value = option_value(argv[index], "to=")) to_text = value;
    else if (auto value = option_value(argv[index], "speed=")) speed_text = value;
    else if (auto value = option_value(argv[index], "max_gap=")) gap_text = value;
    else if (auto value = option_value(argv[index], "csv=")) csv_name = value;
    else if (auto value = option_value(argv[index], "hist=")) want_hist = atoi(value) != 0;
    else if (auto value = option_value(argv[index], "tolerance=")) g_tolerance = atof(value);
    else if (auto value = option_value(argv[index], "keep=")) g_keep_differences = (size_t)atoi(value);
    else if (auto value = option_value(argv[index], "show=")) g_show_mismatches = (size_t)atoi(value);
    else if (auto value = option_value(argv[index], "blk=")) g_maxBlockRequests = (u32)atoi(value);
    else if (argument.find('=') == std::string::npos && prefix.empty()) prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  if (prefix.empty()) {
    fprintf(stderr, "usage: replay_bench PREFIX [variants=..] [from=HH:MM:SS] [to=HH:MM:SS] "
                    "[speed=F|max] [max_gap=1ms] [csv=FILE] [hist=1] [blk=64]\n");
    return 2;
  }
  g_collectHistograms = want_hist;
  const bool speed_is_max = speed_text == "max";
  const double speed = speed_is_max ? 0.0 : atof(speed_text.c_str());
  if (!speed_is_max && !(speed > 0)) {
    fprintf(stderr, "bad speed '%s'\n", speed_text.c_str());
    return 2;
  }
  const double max_gap_ns = gap_text.empty() ? -1.0 : parse_duration_ns(gap_text);

  const meta_file meta = read_meta(prefix + ".meta.json");
  const mapped_file request_mapping = map_file(prefix + ".req");
  const mapped_file fills_mapping = map_file(prefix + ".fills");
  const auto request_file = read_request_file(request_mapping, prefix);
  if (!request_file) return 1;
  const auto fills_file = read_fills_file(fills_mapping, prefix);
  if (!fills_file) return 1;
  replay_input input;
  input.count = request_file->count;
  input.records = request_file->records;
  input.meta = &meta;
  const u64 aggressor_total = fills_file->aggressor_count;
  input.fills = fills_file->words;
  if (input.count != meta.requests || !fits_the_ladder(input, meta)) {
    fprintf(stderr, "meta does not match the request file (or it needs more than %u levels)\n",
            file_levels);
    return 1;
  }
  // Where each aggressor's fills sit in the fills stream, by request position.
  input.aggressor_at.assign(input.count, no_aggressor);
  std::vector<u32> expected_swept(input.count, 0);  // venue sweep size per request
  {
    size_t word = 0;
    for (u64 entry = 0; entry < aggressor_total; ++entry) {
      const auto expected = entry_at(input.fills, word);
      const u32 position = expected.position;
      const u32 pairs = expected.pair_count;
      input.aggressor_at[position] = (u32)word;
      expected_swept[position] = pairs;
      word += words_of(expected);
    }
  }

  // The window: running-maximum venue time, because ts_event is not quite
  // monotonic. Requests before first_non_snapshot are the start-of-day book.
  const u64 from_ns = meta.midnight_ns + parse_clock_seconds(from_text) * 1'000'000'000ull;
  const u64 to_ns = meta.midnight_ns + parse_clock_seconds(to_text) * 1'000'000'000ull;
  input.window_begin = input.window_end = input.count;
  {
    u64 running = 0;
    bool begun = false;
    for (size_t position = meta.first_non_snapshot; position < input.count; ++position) {
      running = std::max(running, input.records[position].ts_event);
      if (!begun && running >= from_ns) {
        input.window_begin = position;
        begun = true;
      }
      if (begun && running >= to_ns) {
        input.window_end = position;
        break;
      }
      input.window_end = position + 1;
    }
  }
  if (input.window_begin >= input.window_end) {
    fprintf(stderr, "the window %s..%s holds no requests\n", from_text.c_str(), to_text.c_str());
    return 1;
  }
  const size_t window_size = input.window_end - input.window_begin;

  // Scheduled arrival offsets (ns from the window start), then in ticks below.
  std::vector<double> arrival_ns(window_size, 0.0);
  {
    u64 running = input.records[input.window_begin].ts_event;
    double cumulative = 0;
    for (size_t offset = 1; offset < window_size; ++offset) {
      const u64 stamp = std::max(running, input.records[input.window_begin + offset].ts_event);
      double gap = (double)(stamp - running);
      running = stamp;
      if (max_gap_ns >= 0 && gap > max_gap_ns) gap = max_gap_ns;
      cumulative += gap;
      arrival_ns[offset] = speed_is_max ? 0.0 : cumulative / speed;
    }
  }
  const double window_wall_seconds = arrival_ns.back() / 1e9;
  // The venue's own span, for the record.
  const double venue_span_seconds =
      (double)(std::max(input.records[input.window_end - 1].ts_event,
                        input.records[input.window_begin].ts_event) -
               input.records[input.window_begin].ts_event) / 1e9;

  // Request kinds and the "behind a big sweep" flags. Both are worked out from
  // the schedule and the venue's sweep sizes only, so every variant sees the
  // same labels. A "big sweep" is a match that traded 16 or more orders.
  //  - behind_time: a non-match message whose scheduled arrival is within 10 us
  //    of replay time (arrival times after speed and max_gap) after the sweep's
  //    own: it arrived while the sweep could still be being processed. Example:
  //    at speed=10 a message 50 us of venue time later is 5 us of replay time
  //    later, so it counts. Meaningless at speed=max (every arrival is 0), so
  //    nothing is flagged there.
  //  - behind_count: a non-match message among the 64 messages after the sweep,
  //    whatever their times.
  constexpr double behind_time_ns = 10'000.0;
  constexpr size_t behind_count_messages = 64;
  constexpr u32 big_sweep_orders = 16;
  std::vector<u8> kind(window_size);
  std::vector<u8> behind_time(window_size, 0), behind_count(window_size, 0);
  {
    double last_big_sweep_arrival = 0;
    bool seen_big_sweep = false;
    size_t messages_left_after_sweep = 0;
    for (size_t offset = 0; offset < window_size; ++offset) {
      const size_t position = input.window_begin + offset;
      const lob::request& request = input.records[position].request;
      const bool is_match = input.aggressor_at[position] != no_aggressor;
      kind[offset] = kind_of(request, is_match);
      if (!is_match) {
        if (!speed_is_max && seen_big_sweep &&
            arrival_ns[offset] - last_big_sweep_arrival <= behind_time_ns)
          behind_time[offset] = 1;
        if (messages_left_after_sweep > 0) behind_count[offset] = 1;
      }
      if (messages_left_after_sweep > 0) --messages_left_after_sweep;
      if (is_match && expected_swept[position] >= big_sweep_orders) {
        seen_big_sweep = true;
        last_big_sweep_arrival = arrival_ns[offset];
        messages_left_after_sweep = behind_count_messages;
      }
    }
  }

  // Calibrate the TSC as lob_bench does.
  const u64 tsc_start = __rdtsc();
  const double calibration_start = now_ns();
  while (now_ns() - calibration_start < 2e8) {
  }
  const double ns_per_tick = (now_ns() - calibration_start) / (double)(__rdtsc() - tsc_start);

  printf("replay %s: %zu requests (%llu snapshot warm-up), %llu aggressors\n", prefix.c_str(),
         input.count, (unsigned long long)meta.first_non_snapshot, (unsigned long long)aggressor_total);
  printf("window %s..%s UTC: requests %zu..%zu = %zu timed, warm-up before it %zu requests\n",
         from_text.c_str(), to_text.c_str(), input.window_begin, input.window_end, window_size,
         input.window_begin);
  printf("speed %s, max_gap %s: venue span %.3f s -> wall-clock duration of the timed window "
         "%.3f s%s\n",
         speed_text.c_str(), gap_text.empty() ? "off" : gap_text.c_str(), venue_span_seconds,
         window_wall_seconds, speed_is_max ? " (back to back: as fast as it runs)" : "");
  printf("tsc %.3f GHz\n", 1.0 / ns_per_tick);
  fflush(stdout);

  std::vector<u64> arrival_ticks(window_size);
  for (size_t offset = 0; offset < window_size; ++offset)
    arrival_ticks[offset] = (u64)(arrival_ns[offset] / ns_per_tick);

  // Output files.
  FILE* csv = nullptr;
  FILE* hist_csv = nullptr;
  FILE* bins_csv = nullptr;
  std::string window_label = prefix.substr(prefix.find_last_of('/') + 1) + "_" + from_text + "-" + to_text;
  for (char& letter : window_label)
    if (letter == ':') letter = '.';
  if (!csv_name.empty()) {
    csv = fopen(csv_name.c_str(), "w");
    bins_csv = fopen((csv_name + ".bins.csv").c_str(), "w");
    if (!csv || !bins_csv) {
      perror("csv");
      return 1;
    }
    fprintf(csv,
            "window,variant,speed,max_gap_ns,window_wall_s,ok,n,mean,p50,p90,p99,p999,p9999,max,"
            "add_mean,add_p50,add_p99,add_p999,add_max,cancel_mean,cancel_p50,cancel_p99,"
            "cancel_p999,cancel_max,amend_mean,amend_p50,amend_p99,amend_p999,amend_max,"
            "match_mean,match_p50,match_p99,match_p999,match_max,late_frac,max_backlog,"
            "run_seconds,msg_per_s\n");
    fprintf(bins_csv, "window,variant,speed,max_gap_ns,group,n,mean,p50,p90,p99,p999,max\n");
  }
  if (want_hist) {
    if (csv_name.empty()) {
      fprintf(stderr, "hist=1 needs csv=FILE\n");
      return 2;
    }
    hist_csv = fopen((csv_name + ".hist.csv").c_str(), "w");
    if (!hist_csv) {
      perror("hist csv");
      return 1;
    }
    fputs(kHistHeader, hist_csv);
  }

  std::vector<std::string> variant_names;
  for (size_t start = 0; start <= variants_text.size();) {
    size_t comma = variants_text.find(',', start);
    if (comma == std::string::npos) comma = variants_text.size();
    variant_names.push_back(variants_text.substr(start, comma - start));
    start = comma + 1;
  }

  struct day_stream {
    std::string name;
    u64 hash, count;
  };
  std::vector<day_stream> day_streams;
  const double rate_for_csv = speed_is_max ? 0.0 : speed;
  bool everything_ok = true;

  const auto run_variant = [&](const char* name, auto engine_tag) {
    using Engine = typename decltype(engine_tag)::type;
    constexpr bool is_noop = std::is_same_v<Engine, noop_engine>;
    printf("== %s\n", name);
    fflush(stdout);
    pass_result pass;
    if constexpr (!is_noop) {
      pass = untimed_pass<Engine>(input);
      printf("  untimed pass over the whole day (%zu requests) in %.1f s\n", input.count, pass.seconds);
      printf("  oracle: %s (mismatch rate %.3f%%, tolerance %.3f%%) | aggressors checked %llu, tainted (not compared) %llu, mismatched %llu "
             "(fill count differs %llu, resting order differs %llu, qty differs %llu; %llu inside "
             "the window) | non-aggressor requests that traded %llu | stale cancels %llu amends "
             "%llu, rejected %llu | end-of-day levels compared %llu, different %llu\n",
             pass.within_tolerance ? (pass.ok ? "OK (exact)" : "OK") : "MISMATCH",
             pass.mismatch_rate * 100.0, g_tolerance * 100.0,
             (unsigned long long)pass.aggressors_checked,
             (unsigned long long)pass.aggressors_tainted,
             (unsigned long long)pass.aggressors_mismatched,
             (unsigned long long)pass.mismatch_count_differs,
             (unsigned long long)pass.mismatch_resting_differs,
             (unsigned long long)pass.mismatch_qty_differs,
             (unsigned long long)pass.mismatched_in_window,
             (unsigned long long)pass.unexpected_fill_requests,
             (unsigned long long)pass.stale_cancels, (unsigned long long)pass.stale_amends,
             (unsigned long long)pass.rejected, (unsigned long long)pass.levels_compared,
             (unsigned long long)pass.level_total_differences);
      for (const std::string& text : pass.first_differences) printf("    %s\n", text.c_str());
    } else {
      pass.handle_of.assign(meta.replay_indices, 0);
      pass.result_word.assign(input.count, 0);
      pass.ok = true;
      pass.within_tolerance = true;
    }
    if (!pass.within_tolerance) everything_ok = false;
    if constexpr (!is_noop) {
      printf("  whole-day fill stream: %llu fills, hash %016llx\n",
             (unsigned long long)pass.day_fill_count, (unsigned long long)pass.day_fill_hash);
      day_streams.push_back({name, pass.day_fill_hash, pass.day_fill_count});
    }

    // Untimed warm-up on a fresh engine, then the timed window.
    // The engine is built before the timed arrays, so that they cannot take
    // the reserved pool from under it.
    const huge_page_reading before_engine = read_huge_pages();
    Engine engine(1);
    const huge_page_reading with_engine = read_huge_pages();
    print_huge_pages(name, "with the engine built", with_engine);
    if constexpr (!is_noop)
      warn_unless_on_huge_pages(name, before_engine, with_engine, engine.table_bytes());
    u64 fill_hash = 0;
    u64 fill_count = 0;
    const auto fill = [&](u32, u32 owner, u32 qty, u32, u32) {
      hash_fill(fill_hash, owner, qty);
      ++fill_count;
    };
    const auto ignore = [](size_t, const lob::result&) {};
    // Everything the timed loop will touch is built before the warm-up, so
    // that building it cannot push the warmed-up book out of the CPU's cache.
    // What the timed loop reads and writes is on huge pages, like the engine.
    std::pmr::memory_resource* const huge = &lob::huge_page_resource();
    std::pmr::vector<lob::request> requests(window_size, huge);
    for (size_t offset = 0; offset < window_size; ++offset)
      requests[offset] = is_noop ? input.records[input.window_begin + offset].request
                                 : patched_request(input.records[input.window_begin + offset], pass.handle_of);
    std::pmr::vector<u64> ticks(window_size, 0, huge);
    std::pmr::vector<u64> result_words(window_size, 0, huge);
    const std::pmr::vector<u64> arrivals_on_huge_pages(arrival_ticks.begin(), arrival_ticks.end(), huge);
    print_huge_pages(name, "with the engine and the timed arrays built", read_huge_pages());
    const auto check_pages = [&](const char* array, const auto& values) {
      warn_unless_array_on_huge_pages(name, array, values.data(), values.size() * sizeof(values[0]));
    };
    check_pages("requests", requests);
    check_pages("arrivals", arrivals_on_huge_pages);
    check_pages("ticks", ticks);
    check_pages("result_words", result_words);
    {
      std::vector<lob::request> block;
      block.reserve(g_maxBlockRequests);
      for (size_t position = 0; position < input.window_begin;) {
        block.clear();
        while (block.size() < g_maxBlockRequests && position < input.window_begin)
          block.push_back(patched_request(input.records[position++], pass.handle_of));
        engine.process(std::span<const lob::request>(block), fill, ignore);
      }
    }
    fill_hash = 0;
    fill_count = 0;
    const u64* arrivals = arrivals_on_huge_pages.data();
    const size_t count = window_size;
    // At speed=max every request has already arrived, so say so up front rather
    // than let the loop discover it by scanning the whole array once the clock runs.
    u64 max_backlog = 0, late_count = 0, arrived = speed_is_max ? count : 0;
    printf("  timed window: %zu requests, %.3f s of wall clock to go\n", count, window_wall_seconds);
    fflush(stdout);
    _mm_lfence();
    const u64 start_tick = __rdtsc();
    _mm_lfence();
    u64 previous_stamp = start_tick;
    for (size_t first = 0; first < count;) {
      const u64 arrival = start_tick + arrivals[first];
      u64 now = __rdtsc();
      const bool late = now >= arrival;
      if (!late) {
        do {
          now = __rdtsc();
        } while (now < arrival);
      }
      // Every request whose scheduled arrival has passed counts as arrived.
      if (arrived < first) arrived = first;
      while (arrived < count && start_tick + arrivals[arrived] <= now) ++arrived;
      const u64 backlog = arrived - first;
      if (backlog > max_backlog) max_backlog = backlog;
      const size_t block_count = (size_t)std::min<u64>(backlog < 1 ? 1 : backlog, g_maxBlockRequests);
      late_count += late ? block_count : block_count - 1;
      engine.process(
          std::span<const lob::request>(requests.data() + first, block_count), fill,
          [&](size_t offset, const lob::result& result) {
            const u64 stamp = __rdtsc();
            const size_t index = first + offset;
            ticks[index] = speed_is_max ? stamp - previous_stamp : stamp - (start_tick + arrivals[index]);
            previous_stamp = stamp;
            result_words[index] = result.resting.value() |
                                  ((result.stale || result.rejected) ? flagged_result_bit : 0);
          });
      first += block_count;
    }
    const u64 end_tick = __rdtsc();
    keep(fill_hash);

    timed_result run;
    run.count = count;
    run.wall_seconds = (double)(end_tick - start_tick) * ns_per_tick / 1e9;
    run.late_fraction = (double)late_count / (double)count;
    run.max_backlog = max_backlog;
    // Verify the timed pass against the untimed one.
    if constexpr (!is_noop) {
      size_t handle_differences = 0;
      for (size_t offset = 0; offset < count; ++offset)
        if (result_words[offset] != pass.result_word[input.window_begin + offset]) ++handle_differences;
      const bool fills_same = fill_hash == pass.window_fill_hash && fill_count == pass.window_fill_count;
      run.ok = handle_differences == 0 && fills_same;
      if (!run.ok) {
        char text[200];
        snprintf(text, sizeof text,
                 "timed pass differs from the untimed pass: %zu result words differ, fills %s "
                 "(%llu vs %llu)",
                 handle_differences, fills_same ? "same" : "DIFFERENT",
                 (unsigned long long)fill_count, (unsigned long long)pass.window_fill_count);
        run.problem = text;
      }
    } else {
      run.ok = true;
    }
    if (!run.ok) everything_ok = false;

    std::vector<u64> all_ticks, add_ticks, cancel_ticks, amend_ticks, match_ticks;
    std::vector<u64> bin_ticks[sweep_bin_count];
    std::vector<u64> behind_time_ticks, other_time_ticks, behind_count_ticks, other_count_ticks;
    all_ticks.reserve(count);
    for (size_t offset = 0; offset < count; ++offset) {
      const u64 value = ticks[offset];
      all_ticks.push_back(value);
      switch (kind[offset]) {
        case kind_add: add_ticks.push_back(value); break;
        case kind_cancel: cancel_ticks.push_back(value); break;
        case kind_amend: amend_ticks.push_back(value); break;
        default:
          match_ticks.push_back(value);
          bin_ticks[sweep_bin_of(expected_swept[input.window_begin + offset])].push_back(value);
          break;
      }
      if (kind[offset] != kind_match) {
        (behind_time[offset] ? behind_time_ticks : other_time_ticks).push_back(value);
        (behind_count[offset] ? behind_count_ticks : other_count_ticks).push_back(value);
      }
    }
    if (g_collectHistograms) {
      run.hist.type[hist_all].add_ticks(all_ticks, ns_per_tick);
      run.hist.type[hist_add].add_ticks(add_ticks, ns_per_tick);
      run.hist.type[hist_cancel].add_ticks(cancel_ticks, ns_per_tick);
      run.hist.type[hist_match].add_ticks(match_ticks, ns_per_tick);
      run.hist.type[hist_amend].add_ticks(amend_ticks, ns_per_tick);
    }
    run.all = summarize(all_ticks, ns_per_tick);
    run.add = summarize(add_ticks, ns_per_tick);
    run.cancel = summarize(cancel_ticks, ns_per_tick);
    run.amend = summarize(amend_ticks, ns_per_tick);
    run.match = summarize(match_ticks, ns_per_tick);
    for (int bin = 0; bin < sweep_bin_count; ++bin) run.bins[bin] = summarize(bin_ticks[bin], ns_per_tick);
    run.behind_time = summarize(behind_time_ticks, ns_per_tick);
    run.other_time = summarize(other_time_ticks, ns_per_tick);
    run.behind_count = summarize(behind_count_ticks, ns_per_tick);
    run.other_count = summarize(other_count_ticks, ns_per_tick);

    const char* verdict = run.ok ? (pass.within_tolerance ? "OK" : "MISMATCH(oracle)") : "MISMATCH(timed!=untimed)";
    printf("  %s | %s | n %zu | loop %.3f s | %.2f M msg/s%s\n", name, verdict, count,
           run.wall_seconds, (double)count / run.wall_seconds / 1e6,
           speed_is_max ? "" : "  (of the schedule; see late)");
    if (!run.problem.empty()) printf("    %s\n", run.problem.c_str());
    const char* what = speed_is_max ? "service time per message" : "latency (completion - scheduled arrival)";
    printf("  %s, ns:\n", what);
    const auto print_row = [&](const char* label, const summary& row) {
      if (row.count == 0) return;
      printf("    %-8s n %9zu | mean %8.1f p50 %8.1f p90 %8.1f p99 %9.1f p99.9 %10.1f p99.99 %11.1f max %11.1f\n",
             label, row.count, row.stats.mean, row.stats.p50, row.stats.p90, row.stats.p99,
             row.stats.p999, row.stats.p9999, row.stats.max);
    };
    print_row("all", run.all);
    print_row(kind_name(kind_add), run.add);
    print_row(kind_name(kind_cancel), run.cancel);
    print_row(kind_name(kind_amend), run.amend);
    print_row(kind_name(kind_match), run.match);
    printf("  matches by orders swept (venue's sweep size):\n");
    for (int bin = 0; bin < sweep_bin_count; ++bin)
      print_row(sweep_bin_names[bin], run.bins[bin]);
    if (speed_is_max)
      printf("  non-match messages behind a sweep of 16+ orders, by time: n/a at speed=max\n");
    else
      printf("  non-match messages arriving within 10 us of replay time after a sweep of 16+ orders:\n");
    print_row("behind", run.behind_time);
    print_row("others", run.other_time);
    printf("  non-match messages among the 64 messages after a sweep of 16+ orders:\n");
    print_row("behind64", run.behind_count);
    print_row("others64", run.other_count);
    printf("  late %.2f%% | max backlog %llu messages\n", run.late_fraction * 100.0,
           (unsigned long long)run.max_backlog);
    fflush(stdout);

    if (csv) {
      fprintf(csv,
              "%s,%s,%s,%.0f,%.4f,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
              "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
              "%.4f,%llu,%.4f,%.0f\n",
              window_label.c_str(), name, speed_text.c_str(), max_gap_ns < 0 ? 0.0 : max_gap_ns,
              window_wall_seconds, (int)(run.ok && pass.within_tolerance), count, run.all.stats.mean,
              run.all.stats.p50, run.all.stats.p90, run.all.stats.p99, run.all.stats.p999,
              run.all.stats.p9999, run.all.stats.max, run.add.stats.mean, run.add.stats.p50,
              run.add.stats.p99, run.add.stats.p999, run.add.stats.max, run.cancel.stats.mean,
              run.cancel.stats.p50, run.cancel.stats.p99, run.cancel.stats.p999,
              run.cancel.stats.max, run.amend.stats.mean, run.amend.stats.p50, run.amend.stats.p99,
              run.amend.stats.p999, run.amend.stats.max, run.match.stats.mean, run.match.stats.p50,
              run.match.stats.p99, run.match.stats.p999, run.match.stats.max, run.late_fraction,
              (unsigned long long)run.max_backlog, run.wall_seconds,
              (double)count / run.wall_seconds);
      fflush(csv);
      const auto bins_row = [&](const std::string& group, const summary& row) {
        if (row.count == 0) return;
        fprintf(bins_csv, "%s,%s,%s,%.0f,%s,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                window_label.c_str(), name, speed_text.c_str(), max_gap_ns < 0 ? 0.0 : max_gap_ns,
                group.c_str(), row.count, row.stats.mean, row.stats.p50, row.stats.p90,
                row.stats.p99, row.stats.p999, row.stats.max);
      };
      for (int bin = 0; bin < sweep_bin_count; ++bin)
        bins_row(std::string("swept_") + sweep_bin_names[bin], run.bins[bin]);
      bins_row("behind_big_sweep_time", run.behind_time);
      bins_row("other_non_match_time", run.other_time);
      bins_row("behind_big_sweep_next64", run.behind_count);
      bins_row("other_non_match_next64", run.other_count);
      fflush(bins_csv);
    }
    if (hist_csv) {
      char rate_text[32], burst_text[32];
      snprintf(rate_text, sizeof rate_text, "%.0f", rate_for_csv);
      snprintf(burst_text, sizeof burst_text, "%.0f", max_gap_ns < 0 ? 0.0 : max_gap_ns);
      write_hist_rows(hist_csv, 1, window_label.c_str(), name, rate_text, burst_text, run.hist);
    }
  };

  for (const std::string& name : variant_names) {
    if (name == "rt16blk") {
      run_variant("rt16blk", std::type_identity<lob::rt_engine<rt16_replay_policy>>{});
    } else if (name == "rt32blk") {
      run_variant("rt32blk", std::type_identity<lob::rt32_engine<rt32_replay_policy>>{});
    } else if (name == "classicblk") {
      run_variant("classicblk", std::type_identity<lob::classic_engine<classic_replay_policy>>{});
    } else if (name == "noopblk") {
      run_variant("noopblk", std::type_identity<noop_engine>{});
    } else {
      fprintf(stderr, "unknown variant '%s'\n", name.c_str());
      return 2;
    }
  }
  if (csv) fclose(csv);
  if (bins_csv) fclose(bins_csv);
  if (hist_csv) fclose(hist_csv);
  bool engines_agree = true;
  for (size_t index = 1; index < day_streams.size(); ++index)
    if (day_streams[index].hash != day_streams[0].hash || day_streams[index].count != day_streams[0].count)
      engines_agree = false;
  if (day_streams.size() > 1)
    printf("engines %s: %s whole-day fill stream (%zu engines compared)\n",
           engines_agree ? "AGREE" : "DISAGREE",
           engines_agree ? "identical" : "different", day_streams.size());
  if (!engines_agree) everything_ok = false;
  printf("%s\n", everything_ok ? "ALL OK" : "SOME MISMATCH");
  return everything_ok ? 0 : 1;
}
#endif  // REPLAY_NO_MAIN
