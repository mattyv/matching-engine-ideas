// replay_twin: the C++ twin of rattle/replay. It runs exactly the loop the Rattle benchmark runs, over the C++ engines,
// so the two languages are timed the same way and their results can be compared by hash.
//
//   replay_twin PREFIX variant=rt16|rt16_nolook|rt16_blocks_nolook|rt16_wide|rt32|rt32_blocks_nolook|classic|classic_blocks_nolook [from=HH:MM:SS] [to=HH:MM:SS] [blk=64] [repeat=1] [hugepages=0|1|2]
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
//   rt16_wide: rt16 with wide orders (allow_wide_orders=true, otherwise the same): an order above 65,535 lots takes a node of
//     its own. For files with such orders only; the other rt16 variants refuse such a file.
//   rt32: rt16's caps and settings with 32-bit running totals (rt32_default_policy's width): 8 orders to a node, no
//     order size limit below a u32. In blocks, with its look-ahead.
//   rt16_blocks_nolook, rt32_blocks_nolook, classic_blocks_nolook: normal blocks of blk, look-ahead distances too long to ever run.
// The engines are built with the caps of the Rattle engine: 4,100 levels (4,096 staggered), 2^20 nodes, 2^20 tickets, merge delay 8,
// look-ahead 8 and 4, 32 generation bits, and no wide nodes (a resting order is at most 65,535 lots).
// Memory: mlock=1 (default) locks all memory with mlockall once the first timed pass's engine is built; mlock=2 locks before
// the file is loaded; mlock=0 does not lock. A failed lock stops the run. repeat above 1 needs mlock=0 or 2.
// hugepages=1 (default): after each timed pass's engine is built, before the lock and the warm-up, the process's memory is
// moved onto reserved 2 MiB pages (clock/huge_pages.c), carrying on with a note if that fails (the pool runs out);
// hugepages=2 stops then; hugepages=0 does not move. repeat above 1 needs hugepages=0, as in the Rattle replay.
//
// The hash (both languages): per fill and per result a few multiplies, added into a running sum, so it is cheap and
// does not make the loop wait on a long chain.
//
// One engine per program: several engines in one program change how the compiler inlines each of them. A timed build
// names its variant, -DTWIN_VARIANT=rt16 (or any other name above), holds only that engine, and refuses every other
// variant=. Only the check build (-DREPLAY_TWIN_STATS), which is never timed, holds them all.
//
// Build: see rattle/replay/run.sh. Timing is not done on the machine this was written on.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <time.h>

#include "../clock/huge_pages.h"

#include "lob/classic/engine.hpp"
#include "lob/rt/engine.hpp"

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// Which variants this program holds: TWIN_HAS(name) in an #if.
#define TWIN_ID_rt16 1
#define TWIN_ID_rt16_nolook 2
#define TWIN_ID_rt16_blocks_nolook 3
#define TWIN_ID_rt16_wide 4
#define TWIN_ID_rt32 5
#define TWIN_ID_rt32_blocks_nolook 6
#define TWIN_ID_classic 7
#define TWIN_ID_classic_blocks_nolook 8
#define TWIN_PASTE(a, b) a##b
#define TWIN_ID(name) TWIN_PASTE(TWIN_ID_, name)
#define TWIN_TEXT_OF(name) #name
#define TWIN_TEXT(name) TWIN_TEXT_OF(name)
#if defined(TWIN_VARIANT)
#if TWIN_ID(TWIN_VARIANT) == 0
#error "TWIN_VARIANT is not the name of a variant"
#endif
#define TWIN_HAS(name) (TWIN_ID(TWIN_VARIANT) == TWIN_ID(name))
constexpr const char* only_variant = TWIN_TEXT(TWIN_VARIANT);
#elif defined(REPLAY_TWIN_STATS)
#define TWIN_HAS(name) 1
constexpr const char* only_variant = nullptr;
#else
#error "build with -DTWIN_VARIANT=<variant> (or -DREPLAY_TWIN_STATS for the check build)"
#endif

// The files use a ladder of 4,096 levels; 4,100 staggers the books' level tables, so that the same price in different
// books does not fall in the same cache set (lob::staggered_levels). main.rs has the same number.
constexpr std::uint32_t file_levels = 4096;
struct rt_policy_twin : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(file_levels);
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
// rt16 that takes orders above 65,535 lots (each in a node of its own), for the "big sizes" workload.
struct rt16_wide_policy_twin : rt_policy_twin {
  static constexpr bool allow_wide_orders = true;
};
// rt32: the twin's caps with 32-bit totals. Everything else, the look-ahead distances among it, is what
// rt32_default_policy has (it inherits rt16's).
struct rt32_policy_twin : rt_policy_twin {
  // 4,100 levels, as rt_policy_twin, and not staggered_levels(file_levels, 32) = 4,098, though a level entry is 32 bytes
  // here: with 500 instruments, whose buy and sell tables run in opposite directions, 4,098 packs the busy lines into
  // half of the L2 sets.
  static constexpr std::uint32_t total_bits = lob::rt32_default_policy::total_bits;
};
static_assert(rt32_policy_twin::lookahead_table == lob::rt32_default_policy::lookahead_table &&
              rt32_policy_twin::lookahead_node == lob::rt32_default_policy::lookahead_node &&
              rt32_policy_twin::merge_delay == lob::rt32_default_policy::merge_delay);
struct rt32_policy_blocks_nolook : rt32_policy_twin {
  static constexpr std::uint32_t lookahead_table = rt_policy_blocks_nolook::lookahead_table;
  static constexpr std::uint32_t lookahead_node = rt_policy_blocks_nolook::lookahead_node;
};
constexpr size_t blocks_nolook_max_blk = 500;
struct classic_policy_twin : lob::classic_default_policy {
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(file_levels);
  static constexpr std::size_t node_capacity = std::size_t{1} << 20;
  static constexpr std::size_t max_live_orders = std::size_t{1} << 20;
};
static_assert(lob::staggered_levels(rt_policy_twin::levels_per_book) ==
              rt_policy_twin::levels_per_book);
static_assert(lob::staggered_levels(classic_policy_twin::levels_per_book) ==
              classic_policy_twin::levels_per_book);
struct classic_policy_blocks_nolook : classic_policy_twin {
  static constexpr std::uint32_t lookahead_table = 1000;
  static constexpr std::uint32_t lookahead_node = 500;
};

// ---- latency mode (lat=1): each request timed alone ---------------------------------------------------------------
// clock=mfence uses clock_ticks_mfence() (mfence; lfence; rdtsc) for both reads; slow=NS lists up to 200 requests that
// took longer than NS, after the window.
// The clock is clock_ticks() from rattle/replay/clock/clock_ticks.c (lfence; rdtsc, out of line), which the Rattle replay
// links too: both languages read time with the same instructions. Readings are raw ticks; they become whole nanoseconds
// (ticks times a factor measured against CLOCK_MONOTONIC at the start) after the request, outside the timed region.
// Times are binned in whole nanoseconds (65,535 and above share the last bin; the maximum is kept exactly).
// The engine is called exactly as in the throughput loop (same fill and done callbacks, so the same compiled process()):
// the orders a request swept are the change in the hash's fill count, so nothing is added to the fill path.
size_t g_instruments = 1;
int g_lat = 0;
bool g_clock_mfence = false;  // clock=mfence: latency mode's reads also wait for stores to commit
u64 g_slow_ns = 0;            // slow=NS: latency mode lists the requests that took longer (0: off)
constexpr size_t lat_bins = 65536;
constexpr size_t sweep_classes = 8;  // orders swept: 0, 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+
constexpr size_t request_types = 3;

extern "C" u64 clock_ticks(void);
extern "C" u64 clock_ticks_mfence(void);
extern "C" int lock_memory(void);
extern "C" u64 page_faults_minor(void);
extern "C" u64 page_faults_major(void);
constexpr int huge_pages_off = 0, huge_pages_if_possible = 1, huge_pages_required = 2;
int g_huge_mode = huge_pages_if_possible;  // hugepages=
std::string small_page_kb() {
  const u64 kb = huge_pages_small_kb();
  return kb == HUGE_PAGES_UNKNOWN ? "unknown" : std::to_string(kb);
}
// Moves the memory built so far (the engine and the requests among it) onto reserved huge pages; false: stop the run.
// If the pool is short the requests are what stays on small pages, so the engine is on huge ones.
bool move_memory_to_huge_pages(const void* requests, size_t request_bytes) {
  if (g_huge_mode == huge_pages_off) return true;
  const int status = move_to_huge_pages(requests, request_bytes);
  if (status == 0) return true;
  const std::string cause = status == ENOMEM ? "the huge page pool ran out" : "errno " + std::to_string(status);
  const bool required = g_huge_mode == huge_pages_required;
  fprintf(stderr, "%scannot move all memory to huge pages (%s): small_kb=%s%s\n", required ? "" : "note: ", cause.c_str(),
          small_page_kb().c_str(),
          required ? "; give hugepages=1 to run with that on small pages, or 0 not to move (run.sh: HUGE=1 or 0)" : "");
  return !required;
}
// The hugepages= value, or -1 if it is none of 0, 1 and 2.
int huge_mode_of(const std::string& text) {
  if (text == "0") return huge_pages_off;
  if (text == "1") return huge_pages_if_possible;
  if (text == "2") return huge_pages_required;
  return -1;
}
int g_lock_mode = 1;  // 0 off, 1 after the first timed engine is built (default), 2 before the file is loaded
int g_lock_status = -1;  // 0 locked, errno if it failed, -1 never tried
std::string memory_report(u64 faults_minor, u64 faults_major) {
  char text[160];
  const std::string small = g_huge_mode == huge_pages_off ? "off" : small_page_kb();
  snprintf(text, sizeof text, "mlockall=%s minflt=%llu majflt=%llu hugetlb_kb=%llu small_kb=%s",
           g_lock_status == 0 ? "ok" : g_lock_status < 0 ? "off" : ("errno=" + std::to_string(g_lock_status)).c_str(),
           (unsigned long long)faults_minor, (unsigned long long)faults_major, (unsigned long long)huge_pages_total_kb(),
           small.c_str());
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
template <u64 (*read_clock)()>
void print_empty_pair(const char* clock_name) {
  constexpr int pairs = 1'000'000;
  u64 total = 0, smallest = ~0ull;
  for (int pair = 0; pair < pairs; ++pair) {
    const u64 first = read_clock();
    const u64 second = read_clock();
    total += second - first;
    smallest = std::min(smallest, second - first);
  }
  printf("LAT empty_pair clock=%s mean=%.1f min=%llu ns (mean %.1f ticks)\n", clock_name, (double)total / pairs * g_ns_per_tick,
         (unsigned long long)ticks_to_ns(smallest), (double)total / pairs);
}

// slow=NS: the first requests of the window that took longer, noted after their second clock read, printed after the window.
constexpr size_t slow_limit = 200;
struct slow_request {
  u64 index, ns, since_start_ticks;
  u32 type, swept;
};
void print_slow(const std::string& variant, const std::vector<slow_request>& slow, size_t count) {
  static const char* type_names[request_types] = {"add", "cancel", "amend"};
  for (size_t at = 0; at < count; ++at) {
    const slow_request& one = slow[at];
    printf("SLOW variant=%s index=%llu type=%s swept=%u ns=%llu since_start_us=%.1f\n", variant.c_str(), (unsigned long long)one.index,
           type_names[one.type], one.swept, (unsigned long long)one.ns, (double)one.since_start_ticks * g_ns_per_tick / 1000.0);
  }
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
  std::vector<u64>().swap(state.handle_of);  // as the Rattle replay drops it
  int status = 0;
  for (int pass = 0; pass < repeat; ++pass) {
    engine_type engine((u32)g_instruments);
    std::optional<latency_table> table;  // made before the move so that it goes to huge pages too
    if (g_lat != 0) table.emplace();
    std::vector<slow_request> slow(g_slow_ns != 0 ? slow_limit : 0);  // written here, so its pages exist before the window
    size_t slow_count = 0;
    if (!move_memory_to_huge_pages(requests.data(), requests.size() * sizeof(lob::request))) return 1;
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
      const u64 faults_minor_before = page_faults_minor(), faults_major_before = page_faults_major();
      // One copy of the loop per clock, so that it holds no test of which.
      const auto time_each_request = [&]<u64 (*read_clock)()>() {
        const u64 window_start = read_clock();
        for (size_t position = window_begin; position < window_end; ++position) {
          position_base = position;
          const u64 fills_before = timed.fill_count;
          const u64 before = read_clock();
          engine.process(std::span<const lob::request>(requests.data() + position, 1), fill, done);
          const u64 after = read_clock();
          const u32 swept = (u32)(timed.fill_count - fills_before);
          table->add(requests[position].type, sweep_class_of(swept), after - before);
          if (slow_count < slow.size() && ticks_to_ns(after - before) > g_slow_ns)
            slow[slow_count++] = {position, ticks_to_ns(after - before), before - window_start, requests[position].type, swept};
        }
      };
      if (g_clock_mfence) time_each_request.template operator()<clock_ticks_mfence>();
      else time_each_request.template operator()<clock_ticks>();
      const u64 faults_minor = page_faults_minor() - faults_minor_before, faults_major = page_faults_major() - faults_major_before;
      const bool same = timed.combined() == state.window.combined() && timed.fill_count == state.window.fill_count;
      if (!same) status = 1;
      if (g_clock_mfence) print_empty_pair<clock_ticks_mfence>("mfence;lfence;rdtsc");
      else print_empty_pair<clock_ticks>("lfence;rdtsc");
      table->print_all();
      print_slow(variant, slow, slow_count);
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

// rt16 without wide orders must never rest an order above 65,535 lots: a release build would store a wrong size. Says
// so and returns true if the file holds one. Called from main() and not from run(), so that it does not change how
// run() is compiled. A file that cannot be read is left for run() to report.
[[gnu::noinline]] static bool rests_wide_order(const std::string& prefix, const std::string& variant) {
  std::ifstream stream(prefix + ".req", std::ios::binary);
  stream.seekg(32);
  record entry;
  for (size_t position = 0; stream.read(reinterpret_cast<char*>(&entry), sizeof entry); ++position) {
    const lob::request& request = entry.request;
    const bool may_rest = request.type == (u8)lob::request_type::amend ||
                          (request.type == (u8)lob::request_type::add && request.tif == (u8)lob::time_in_force::rest);
    if (may_rest && request.qty > 65535) {
      fprintf(stderr,
              "variant %s is built without wide orders (at most 65,535 lots may rest), and request %zu of %s.req rests %u: "
              "use rt16_wide, rt32 or classic for this file\n",
              variant.c_str(), position, prefix.c_str(), request.qty);
      return true;
    }
  }
  return false;
}

int main(int argc, char** argv) {
  std::string prefix, variant = only_variant ? only_variant : "rt16", from_text = "00:00:00", to_text = "24:00:00";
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
    else if (const char* value = value_of("clock")) {
      if (std::strcmp(value, "lfence") != 0 && std::strcmp(value, "mfence") != 0) {
        fprintf(stderr, "bad clock (lfence or mfence)\n");
        return 2;
      }
      g_clock_mfence = std::strcmp(value, "mfence") == 0;
    }
    else if (const char* value = value_of("slow")) g_slow_ns = strtoull(value, nullptr, 10);
    else if (const char* value = value_of("mlock")) g_lock_mode = atoi(value);
    else if (const char* value = value_of("hugepages")) g_huge_mode = huge_mode_of(value);
    else if (argument.find('=') == std::string::npos && prefix.empty()) prefix = argument;
    else {
      fprintf(stderr, "unknown argument '%s'\n", argument.c_str());
      return 2;
    }
  }
  if (prefix.empty()) {
    fprintf(stderr, "usage: replay_twin PREFIX variant=rt16|rt16_nolook|rt16_blocks_nolook|rt16_wide|rt32|rt32_blocks_nolook|classic|classic_blocks_nolook [from=..] [to=..] [blk=64] [repeat=1] [instruments=1] [lat=0|1] [clock=lfence|mfence] [slow=NS] [mlock=0|1|2] [hugepages=0|1|2]\n");
    return 2;
  }
  if (g_huge_mode < 0) {
    fprintf(stderr, "bad hugepages (0, 1 or 2)\n");
    return 2;
  }
  if (g_huge_mode != huge_pages_off && repeat > 1) {
    fprintf(stderr, "repeat above 1 needs hugepages=0: huge pages a pass gives back partly stay mapped, so later passes would be on small pages\n");
    return 2;
  }
  if (only_variant && variant != only_variant) {
    fprintf(stderr, "this program was built for variant=%s only, not '%s'\n", only_variant, variant.c_str());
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
  if (g_huge_mode != huge_pages_off) keep_file_blocks_clear();  // before the requests and the engines are allocated
  if (g_lat != 0) calibrate_clock();
  std::ifstream meta_stream(prefix + ".meta.json");
  const std::string meta((std::istreambuf_iterator<char>(meta_stream)), std::istreambuf_iterator<char>());
  const u64 midnight_ns = number_after(meta, "midnight_utc_ns");
  const u64 first_non_snapshot = number_after(meta, "first_non_snapshot_request");
  const u64 from_ns = midnight_ns + seconds_of(from_text) * 1'000'000'000ull;
  const u64 to_ns = midnight_ns + seconds_of(to_text) * 1'000'000'000ull;
  if (variant.starts_with("rt16") && variant != "rt16_wide" && rests_wide_order(prefix, variant)) return 1;
#if TWIN_HAS(rt16)
  if (variant == "rt16")
    return run<lob::rt_engine<rt_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(rt16_nolook)
  if (variant == "rt16_nolook")
    return run<lob::rt_engine<rt_policy_twin>>(prefix, variant, blk, true, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(classic)
  if (variant == "classic")
    return run<lob::classic_engine<classic_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(rt16_blocks_nolook)
  if (variant == "rt16_blocks_nolook")
    return run<lob::rt_engine<rt_policy_blocks_nolook>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(rt16_wide)
  if (variant == "rt16_wide")
    return run<lob::rt_engine<rt16_wide_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(rt32)
  if (variant == "rt32")
    return run<lob::rt_engine<rt32_policy_twin>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(rt32_blocks_nolook)
  if (variant == "rt32_blocks_nolook")
    return run<lob::rt_engine<rt32_policy_blocks_nolook>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
#if TWIN_HAS(classic_blocks_nolook)
  if (variant == "classic_blocks_nolook")
    return run<lob::classic_engine<classic_policy_blocks_nolook>>(prefix, variant, blk, false, from_ns, to_ns, repeat, midnight_ns, first_non_snapshot);
#endif
  fprintf(stderr, "unknown variant '%s'\n", variant.c_str());
  return 2;
}
