// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// aeron_e2e.cpp - end-to-end inbound latency through a real Aeron IPC stream.
//
// The in-process load test (lob_bench.cpp, load= / burst=) gives every timed
// message an arrival tick and reports completion tick minus arrival tick. Here
// the queue is real: a producer process publishes each message into an Aeron
// IPC stream at its arrival tick, and the matcher process polls the stream in
// blocks and applies them. The latency is still completion minus arrival; the
// arrival tick travels in the Aeron frame header's reserved value.
//
// Build: make e2e   (needs make aeron first). Run:
//   AERON_DIR=/dev/shm/aeron-e2e taskset -c 0-23 ./build/aeron_e2e 500 \
//     only=classicblk,rt16blk load=1M,10M burst=1,100,1000 csv=FILE
// A media driver must already be running on AERON_DIR (scripts/e2e_run.sh
// starts one on a compact core). Options as lob_bench plus aeron_dir=,
// term=BYTES (default 256m), verify=1 (check every frame header), mcore=2,
// pcore=3, ccore=6 (where the clients' conductor threads run), hist=1 (also
// write FILE.hist.csv, the whole latency histogram of each run; see lob_bench.cpp).
//
// Variants (only=LIST, default rt16blk,classicblk; engines take turns in the
// order listed): rt16blk, classicblk, rt32blk (32-bit running totals, 8 orders to a node,
// an experiment: not in the default list), and
// noop, which drains the same blocks through the same stream but keeps no book:
// it only reads each request and stamps its completion. Whatever latency noop
// shows is Aeron, the producer and the machine; the engines' extra over noop is
// the book code.
//
// Frame layout: payload 32 bytes, so every frame is 32 header + 32 payload = 64
// bytes (32-byte frame alignment) and block payloads sit at offset + 32 with
// stride 64. Block polls stop before a padding frame unless it is first; a
// padding frame appears only at a term end, which a run does not reach.
//
// Memory locking: after setup and before timing, both the matcher and the
// producer call mlockall(MCL_CURRENT | MCL_FUTURE), so every page they use is
// backed by RAM and cannot be swapped out. It must come after the engine is
// built, not at process start: with MCL_FUTURE in force, mmap populates a new
// mapping at once, before the pool allocator's madvise(MADV_HUGEPAGE) runs,
// and the pool ends up on 4 KB pages (measured: AnonHugePages 4096 kB without
// it, 0 kB with it). That concerns transparent huge pages only: a pool that
// came from the reserved pool (vm.nr_hugepages) is on 2 MiB pages however it
// is populated. If the call fails (the memlock limit, `ulimit -l`, is
// too small), the process prints one warning and carries on unlocked. The outcome
// is in each result line (mlockall m/p, and the matcher's AnonHugePages and
// HugetlbPages) and, for mlockall, in the mlockall_matcher and
// mlockall_producer CSV columns.
//
// TSC: invariant and synchronised across cores on this CPU (assumed, not
// measured here); the producer's tick and the matcher's tick are comparable.
#include <aeron/aeronc.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>

#include "lob_bench.cpp"

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#define MADV_POPULATE_WRITE 23
#endif

// One 32-byte payload per timed message: a lob::request.
using Pay = lob::request;
static_assert(sizeof(Pay) == 32);

static constexpr size_t kFrame = 64, kHdr = 32;
static constexpr size_t kBlockFrames = 64;

struct Shared {
  std::atomic<int> matcherReady, matcherDone, producerDone;
  std::atomic<int> failed;
  int ok;
  u64 maxBlock, padBlocks, badFrames, blocks;
  u64 backPressure, adminAction, notConnected;
  u64 matcherFaults, producerFaults;
  u64 processed;
  // errno of mlockall in each process; 0 = locked. Set before ready/timing.
  int mlockMatcher, mlockProducer;
  u64 matcherHugeKb;  // AnonHugePages of the matcher after setup
  u64 matcherHugetlbKb;  // HugetlbPages of the matcher after setup
  // Completion stamps that came out before their frame's arrival tick (the
  // CPU read the clock a few ticks ahead of the frame, or the two cores' TSCs
  // differ a little). Each is recorded as 0 ticks and counted here; the worst
  // one says how far ahead of arrival the clock was read, in ticks.
  u64 clampedSamples, worstNegativeTicks;
};
struct Params {
  std::string dir = "/dev/shm/aeron-e2e";
  std::string term = "256m";
  bool verify = false;
  int mcore = 2, pcore = 3, ccore = 6;
};

static void pin(int cpu) {
  cpu_set_t cpuSet;
  CPU_ZERO(&cpuSet);
  CPU_SET(cpu, &cpuSet);
  if (sched_setaffinity(0, sizeof cpuSet, &cpuSet) != 0) {
    perror("sched_setaffinity");
    exit(1);
  }
}
static u64 minflt() {
  rusage usage;
  getrusage(RUSAGE_THREAD, &usage);
  return (u64)usage.ru_minflt;
}

// Reports a failed Aeron setup operation and exits the process.
static inline void check_aeron_result(int result, const char* operation) {
  if (result < 0) {
    fprintf(stderr, "aeron: %s failed: %s\n", operation, aeron_errmsg());
    _exit(2);
  }
}

// Map every page of this process's log-buffer mappings now (page tables are
// per process), so no first-touch fault lands inside a timed message. The
// driver already pre-touched the file's pages.
static void populate_logs(bool write) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    if (line.size() < 9 || line.find(".logbuffer") == std::string::npos)
      continue;
    unsigned long mappingStart, mappingEnd;
    if (sscanf(line.c_str(), "%lx-%lx", &mappingStart, &mappingEnd) != 2) continue;
    if (mappingEnd - mappingStart < (1ul << 20)) continue;
    if (madvise((void*)mappingStart, mappingEnd - mappingStart, write ? MADV_POPULATE_WRITE : MADV_POPULATE_READ))
      perror("madvise populate");
  }
}

// Locks all current and future pages of this process into RAM. Returns 0 or the
// errno. A failure is not fatal: the run proceeds, and the warning says how to
// make it work. Call it only after the large mappings have been made (see the
// top comment), and never inside the timed loop.
static int lock_all_memory(const char* who) {
  if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0) return 0;
  const int err = errno;
  fprintf(stderr,
          "warning: %s: mlockall failed (%s); continuing with unlocked memory. "
          "Raise the memlock limit (memlock in /etc/security/limits.conf, "
          "`ulimit -l` now) or give the binary CAP_IPC_LOCK.\n",
          who, strerror(err));
  return err;
}
static const char* lock_status(int err, char* buf, size_t size) {
  if (err == 0)
    snprintf(buf, size, "ok");
  else
    snprintf(buf, size, "failed (%s)", err == ENOMEM ? "ENOMEM"
                                       : err == EPERM ? "EPERM"
                                                      : strerror(err));
  return buf;
}
static aeron_t* start_client(const Params& params, int ccore, int ownCore) {
  pin(ccore);  // the client's conductor thread inherits this
  aeron_context_t* ctx;
  aeron_t* client;
  check_aeron_result(aeron_context_init(&ctx), "aeron_context_init(&ctx)");
  check_aeron_result(aeron_context_set_dir(ctx, params.dir.c_str()),
                     "aeron_context_set_dir(ctx, P.dir.c_str())");
  check_aeron_result(aeron_init(&client, ctx), "aeron_init(&a, ctx)");
  check_aeron_result(aeron_start(client), "aeron_start(a)");
  pin(ownCore);
  return client;
}

// ---------------------------------------------------------------- matcher
template <class Adapter>
struct MatchState {
  Adapter* adapter;
  u64* ticks;
  u8* types;
  Shared* sh;
  size_t done_count = 0;  // messages processed
  bool verify;
};

template <class Adapter>
static void on_block(void* cd, const uint8_t* buf, size_t len, int32_t,
                     int32_t) {
  auto& state = *(MatchState<Adapter>*)cd;
  Shared& sh = *state.sh;
  const uint16_t type0 = *(const uint16_t*)(buf + 6);
  if (type0 != 0x01) {  // padding or anything else: not payload
    ++sh.padBlocks;
    return;
  }
  const size_t cnt = len / kFrame;
  if (len % kFrame != 0 || cnt == 0 || *(const int32_t*)buf != (int32_t)kFrame) {
    ++sh.badFrames;
    return;
  }
  if (state.verify)
    for (size_t frame_index = 0; frame_index < cnt; ++frame_index) {
      const uint8_t* frame = buf + frame_index * kFrame;
      if (*(const int32_t*)frame != (int32_t)kFrame ||
          *(const uint16_t*)(frame + 6) != 1)
        ++sh.badFrames;
    }
  ++sh.blocks;
  if (cnt > sh.maxBlock) sh.maxBlock = cnt;
  Adapter& adapter = *state.adapter;
  u64* ticks = state.ticks + state.done_count;
  u8* types = state.types + state.done_count;
  const uint8_t* payload = buf + kHdr;
  // Completion minus arrival, in ticks. If the clock was read before the
  // arrival tick (see Shared::clampedSamples) the unsigned difference would
  // wrap to about 2^64, so it is counted and recorded as 0.
  auto stamp = [&](size_t frame_index, u64 now) {
    const u64 arrival = *(const u64*)(buf + frame_index * kFrame + 24);
    if (now >= arrival) {
      ticks[frame_index] = now - arrival;
    } else {
      ticks[frame_index] = 0;
      ++sh.clampedSamples;
      if (arrival - now > sh.worstNegativeTicks)
        sh.worstNegativeTicks = arrival - now;
    }
  };
  if constexpr (std::is_same_v<Adapter, NoopBook>) {
    // No book: read each request (so the read is not optimised away) and stamp
    // its completion, as the engines' done callback does.
    for (size_t frame_index = 0; frame_index < cnt; ++frame_index) {
      const uint8_t* frame = buf + frame_index * kFrame;
      const auto& request = *(const lob::request*)(frame + kHdr);
      adapter.checksum += (u64)request.qty + request.price + request.type + request.side;
      stamp(frame_index, __rdtsc());
      types[frame_index] = request.type == (u8)lob::request_type::cancel  ? CANCEL
                           : request.type == (u8)lob::request_type::amend ? AMEND
                           : request.side == (u8)lob::side::buy           ? MATCH
                                                                          : ADD;
    }
    state.done_count += cnt;
    return;
  } else
  adapter.engine.process(
      lob::strided_requests(reinterpret_cast<const std::byte*>(payload), kFrame,
                            cnt),
      [&](u32, u32 owner, u32 qty, u32, u32) {
        adapter.checksum += mix(owner) * (u64)qty;
      },
      [&](size_t frame_index, const auto&) {
        stamp(frame_index, __rdtsc());
        const uint8_t* frame = buf + frame_index * kFrame;
        const auto& request = *(const lob::request*)(frame + kHdr);
        types[frame_index] = request.type == (u8)lob::request_type::cancel  ? CANCEL
                             : request.type == (u8)lob::request_type::amend ? AMEND
                             : request.side == (u8)Adapter::Book::side::buy       ? MATCH
                                                                            : ADD;
      });
  state.done_count += cnt;
}

template <class Adapter>
static void matcher_main(const Workload& workload, Variant& variant, Shared* sh, u64* ticks,
                         u8* types, const Params& params, int stream) {
  aeron_t* client = start_client(params, params.ccore, params.mcore);
  char uri[128];
  snprintf(uri, sizeof uri, "aeron:ipc?term-length=%s", params.term.c_str());
  aeron_async_add_subscription_t* as;
  if (aeron_async_add_subscription(&as, client, uri, stream, nullptr, nullptr,
                                   nullptr, nullptr) < 0) {
    fprintf(stderr, "aeron: %s failed: %s\n",
            "aeron_async_add_subscription(&as, a, uri, stream, nullptr, nullptr, nullptr, nullptr)",
            aeron_errmsg());
    _exit(2);
  }
  aeron_subscription_t* sub = nullptr;
  int rc;
  while ((rc = aeron_async_add_subscription_poll(&sub, as)) == 0) {
  }
  if (rc < 0) {
    fprintf(stderr, "aeron: %s failed: %s\n", "rc", aeron_errmsg());
    _exit(2);
  }
  // Engine and warm-up, directly as the load test does.
  const huge_page_reading before = read_huge_pages();
  auto bp = std::make_unique<Adapter>(workload.bookCount, variant.highWater + 1, true);
  Adapter& adapter = *bp;
  if constexpr (requires { adapter.engine.table_bytes(); }) {
    warn_unless_on_huge_pages(Adapter::name(), before, read_huge_pages(),
                              adapter.engine.table_bytes());
    fflush(stdout);  // this process ends with _exit
  }
  const Message* messages = workload.messages.data();
  const u64* handles = variant.messageHandles.data();
  for (size_t messageIndex = 0; messageIndex < workload.timedFrom; ++messageIndex)
    apply(adapter, messages[messageIndex], handles[messageIndex]);
  const size_t nTimed = workload.messages.size() - workload.timedFrom;
  while (aeron_subscription_image_count(sub) < 1) {
  }
  populate_logs(false);
  // The result arrays are shared with the parent; page tables are not copied
  // across fork for shared mappings, so map them now (no fault in the timed loop).
  madvise(ticks, (nTimed * 8 + 4095) & ~4095ul, MADV_POPULATE_WRITE);
  madvise(types, (nTimed + 4095) & ~4095ul, MADV_POPULATE_WRITE);
  // Last step of setup: the pools are built on huge pages and touched, the
  // log buffers and result arrays are mapped. Lock now (see the top comment).
  sh->mlockMatcher = lock_all_memory("matcher");
  sh->matcherHugeKb = anon_huge_kb();
  sh->matcherHugetlbKb = reserved_huge_kb();
  MatchState<Adapter> st{&adapter, ticks, types, sh, 0, params.verify};
  sh->matcherReady.store(1, std::memory_order_release);
  const u64 f0 = minflt();
  while (st.done_count < nTimed) {
    long polled = aeron_subscription_block_poll(sub, on_block<Adapter>, &st,
                                                kBlockFrames * kFrame);
    if (polled < 0) {
      fprintf(stderr, "block_poll: %s\n", aeron_errmsg());
      _exit(2);
    }
    if (sh->failed.load(std::memory_order_relaxed)) _exit(3);
  }
  sh->matcherFaults = minflt() - f0;
  keep(adapter.checksum);
  sh->processed = st.done_count;
  // noop keeps no book, so it has nothing to check against the reference.
  sh->ok = std::is_same_v<Adapter, NoopBook> ||
           matches_reference(adapter, workload);
  sh->matcherDone.store(1, std::memory_order_release);
  while (!sh->producerDone.load(std::memory_order_acquire)) {
  }
  aeron_subscription_close(sub, nullptr, nullptr);
  aeron_close(client);
  _exit(0);
}

// --------------------------------------------------------------- producer
static void producer_main(const Pay* pay, size_t nTimed, double nsPerTick,
                          double rateHz, u32 burstN, Shared* sh,
                          const Params& params, int stream) {
  aeron_t* client = start_client(params, params.ccore + 1, params.pcore);
  char uri[128];
  snprintf(uri, sizeof uri, "aeron:ipc?term-length=%s", params.term.c_str());
  // Keep the setup checks in this function to preserve the producer loop's code generation.
  aeron_async_add_exclusive_publication_t* ap;
  if (aeron_async_add_exclusive_publication(&ap, client, uri, stream) < 0) {
    fprintf(stderr, "aeron: %s failed: %s\n",
            "aeron_async_add_exclusive_publication(&ap, a, uri, stream)", aeron_errmsg());
    _exit(2);
  }
  aeron_exclusive_publication_t* pub = nullptr;
  int rc;
  while ((rc = aeron_async_add_exclusive_publication_poll(&pub, ap)) == 0) {
  }
  if (rc < 0) {
    fprintf(stderr, "aeron: %s failed: %s\n", "rc", aeron_errmsg());
    _exit(2);
  }
  populate_logs(true);
  sh->mlockProducer = lock_all_memory("producer");
  while (!sh->matcherReady.load(std::memory_order_acquire)) {
    if (sh->failed.load(std::memory_order_relaxed)) _exit(3);
  }
  while (!aeron_exclusive_publication_is_connected(pub)) {
  }
  const u32 messagesPerBurst = burstN < 1 ? 1 : burstN;
  u64 period = (u64)(1e9 / (nsPerTick * rateHz) + 0.5);
  if (period < 1) period = 1;
  u64 bp = 0, admin = 0, notc = 0;
  // Read the requests once, so that a run that could not lock its memory does
  // not fault their pages in inside the loop.
  for (size_t index = 0; index < nTimed; ++index)
    (void)*reinterpret_cast<const volatile char*>(pay + index);
  const u64 f0 = minflt();
  _mm_lfence();
  const u64 t0 = __rdtsc();
  _mm_lfence();
  for (size_t index = 0; index < nTimed; ++index) {
    const u64 arrival = t0 + (index / messagesPerBurst) * (u64)messagesPerBurst * period;
    while (__rdtsc() < arrival) {
    }
    aeron_buffer_claim_t claim;
    int64_t claim_result;
    bool counted = false;
    while ((claim_result = aeron_exclusive_publication_try_claim(pub, kHdr, &claim)) < 0) {
      if (claim_result == AERON_PUBLICATION_BACK_PRESSURED) {
        if (!counted) ++bp;
        counted = true;
      } else if (claim_result == AERON_PUBLICATION_ADMIN_ACTION) {
        ++admin;
      } else if (claim_result == AERON_PUBLICATION_NOT_CONNECTED) {
        ++notc;
      } else {
        fprintf(stderr, "try_claim: %lld\n", (long long)claim_result);
        sh->failed.store(1);
        _exit(2);
      }
    }
    memcpy(claim.data, &pay[index], 32);
    memcpy(claim.frame_header + 24, &arrival, 8);
    aeron_buffer_claim_commit(&claim);
  }
  sh->producerFaults = minflt() - f0;
  sh->backPressure = bp;
  sh->adminAction = admin;
  sh->notConnected = notc;
  while (!sh->matcherDone.load(std::memory_order_acquire)) {
    if (sh->failed.load(std::memory_order_relaxed)) _exit(3);
  }
  sh->producerDone.store(1, std::memory_order_release);
  aeron_exclusive_publication_close(pub, nullptr, nullptr);
  aeron_close(client);
  _exit(0);
}


// ------------------------------------------------------------ shared arrays
// An array the parent and both children share: huge pages from the reserved
// pool if it has room, otherwise ordinary pages. `reserved` says which.
static void* map_shared_array(size_t bytes, bool& reserved) {
  constexpr int shared = MAP_SHARED | MAP_ANONYMOUS;
  constexpr int access = PROT_READ | PROT_WRITE;
  void* memory = mmap(nullptr, lob::detail::rounded_to_huge_pages(bytes), access,
                      shared | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  reserved = memory != MAP_FAILED;
  if (!reserved) memory = mmap(nullptr, bytes, access, shared, -1, 0);
  if (memory == MAP_FAILED) {
    perror("mmap of a shared array");
    exit(1);
  }
  return memory;
}
static const char* pages_of(bool reserved) {
  return reserved ? "reserved huge pages" : "ordinary pages (no room in the reserved pool)";
}
static void unmap_shared_array(void* memory, size_t bytes, bool reserved) {
  munmap(memory, reserved ? lob::detail::rounded_to_huge_pages(bytes) : bytes);
}

// ----------------------------------------------------------------- parent
struct Eng {
  std::string name;
  Variant variant;
  // The producer's requests, one per timed message, in a shared mapping so that
  // they can be on reserved huge pages without the children copying them.
  std::span<Pay> pay;
  bool payReserved = false;
  Eng() = default;
  Eng(const Eng&) = delete;
  Eng& operator=(const Eng&) = delete;
  ~Eng() {
    if (!pay.empty()) unmap_shared_array(pay.data(), pay.size_bytes(), payReserved);
  }
  void (*matcher)(const Workload&, Variant&, Shared*, u64*, u8*,
                  const Params&, int);
};

// The same requests RT16BlkT::prepare builds.
// noop has no book of its own: its requests are shaped for the rt16 book.
template <class Adapter>
static void build_blk(Eng& engine, const Workload& workload) {
  using RequestBook = typename std::conditional_t<std::is_same_v<Adapter, NoopBook>,
                                                  RT16BlkT, Adapter>::Book;
  const size_t timed_count = workload.messages.size() - workload.timedFrom;
  engine.pay = {static_cast<Pay*>(map_shared_array(timed_count * sizeof(Pay), engine.payReserved)),
                timed_count};
  const u64* handles = engine.variant.messageHandles.data();
  const u32* books = engine.variant.messageBooks.data();
  for (size_t index = 0; index < timed_count; ++index)
    engine.pay[index] = to_request<RequestBook>(
        workload.messages[workload.timedFrom + index], handles[workload.timedFrom + index],
        books[workload.timedFrom + index]);
  warn_unless_array_on_huge_pages(Adapter::name(), "pay (the producer's requests)",
                                  engine.pay.data(), engine.pay.size_bytes());
}

struct Res {
  bool ok = false;
  size_t messageCount = 0;
  PctFull all, add, cxl, mat, amd;
  double addP50 = 0, cxlP50 = 0, matP50 = 0;
  u64 maxBlock = 0, bp = 0, admin = 0, pads = 0, bad = 0, blocks = 0;
  u64 mf = 0, pf = 0, matcherHugeKb = 0, matcherHugetlbKb = 0;
  int mlockMatcher = 0, mlockProducer = 0;
  u64 clamped = 0, worstNegative = 0;
  bool fail = false;
};

int main(int argc, char** argv) {
  std::vector<u32> books;
  u32 perBook = 10000;
  size_t timed = 2000000;
  const char* csvName = "e2e.csv";
  std::string only = "rt16blk,classicblk";  // noop too, by name
  double churn = 2.0, amendFrac = 0;
  u64 seedOff = 0;  // seed=N: a different workload draw; 0 = the historical one
  std::vector<double> loadRates;
  std::vector<u32> bursts{1};
  Params params;
  if (const char* directory = getenv("AERON_DIR")) params.dir = directory;
  // This setup stays local because the producer loop is inlined into main.
  auto parse_list = [](const std::string& list, auto parseOne) {
    using ParsedValue = decltype(parseOne(std::string()));
    std::vector<ParsedValue> out;
    size_t index = 0;
    while (index <= list.size()) {
      size_t comma = list.find(',', index);
      out.push_back(parseOne(list.substr(index, comma == std::string::npos ? comma : comma - index)));
      if (comma == std::string::npos) break;
      index = comma + 1;
    }
    return out;
  };
  auto parse_rate = [](const std::string& token) {
    double mult = 1;
    std::string text = token;
    if (!text.empty() && (text.back() == 'K' || text.back() == 'k')) {
      mult = 1e3;
      text.pop_back();
    } else if (!text.empty() && (text.back() == 'M' || text.back() == 'm')) {
      mult = 1e6;
      text.pop_back();
    }
    return atof(text.c_str()) * mult;
  };
  // The children lock all their memory after fork, which copies every writable
  // private page; a copy from the reserved pool can fail. So the generated
  // input stays in ordinary memory here. No timed loop reads it: the matcher
  // takes its requests from the Aeron log.
  g_inputMemory = std::pmr::new_delete_resource();
  for (int index = 1; index < argc; ++index) {
    std::string argument = argv[index];
    if (argument.rfind("per=", 0) == 0) perBook = (u32)atoi(argument.c_str() + 4);
    else if (argument.rfind("timed=", 0) == 0) timed = (size_t)atol(argument.c_str() + 6);
    else if (argument.rfind("csv=", 0) == 0) csvName = argv[index] + 4;
    else if (argument.rfind("churn=", 0) == 0) churn = atof(argument.c_str() + 6);
    else if (argument.rfind("amend=", 0) == 0) amendFrac = atof(argument.c_str() + 6);
    else if (argument.rfind("seed=", 0) == 0) seedOff = strtoull(argument.c_str() + 5, nullptr, 10);
    else if (argument.rfind("only=", 0) == 0) only = argument.substr(5);
    else if (argument.rfind("aeron_dir=", 0) == 0) params.dir = argument.substr(10);
    else if (argument.rfind("term=", 0) == 0) params.term = argument.substr(5);
    else if (argument.rfind("hist=", 0) == 0) g_collectHistograms = atoi(argument.c_str() + 5) != 0;
    else if (argument.rfind("verify=", 0) == 0) params.verify = atoi(argument.c_str() + 7) != 0;
    else if (argument.rfind("mcore=", 0) == 0) params.mcore = atoi(argument.c_str() + 6);
    else if (argument.rfind("pcore=", 0) == 0) params.pcore = atoi(argument.c_str() + 6);
    else if (argument.rfind("ccore=", 0) == 0) params.ccore = atoi(argument.c_str() + 6);
    else if (argument.rfind("load=", 0) == 0) loadRates = parse_list(argument.substr(5), parse_rate);
    else if (argument.rfind("burst=", 0) == 0)
      bursts = parse_list(argument.substr(6), [](const std::string& text) {
        return (u32)atoi(text.c_str());
      });
    else books.push_back(book_count_or_exit(argument.c_str()));
  }
  if (timed == 0) {
    fprintf(stderr, "timed= must be a whole number of messages above 0\n");
    return 2;
  }
  if (books.empty()) books = {10};
  if (loadRates.empty()) loadRates = {1e6};
  {
    // Largest the term can be is 1 GiB; a run must fit in one term.
    size_t termBytes = params.term.back() == 'g' ? (size_t)atol(params.term.c_str()) << 30
                                            : (size_t)atol(params.term.c_str()) << 20;
    if (timed * kFrame + (1 << 20) > termBytes) {
      fprintf(stderr, "timed=%zu needs %zu bytes; raise term= (max 1g)\n",
              timed, timed * kFrame);
      return 1;
    }
  }
  pin(8);  // the parent only waits; keep it off the benchmark cores
  u64 calibrationTick = __rdtsc();
  double calibrationStart = now_ns();
  constexpr double calibrationNs = 2e8;
  while (now_ns() - calibrationStart < calibrationNs) {
  }
  double nsPerTick = (now_ns() - calibrationStart) / (double)(__rdtsc() - calibrationTick);
  printf("tsc %.3f GHz, %u orders per book, %zu timed messages, aeron dir %s, "
         "term %s, matcher cpu %d, producer cpu %d, conductors cpu %d/%d\n",
         1.0 / nsPerTick, perBook, timed, params.dir.c_str(), params.term.c_str(),
         params.mcore, params.pcore, params.ccore, params.ccore + 1);

  Shared* sh = (Shared*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  bool ticksReserved = false, typesReserved = false;
  u64* ticks = (u64*)map_shared_array(timed * 8, ticksReserved);
  u8* types = (u8*)map_shared_array(timed, typesReserved);
  printf("shared result arrays: ticks on %s, types on %s\n", pages_of(ticksReserved),
         pages_of(typesReserved));
  FILE* csv = fopen(csvName, "w");
  fprintf(csv,
          "books,mix,variant,transport,rate,burst,ok,n,mean,p50,p90,p99,p999,"
          "p9999,max,add_p50,add_p99,add_p999,add_max,cancel_p50,cancel_p99,"
          "cancel_p999,cancel_max,match_p50,match_p99,match_p999,match_max,"
          "max_block,backpressure,admin_action,pad_blocks,bad_frames,"
          "matcher_minflt,producer_minflt,amend_p50,amend_p99,amend_p999,"
          "amend_max,mlockall_matcher,mlockall_producer,turn,clamped,worst_negative_ticks\n");
  FILE* hcsv = nullptr;
  if (g_collectHistograms) {
    hcsv = fopen((std::string(csvName) + ".hist.csv").c_str(), "w");
    if (!hcsv) {
      perror("hist csv");
      return 1;
    }
    fputs(kHistHeader, hcsv);
  }
  bool anyRunFailed = false;
  const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  int stream = 1000 + (int)(getpid() % 20000) * 10;
  for (u32 nb : books)
    for (int mixi = 2; mixi < 4; ++mixi) {
      WorkloadConfig config{nb, perBook, static_cast<size_mix>(mixi), 0.5, timed, churn,
                            99 + nb * 7 + (u64)mixi + seedOff * 1000, amendFrac};
      Workload workload = generate(config);
      std::vector<std::unique_ptr<Eng>> engs;
      // One engine per name in only=, in the order given: that order is the
      // order the engines take turns inside each (rate, burst), so a driver
      // script can rotate it from pass to pass.
      auto add_engine = [&](auto tag) {
        using Variant_t = typename decltype(tag)::type;
        auto engine = std::make_unique<Eng>();
        bind<Variant_t>(engine->variant);
        engine->matcher = matcher_main<Variant_t>;
        engine->variant.record(workload);
        build_blk<Variant_t>(*engine, workload);
        engs.push_back(std::move(engine));
      };
      for (size_t from = 0; from <= only.size();) {
        size_t comma = only.find(',', from);
        const std::string name = only.substr(
            from, comma == std::string::npos ? std::string::npos : comma - from);
        if (name == "noop") add_engine(std::type_identity<NoopBook>{});
        else if (name == "rt16blk") add_engine(std::type_identity<RT16BlkT>{});
        else if (name == "rt32blk") add_engine(std::type_identity<RT32BlkT>{});
        else if (name == "classicblk") add_engine(std::type_identity<ClassicBlkT>{});
        else if (!name.empty()) {
          fprintf(stderr, "unknown variant %s in only=\n", name.c_str());
          return 1;
        }
        if (comma == std::string::npos) break;
        from = comma + 1;
      }
      if (engs.empty()) {
        fprintf(stderr, "no variant matches only=%s\n", only.c_str());
        return 1;
      }
      print_workload(nb, workload, mixName[mixi]);
      // Interleave engines inside each (rate, burst).
      for (double rate : loadRates)
        for (u32 burst : bursts)
          for (size_t turn = 0; turn < engs.size(); ++turn) {  // turn: position in the group
            Eng& engine = *engs[turn];
            memset((void*)sh, 0, sizeof *sh);
            memset(ticks, 0, timed * 8);
            memset(types, 0, timed);
            fflush(stdout);
            fflush(csv);
            const int st = ++stream;
            // No engine or Arena may be alive in this process here: a child
            // that writes to a private page from the reserved pool gets SIGBUS
            // if the pool has none left to copy it to.
            pid_t mp = fork();
            if (mp == 0) {
              engine.matcher(workload, engine.variant, sh, ticks, types, params, st);
              _exit(0);
            }
            pid_t pp = fork();
            if (pp == 0) {
              producer_main(engine.pay.data(), timed, nsPerTick, rate, burst, sh, params,
                            st);
              _exit(0);
            }
            double deadline =
                now_ns() + 1e9 * (120.0 + 3.0 * (double)timed / rate);
            int live = 2;
            bool bad = false;
            while (live > 0) {
              int status;
              pid_t reaped = waitpid(-1, &status, WNOHANG);
              if (reaped > 0) {
                --live;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                  bad = true;
                  sh->failed.store(1);
                }
              } else if (now_ns() > deadline) {
                fprintf(stderr, "timeout\n");
                bad = true;
                kill(mp, SIGKILL);
                kill(pp, SIGKILL);
              } else {
                usleep(20000);
              }
            }
            Res result;
            result.fail = bad;
            result.ok = !bad && sh->ok && engine.variant.ok && sh->processed == timed &&
                   sh->badFrames == 0;
            result.messageCount = (size_t)sh->processed;
            if (!result.ok) anyRunFailed = true;
            std::vector<u64> all, addL, cxlL, matL, amdL;
            for (size_t index = 0; index < (bad ? 0 : timed); ++index) {
              all.push_back(ticks[index]);
              (types[index] == ADD ? addL
                                   : types[index] == CANCEL ? cxlL
                                   : types[index] == AMEND ? amdL : matL)
                  .push_back(ticks[index]);
            }
            if (hcsv) {  // before pct_full reorders the samples
              RunHist hist;
              hist.type[hist_all].add_ticks(all, nsPerTick);
              hist.type[hist_add].add_ticks(addL, nsPerTick);
              hist.type[hist_cancel].add_ticks(cxlL, nsPerTick);
              hist.type[hist_match].add_ticks(matL, nsPerTick);
              hist.type[hist_amend].add_ticks(amdL, nsPerTick);
              char rateText[32], burstText[32];
              snprintf(rateText, sizeof rateText, "%.0f", rate);
              snprintf(burstText, sizeof burstText, "%u", burst);
              if (!bad)
                write_hist_rows(hcsv, nb, mixName[mixi], engine.variant.name, rateText,
                                burstText, hist);
            }
            result.all = pct_full(all, nsPerTick);
            result.add = pct_full(addL, nsPerTick);
            result.cxl = pct_full(cxlL, nsPerTick);
            result.mat = pct_full(matL, nsPerTick);
            result.amd = pct_full(amdL, nsPerTick);
            result.maxBlock = sh->maxBlock;
            result.bp = sh->backPressure;
            result.admin = sh->adminAction;
            result.pads = sh->padBlocks;
            result.bad = sh->badFrames;
            result.mf = sh->matcherFaults;
            result.pf = sh->producerFaults;
            result.matcherHugeKb = sh->matcherHugeKb;
            result.matcherHugetlbKb = sh->matcherHugetlbKb;
            result.mlockMatcher = sh->mlockMatcher;
            result.mlockProducer = sh->mlockProducer;
            result.clamped = sh->clampedSamples;
            result.worstNegative = sh->worstNegativeTicks;
            char matcherLock[48], producerLock[48];
            lock_status(result.mlockMatcher, matcherLock, sizeof matcherLock);
            lock_status(result.mlockProducer, producerLock, sizeof producerLock);
            printf("  %-13s aeron rate %10.0f burst %5u n %8zu %s | mean %6.1f "
                   "p50 %6.1f p90 %7.1f p99 %8.1f p999 %9.1f p9999 %10.1f max "
                   "%10.1f | add p50 %6.1f p99 %8.1f p999 %9.1f | cxl p50 %6.1f "
                   "p99 %8.1f p999 %9.1f | match p50 %6.1f p99 %8.1f p999 %9.1f "
                   "| maxblk %llu backpressure %llu admin %llu pad %llu bad "
                   "%llu minflt m %llu p %llu | mlockall m %s p %s | matcher AnonHugePages %llu kB | turn %zu clamped %llu (worst %llu ticks) | matcher HugetlbPages %llu kB\n",
                   engine.variant.name, rate, burst, result.messageCount, result.ok ? "OK" : "MISMATCH",
                   result.all.mean, result.all.p50, result.all.p90, result.all.p99, result.all.p999,
                   result.all.p9999, result.all.max, result.add.p50, result.add.p99, result.add.p999,
                   result.cxl.p50, result.cxl.p99, result.cxl.p999, result.mat.p50, result.mat.p99,
                   result.mat.p999, (unsigned long long)result.maxBlock,
                   (unsigned long long)result.bp, (unsigned long long)result.admin,
                   (unsigned long long)result.pads, (unsigned long long)result.bad,
                   (unsigned long long)result.mf, (unsigned long long)result.pf, matcherLock,
                   producerLock, (unsigned long long)result.matcherHugeKb, turn,
                   (unsigned long long)result.clamped, (unsigned long long)result.worstNegative,
                   (unsigned long long)result.matcherHugetlbKb);
            if (!amdL.empty())
              printf("  %-13s   amend p50 %6.1f p99 %8.1f p999 %9.1f max %10.1f\n",
                     "", result.amd.p50, result.amd.p99, result.amd.p999, result.amd.max);
            fprintf(csv,
                    "%u,%s,%s,aeron,%.0f,%u,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,"
                    "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
                    "%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
                    "%.2f,%.2f,%.2f,%.2f,%s,%s,%zu,%llu,%llu\n",
                    nb, mixName[mixi], engine.variant.name, rate, burst, (int)result.ok, result.messageCount,
                    result.all.mean, result.all.p50, result.all.p90, result.all.p99, result.all.p999,
                    result.all.p9999, result.all.max, result.add.p50, result.add.p99, result.add.p999,
                    result.add.max, result.cxl.p50, result.cxl.p99, result.cxl.p999, result.cxl.max,
                    result.mat.p50, result.mat.p99, result.mat.p999, result.mat.max,
                    (unsigned long long)result.maxBlock, (unsigned long long)result.bp,
                    (unsigned long long)result.admin, (unsigned long long)result.pads,
                    (unsigned long long)result.bad, (unsigned long long)result.mf,
                    (unsigned long long)result.pf, result.amd.p50, result.amd.p99, result.amd.p999,
                    result.amd.max, matcherLock, producerLock, turn,
                    (unsigned long long)result.clamped,
                    (unsigned long long)result.worstNegative);
          }
    }
  fclose(csv);
  if (hcsv) fclose(hcsv);
  // Non-zero if any run failed or mismatched, so a driver script cannot mistake
  // a run where every row is ok=0 for a success.
  return anyRunFailed ? 3 : 0;
}
