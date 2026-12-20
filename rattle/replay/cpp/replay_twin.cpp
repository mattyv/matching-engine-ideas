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
//  3. The requests are patched with the real handles. A fresh engine takes the day's start untimed in blocks of
//     `blk`, then the window [begin, end) is run, timed, through process() in blocks of `blk`, hashing the same way.
//     The timed pass must reproduce the untimed window hash.
//  4. Prints one line per repeat: window requests, nanoseconds, ns per message, the hashes, and OK or MISMATCH.
//
// Other arguments: instruments=N (default 1; must equal the instruments in the file, which is checked), lat=1 (latency
// mode: every request of the window timed alone, see "latency mode" below).
// Variants (run.sh says which pairs compare with Rattle):
//   rt16, classic: rt_engine / classic_engine in blocks of blk, with their look-ahead.
//   rt16_nolook: the same rt16 fed blocks of ONE request, which switches the look-ahead off (it reaches ahead inside a block).
//   rt16_blocks_nolook, classic_blocks_nolook: normal blocks of blk, look-ahead distances too long to ever run.
// The engines are built with the caps of the Rattle engine: 4,096 levels, 2^20 nodes, 2^20 tickets, merge delay 8,
// look-ahead 8 and 4, 32 generation bits, and no wide nodes (a resting order is at most 65,535 lots).
// Memory: mlock=1 (default) locks all memory with mlockall once the first timed pass's engine is built; mlock=2 locks before
// the file is loaded; mlock=0 does not lock. A failed lock stops the run. repeat above 1 needs mlock=0 or 2.
//
// The hash (both languages): per fill and per result a few multiplies, added into a running sum, so it is cheap and
// does not make the loop wait on a long chain.
//
// Build: see rattle/replay/run.sh. Timing is not done on the machine this was written on.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <time.h>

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

// ---- latency mode (lat=1): each request timed alone ---------------------------------------------------------------
// The clock is clock_ticks() from rattle/replay/clock/clock_ticks.c (lfence; rdtsc, out of line), which the Rattle replay
// links too: both languages read time with the same instructions. Readings are raw ticks; they become whole nanoseconds
// (ticks times a factor measured against CLOCK_MONOTONIC at the start) after the request, outside the timed region.
// Times are binned in whole nanoseconds (65,535 and above share the last bin; the maximum is kept exactly).
// The engine is called exactly as in the throughput loop (same fill and done callbacks, so the same compiled process()):
// the orders a request swept are the change in the hash's fill count, so nothing is added to the fill path.
size_t g_instruments = 1;
int g_lat = 0;
constexpr size_t lat_bins = 65536;
constexpr size_t sweep_classes = 8;  // orders swept: 0, 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+
constexpr size_t request_types = 3;

extern "C" u64 clock_ticks(void);
extern "C" int lock_memory(void);
extern "C" u64 page_faults_minor(void);
extern "C" u64 page_faults_major(void);
int g_lock_mode = 1;  // 0 off, 1 after the first timed engine is built (default), 2 before the file is loaded
int g_lock_status = -1;  // 0 locked, errno if it failed, -1 never tried
std::string memory_report(u64 faults_minor, u64 faults_major) {
  char text[96];
  snprintf(text, sizeof text, "mlockall=%s minflt=%llu majflt=%llu",
           g_lock_status == 0 ? "ok" : g_lock_status < 0 ? "off" : ("errno=" + std::to_string(g_lock_status)).c_str(),
           (unsigned long long)faults_minor, (unsigned long long)faults_major);
  return text;
}
double g_ns_per_tick = 0;
u64 g_ns_multiplier = 0;  // nanoseconds per tick times 2^24, so a reading converts with one multiply and a shift
void calibrate_clock() {
  // Sleeps rather than spins, so the calibration costs almost no instructions.
  timespec start, now, pause = {0, 200'000'000};
  clock_gettime(CLOCK_MONOTONIC, &start);
  const u64 tick_start = clock_ticks();
  nanosleep(&pause, nullptr);
  const u64 tick_end = clock_ticks();
  clock_gettime(CLOCK_MONOTONIC, &now);
  g_ns_per_tick = (double)((now.tv_sec - start.tv_sec) * 1'000'000'000ll + (now.tv_nsec - start.tv_nsec)) / (double)(tick_end - tick_start);
  g_ns_multiplier = (u64)(g_ns_per_tick * 16777216.0 + 0.5);
}
inline u64 ticks_to_ns(u64 ticks) { return (ticks * g_ns_multiplier) >> 24; }  // exact for readings under 2^39 ticks (about 3 minutes)

inline size_t sweep_class_of(u32 orders_swept) {
  size_t class_index = 0;
  u32 limit = 1;
  while (orders_swept >= limit && class_index < sweep_classes - 1) {
    ++class_index;
    limit *= 2;
  }
  return class_index;
}

struct latency_table {
  std::vector<u32> bins = std::vector<u32>(request_types * sweep_classes * lat_bins, 0);
  std::vector<u64> maxima = std::vector<u64>(request_types * sweep_classes, 0);
  void add(size_t request_type, size_t sweep_class, u64 ticks) {
    const u64 nanoseconds = ticks_to_ns(ticks);
    const size_t cell = request_type * sweep_classes + sweep_class;
    ++bins[cell * lat_bins + std::min<u64>(nanoseconds, lat_bins - 1)];
    maxima[cell] = std::max(maxima[cell], nanoseconds);
  }
  // Prints one row for the cells where want(type, sweep_class) holds: count, mean, p50, p99, p99.9, max in ns.
  template <class selector>
  void print_row(const char* label, selector want) const {
    std::vector<u64> merged(lat_bins, 0);
    u64 count = 0, total = 0, maximum = 0;
    for (size_t request_type = 0; request_type < request_types; ++request_type)
      for (size_t sweep_class = 0; sweep_class < sweep_classes; ++sweep_class) {
        if (!want(request_type, sweep_class)) continue;
        const size_t cell = request_type * sweep_classes + sweep_class;
        for (size_t bin = 0; bin < lat_bins; ++bin) {
          merged[bin] += bins[cell * lat_bins + bin];
          count += bins[cell * lat_bins + bin];
          total += (u64)bins[cell * lat_bins + bin] * bin;
        }
        maximum = std::max(maximum, maxima[cell]);
      }
    if (count == 0) return;
    const auto percentile = [&](double fraction) {
      const u64 wanted = (u64)((double)count * fraction + 0.999999);
      u64 seen = 0;
      for (size_t bin = 0; bin < lat_bins; ++bin) {
        seen += merged[bin];
        if (seen >= wanted) return bin == lat_bins - 1 ? maximum : (u64)bin;
      }
      return maximum;
    };
    printf("LAT %-22s count=%llu mean=%.1f p50=%llu p99=%llu p99.9=%llu max=%llu\n", label, (unsigned long long)count,
           (double)total / (double)count, (unsigned long long)percentile(0.5), (unsigned long long)percentile(0.99),
           (unsigned long long)percentile(0.999), (unsigned long long)maximum);
  }
  void print_all() const {
    static const char* type_names[request_types] = {"add", "cancel", "amend"};
    static const char* sweep_names[sweep_classes] = {"0", "1", "2-3", "4-7", "8-15", "16-31", "32-63", "64+"};
    for (size_t request_type = 0; request_type < request_types; ++request_type) {
      char label[64];
      snprintf(label, sizeof label, "type=%s", type_names[request_type]);
      print_row(label, [&](size_t type, size_t) { return type == request_type; });
    }
    for (size_t sweep_class = 0; sweep_class < sweep_classes; ++sweep_class) {
      char label[64];
      snprintf(label, sizeof label, "swept=%s", sweep_names[sweep_class]);
      print_row(label, [&](size_t, size_t sweep) { return sweep == sweep_class; });
    }
    for (size_t request_type = 0; request_type < request_types; ++request_type)
      for (size_t sweep_class = 0; sweep_class < sweep_classes; ++sweep_class) {
        char label[64];
        snprintf(label, sizeof label, "type=%s swept=%s", type_names[request_type], sweep_names[sweep_class]);
        print_row(label, [&](size_t type, size_t sweep) { return type == request_type && sweep == sweep_class; });
      }
  }
};

// The cost of the clock itself: the ticks between two back-to-back reads, over a million pairs.
void print_empty_pair() {
  constexpr int pairs = 1'000'000;
  u64 total = 0, smallest = ~0ull;
  for (int pair = 0; pair < pairs; ++pair) {
    const u64 first = clock_ticks();
    const u64 second = clock_ticks();
    total += second - first;
    smallest = std::min(smallest, second - first);
  }
  printf("LAT empty_pair clock=lfence;rdtsc mean=%.1f min=%llu ns (mean %.1f ticks)\n", (double)total / pairs * g_ns_per_tick,
         (unsigned long long)ticks_to_ns(smallest), (double)total / pairs);
}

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
    engine_type engine((u32)g_instruments);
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
  {
    u32 highest = 0;
    for (const record& entry : records) highest = std::max(highest, entry.request.instrument);
    if ((size_t)highest + 1 != g_instruments) {
      fprintf(stderr, "the file uses %u instruments (0..%u) but instruments=%zu\n", highest + 1, highest, g_instruments);
      return 1;
    }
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
    engine_type engine((u32)g_instruments);
    if (g_lock_mode == 1 && pass == 0) {
      g_lock_status = lock_memory();
      if (g_lock_status != 0) {
        fprintf(stderr, "mlockall failed (errno %d); give mlock=0 to run with unlocked memory\n", g_lock_status);
        return 1;
      }
    }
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
    if (g_lat != 0) {
      // Every request of the window alone: process() on a block of one, the clock read before and after.
      latency_table table;
      const u64 faults_minor_before = page_faults_minor(), faults_major_before = page_faults_major();
      for (size_t position = window_begin; position < window_end; ++position) {
        position_base = position;
        const u64 fills_before = timed.fill_count;
        const u64 before = clock_ticks();
        engine.process(std::span<const lob::request>(requests.data() + position, 1), fill, done);
        const u64 after = clock_ticks();
        table.add(requests[position].type, sweep_class_of((u32)(timed.fill_count - fills_before)), after - before);
      }
      const u64 faults_minor = page_faults_minor() - faults_minor_before, faults_major = page_faults_major() - faults_major_before;
      const bool same = timed.combined() == state.window.combined() && timed.fill_count == state.window.fill_count;
      if (!same) status = 1;
      print_empty_pair();
      table.print_all();
      printf("RESULT variant=%s pass=%d requests=%zu lat=%d window_hash=%016llx day_hash=%016llx %s %s\n", variant.c_str(), pass,
             window_end - window_begin, g_lat, (unsigned long long)timed.combined(), (unsigned long long)state.day.combined(),
             same ? "OK" : "MISMATCH", memory_report(faults_minor, faults_major).c_str());
      fflush(stdout);
      continue;
    }
    const u64 faults_minor_before = page_faults_minor(), faults_major_before = page_faults_major();
    const auto started = std::chrono::steady_clock::now();
    for (size_t position = window_begin; position < window_end;) {
      const size_t block = std::min(step, window_end - position);
      position_base = position;
      engine.process(std::span<const lob::request>(requests.data() + position, block), fill, done);
      position += block;
    }
    const auto finished = std::chrono::steady_clock::now();
    const double nanoseconds = std::chrono::duration<double, std::nano>(finished - started).count();
    const u64 faults_minor = page_faults_minor() - faults_minor_before, faults_major = page_faults_major() - faults_major_before;
    const size_t window_size = window_end - window_begin;
    const bool same = timed.combined() == state.window.combined() && timed.fill_count == state.window.fill_count;
    if (!same) status = 1;
    printf("RESULT variant=%s pass=%d requests=%zu ns=%.0f ns_per_msg=%.3f fills=%llu window_hash=%016llx day_hash=%016llx %s %s\n",
           variant.c_str(), pass, window_size, nanoseconds, nanoseconds / (double)window_size, (unsigned long long)timed.fill_count,
           (unsigned long long)timed.combined(), (unsigned long long)state.day.combined(), same ? "OK" : "MISMATCH",
           memory_report(faults_minor, faults_major).c_str());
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
    else if (const char* value = value_of("instruments")) g_instruments = (size_t)atoll(value);
    else if (const char* value = value_of("lat")) g_lat = atoi(value);
    else if (const char* value = value_of("mlock")) g_lock_mode = atoi(value);
    else if (argument.find('=') == std::string::npos && prefix.empty()) prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  if (prefix.empty()) {
    fprintf(stderr, "usage: replay_twin PREFIX variant=rt16|rt16_nolook|rt16_blocks_nolook|classic|classic_blocks_nolook [from=..] [to=..] [blk=64] [repeat=1] [instruments=1] [lat=0|1] [mlock=0|1|2]\n");
    return 2;
  }
  if (variant.find("blocks_nolook") != std::string::npos && blk > blocks_nolook_max_blk) {
    fprintf(stderr, "%s needs blk <= %zu so that no block is long enough for the look-ahead\n", variant.c_str(), blocks_nolook_max_blk);
    return 2;
  }
  // Lock memory once, before the file is loaded and the engines are made (the same point as the Rattle replay).
  // mlock=2 locks now, before the file is loaded and any engine is made. The default, mlock=1, locks once the first timed
  // pass's engine is built (see run()): with MCL_FUTURE in force a new mapping is populated at once, before the pool
  // allocator's madvise for huge pages, so a pool made after the lock gets small pages.
  if (g_lock_mode == 1 && repeat > 1) {
    fprintf(stderr, "repeat above 1 with mlock=1: the engines of later passes are made after the lock and lose their huge pages; use mlock=0 or repeat=1\n");
    return 2;
  }
  if (g_lock_mode == 2) {
    g_lock_status = lock_memory();
    if (g_lock_status != 0) {
      fprintf(stderr, "mlockall failed (errno %d); give mlock=0 to run with unlocked memory\n", g_lock_status);
      return 1;
    }
  }
  if (g_lat != 0) calibrate_clock();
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
