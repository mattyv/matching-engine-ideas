// replay_twin: the C++ twin of rattle/replay. It runs exactly the loop the Rattle benchmark runs, over the C++ engines,
// so the two languages are timed the same way and their results can be compared by hash.
//
//   replay_twin PREFIX variant=rt16|rt16_nolook|rt16_blocks_nolook|classic|classic_blocks_nolook [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1]
//
// What it does (the same in rattle/replay/src/main.rs; keep them in step):
//  1. Reads PREFIX.req (the converted ES day, see scripts/es_to_requests.py) and PREFIX.meta.json.
//  2. Untimed pass: the whole day through a fresh engine, one request at a time, recording each add's handle (the
//     requests name an order by replay index; the engine's handle is only known now) and hashing every fill and every
//     result. This gives the day hash and the window hash.
//  3. The requests are patched with the real handles. A fresh engine takes the days's start untimed in blocks of
//     `blk`, then the window [begin, end) is run, timed, through process() in blocks of `blk`, hashing the same way.
//     The timed pass must reproduce the untimed window hash.
//  4. Prints one line per repeat: window requests, nanoseconds, ns per message, the hashes, and OK or MISMATCH.
//
// Variants (rt16_nolook and the *_blocks_nolook pair differ; run.sh says which pairs compare):
//   rt16_blocks_nolook, classic_blocks_nolook: normal blocks of blk, look-ahead distances too long to ever run.
// Variants: rt16 is rt_engine with its look-ahead; rt16_nolook is the same engine fed blocks of ONE request, which
// switches the look-ahead off (the look-ahead reaches ahead inside a block); classic is classic_engine with its
// look-ahead. The engines are built with the caps of the Rattle engine: 4,096 levels, 2^20 nodes, 2^20 tickets, merge
// delay 8, look-ahead 8 and 4, 32 generation bits, and no wide nodes (a resting order is at most 65,535 lots).
//
// The hash (both languages): per fill and per result a few multiplies, added into a running sum, so it is cheap and
// does not make the loop wait on a long chain.
//
// Build: see rattle/replay/run.sh. Timing is not done on the machine this was written on.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "lob/classic/engine.hpp"
#include "lob/rt/engine.hpp"

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct rt_policy_twin : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 4096;
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
  static constexpr bool allow_wide_orders = false;
// Counters only in the check build (-DREPLAY_TWIN_STATS, see rattle/engine_check/run.sh): the timed builds have none.
#ifdef REPLAY_TWIN_STATS
  static constexpr bool collect_stats = true;
#endif
};
// The same engine with look-ahead distances larger than any block, so process() never reaches ahead: its first loop needs
// the block to be longer than lookahead_table, its second longer than lookahead_node, so with both at 1000 or more and
// blocks of at most 500 only the plain apply loop runs. Blocks stay blocks (the per-block cost is the same); only the
// prefetching goes. This is the fair partner of Rattle while its prefetch_line is empty. main() refuses blk above 500.
struct rt_policy_blocks_nolook : rt_policy_twin {
  static constexpr std::uint32_t lookahead_table = 1000;
  static constexpr std::uint32_t lookahead_node = 500;
};
constexpr size_t blocks_nolook_max_blk = 500;
struct classic_policy_twin : lob::classic_default_policy {
  static constexpr std::uint32_t levels_per_book = 4096;
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
};
struct classic_policy_blocks_nolook : classic_policy_twin {
  static constexpr std::uint32_t lookahead_table = 1000;
  static constexpr std::uint32_t lookahead_node = 500;
};

namespace {

constexpr u64 hash_k1 = 0x9E3779B97F4A7C15ULL;
constexpr u64 hash_k2 = 0xBF58476D1CE4E5B9ULL;

inline u64 mix(u64 first, u64 second) {
  const u64 product = (second ^ (first * hash_k1)) * hash_k2;
  return product ^ (product >> 32);
}

// The running hashes of a pass: every fill and every result adds one term.
struct hashes {
  u64 fills = 0, results = 0, fill_count = 0;
  inline void add_fill(u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
    u64 term = mix(fill_count, ((u64)ticket << 32) | owner);
    term = mix(term, ((u64)qty << 32) | price);
    term = mix(term, leaves);
    fills += term;
    ++fill_count;
  }
  inline void add_result(u64 position, u64 resting, u32 filled, u32 remaining, bool rejected, bool stale) {
    const u64 flags = (u64)rejected | ((u64)stale << 1);
    u64 term = mix(position | (flags << 40), resting);
    term = mix(term, ((u64)filled << 32) | remaining);
    results += term;
  }
  u64 combined() const { return mix(fills, results); }
};

struct record {
  lob::request request;
  u64 ts_event;
};
static_assert(sizeof(record) == 40);

u64 number_after(const std::string& text, const std::string& key) {
  size_t position = text.find("\"" + key + "\":");
  if (position == std::string::npos) {
    fprintf(stderr, "meta has no %s\n", key.c_str());
    exit(1);
  }
  return strtoull(text.c_str() + position + key.size() + 3, nullptr, 10);
}

u64 seconds_of(const std::string& text) {
  unsigned hours, minutes, seconds;
  if (sscanf(text.c_str(), "%u:%u:%u", &hours, &minutes, &seconds) != 3) {
    fprintf(stderr, "bad time '%s'\n", text.c_str());
    exit(1);
  }
  return (u64)hours * 3600 + minutes * 60 + seconds;
}

// What the merging did over the whole day, for comparing with the Rattle engine: merges before and after the order's
// own node, and nodes taken from the never-used part of the pool. Only the stats build can print the merges.
template <class engine_type>
void print_counts(const engine_type& engine) {
#ifdef REPLAY_TWIN_STATS
  if constexpr (requires { engine.stats().folded_before; }) {
    const auto& stats = engine.stats();
    printf("COUNTS merged_before=%llu merged_after=%llu nodes_fresh=%llu resting_lots=%llu\n",
           (unsigned long long)stats.folded_before, (unsigned long long)stats.folded_after,
           (unsigned long long)engine.node_high_water(), (unsigned long long)engine.resting_lots());
  }
#else
  (void)engine;
#endif
}

template <class engine_type>
struct runner {
  const std::vector<record>& records;
  size_t window_begin, window_end;
  u32 block_size;
  std::vector<u64> handle_of;
  hashes day, window;
  bool in_window = false;

  // The untimed pass: single calls; learns every add's handle and hashes the whole day.
  void untimed() {
    handle_of.assign(records.size(), 0);  // indexed by replay index; never more than the request count
    engine_type engine(1);
    for (size_t position = 0; position < records.size(); ++position) {
      const lob::request& request = records[position].request;
      in_window = position >= window_begin && position < window_end;
      if (position == window_begin) window = hashes{};
      const auto fill = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
        day.add_fill(ticket, owner, qty, price, leaves);
        if (in_window) window.add_fill(ticket, owner, qty, price, leaves);
      };
      lob::result result{};
      switch ((lob::request_type)request.type) {
        case lob::request_type::add:
          result = engine.add(request.instrument, (lob::side)request.side, request.price, request.qty, request.owner, fill,
                              (lob::time_in_force)request.tif);
          handle_of[request.owner] = result.resting.value();
          break;
        case lob::request_type::cancel:
          result.stale = !engine.cancel(lob::handle{handle_of[request.handle]});
          break;
        case lob::request_type::amend:
          result = engine.amend(lob::handle{handle_of[request.handle]}, request.price, request.qty, fill);
          break;
      }
      day.add_result(position, result.resting.value(), result.filled, result.remaining, result.rejected, result.stale);
      if (in_window) window.add_result(position, result.resting.value(), result.filled, result.remaining, result.rejected, result.stale);
    }
    print_counts(engine);
  }
};

}  // namespace

template <class engine_type>
static int run(const std::string& prefix, const std::string& variant, size_t blk, bool one_at_a_time, u64 from_ns, u64 to_ns,
               int repeat, u64 midnight_ns, u64 first_non_snapshot) {
  // load
  std::ifstream stream(prefix + ".req", std::ios::binary);
  if (!stream) {
    fprintf(stderr, "cannot open %s.req\n", prefix.c_str());
    return 1;
  }
  char header[32];
  stream.read(header, 32);
  if (memcmp(header, "ESREQ001", 8) != 0) {
    fprintf(stderr, "not an ESREQ001 file\n");
    return 1;
  }
  u64 count;
  memcpy(&count, header + 8, 8);
  std::vector<record> records(count);
  stream.read(reinterpret_cast<char*>(records.data()), (std::streamsize)(count * sizeof(record)));
  if (!stream) {
    fprintf(stderr, "short read\n");
    return 1;
  }
  size_t window_begin = count, window_end = count;
  {
    u64 running = 0;
    bool begun = false;
    for (size_t position = first_non_snapshot; position < count; ++position) {
      running = std::max(running, records[position].ts_event);
      if (!begun && running >= from_ns) {
        window_begin = position;
        begun = true;
      }
      if (begun && running >= to_ns) {
        window_end = position;
        break;
      }
      window_end = position + 1;
    }
  }
  if (window_begin >= window_end) {
    fprintf(stderr, "the window holds no requests\n");
    return 1;
  }
  runner<engine_type> state{records, window_begin, window_end, (u32)blk, {}, {}, {}};
  const double untimed_started = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  state.untimed();
  const double untimed_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - untimed_started;
  printf("%s: %zu requests in the day, window [%zu, %zu) = %zu requests; untimed pass %.1f s; day hash %016llx, window hash %016llx, "
         "window fills %llu\n",
         variant.c_str(), (size_t)count, window_begin, window_end, window_end - window_begin, untimed_seconds,
         (unsigned long long)state.day.combined(), (unsigned long long)state.window.combined(),
         (unsigned long long)state.window.fill_count);
  // patch the handles
  std::vector<lob::request> requests(count);
  for (size_t position = 0; position < count; ++position) {
    requests[position] = records[position].request;
    if (requests[position].type != (u8)lob::request_type::add) requests[position].handle = state.handle_of[requests[position].handle];
  }
  std::vector<record>().swap(records);
  int status = 0;
  for (int pass = 0; pass < repeat; ++pass) {
    engine_type engine(1);
    hashes timed;
    u64 position_base = 0;
    const auto fill = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) { timed.add_fill(ticket, owner, qty, price, leaves); };
    const auto done = [&](size_t offset, const lob::result& result) {
      timed.add_result(position_base + offset, result.resting.value(), result.filled, result.remaining, result.rejected, result.stale);
    };
    // the start of the day, untimed
    const size_t step = one_at_a_time ? 1 : blk;
    for (size_t position = 0; position < window_begin;) {
      const size_t block = std::min(step, window_begin - position);
      position_base = position;
      engine.process(std::span<const lob::request>(requests.data() + position, block), fill, done);
      position += block;
    }
    timed = hashes{};
    const auto started = std::chrono::steady_clock::now();
    for (size_t position = window_begin; position < window_end;) {
      const size_t block = std::min(step, window_end - position);
      position_base = position;
      engine.process(std::span<const lob::request>(requests.data() + position, block), fill, done);
      position += block;
    }
    const auto finished = std::chrono::steady_clock::now();
    const double nanoseconds = std::chrono::duration<double, std::nano>(finished - started).count();
    const size_t window_size = window_end - window_begin;
    const bool same = timed.combined() == state.window.combined() && timed.fill_count == state.window.fill_count;
    if (!same) status = 1;
    printf("RESULT variant=%s pass=%d requests=%zu ns=%.0f ns_per_msg=%.3f fills=%llu window_hash=%016llx day_hash=%016llx %s\n",
           variant.c_str(), pass, window_size, nanoseconds, nanoseconds / (double)window_size, (unsigned long long)timed.fill_count,
           (unsigned long long)timed.combined(), (unsigned long long)state.day.combined(), same ? "OK" : "MISMATCH");
    fflush(stdout);
  }
  return status;
}

int main(int argc, char** argv) {
  std::string prefix, variant = "rt16", from_text = "00:00:00", to_text = "24:00:00";
  size_t blk = 64;
  int repeat = 1;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    const auto value_of = [&](const char* key) -> const char* {
      const std::string head = std::string(key) + "=";
      return argument.rfind(head, 0) == 0 ? argument.c_str() + head.size() : nullptr;
    };
    if (const char* value = value_of("variant")) variant = value;
    else if (const char* value = value_of("from")) from_text = value;
    else if (const char* value = value_of("to")) to_text = value;
    else if (const char* value = value_of("blk")) blk = (size_t)atoi(value);
    else if (const char* value = value_of("repeat")) repeat = atoi(value);
    else if (argument.find('=') == std::string::npos && prefix.empty()) prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  if (prefix.empty()) {
    fprintf(stderr, "usage: replay_twin PREFIX variant=rt16|rt16_nolook|rt16_blocks_nolook|classic|classic_blocks_nolook [from=..] [to=..] [blk=64] [repeat=1]\n");
    return 2;
  }
  if (variant.find("blocks_nolook") != std::string::npos && blk > blocks_nolook_max_blk) {
    fprintf(stderr, "%s needs blk <= %zu so that no block is long enough for the look-ahead\n", variant.c_str(), blocks_nolook_max_blk);
    return 2;
  }
  std::ifstream meta_stream(prefix + ".meta.json");
  const std::string meta((std::istreambuf_iterator<char>(meta_stream)), std::istreambuf_iterator<char>());
  const u64 midnight_ns = number_after(meta, "midnight_utc_ns");
  const u64 first_non_snapshot = number_after(meta, "first_non_snapshot_request");
  const u64 from_ns = midnight_ns + seconds_of(from_text) * 1'000'000'000ull;
  const u64 to_ns = midnight_ns + seconds_of(to_text) * 1'000'000'000ull;
  if (variant == "rt16")
    return run<lob::rt_engine<rt_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
  if (variant == "rt16_nolook")
    return run<lob::rt_engine<rt_policy_twin>>(prefix, variant, blk, true, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
  if (variant == "classic")
    return run<lob::classic_engine<classic_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
  if (variant == "rt16_blocks_nolook")
    return run<lob::rt_engine<rt_policy_blocks_nolook>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
  if (variant == "classic_blocks_nolook")
    return run<lob::classic_engine<classic_policy_blocks_nolook>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
  fprintf(stderr, "unknown variant '%s'\n", variant.c_str());
  return 2;
}
