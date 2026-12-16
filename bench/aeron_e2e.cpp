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
// it, 0 kB with it). If the call fails (the memlock limit, `ulimit -l`, is 8 MB
// here), the process prints one warning and carries on unlocked. The outcome
// is in each result line (mlockall m/p, and the matcher's AnonHugePages) and
// in the last two CSV columns.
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
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  if (sched_setaffinity(0, sizeof s, &s) != 0) {
    perror("sched_setaffinity");
    exit(1);
  }
}
static u64 minflt() {
  rusage usage;
  getrusage(RUSAGE_THREAD, &usage);
  return (u64)usage.ru_minflt;
}
#define CK(x)                                                     \
  do {                                                            \
    if ((x) < 0) {                                                \
      fprintf(stderr, "aeron: %s failed: %s\n", #x, aeron_errmsg()); \
      _exit(2);                                                   \
    }                                                             \
  } while (0)

// Map every page of this process's log-buffer mappings now (page tables are
// per process), so no first-touch fault lands inside a timed message. The
// driver already pre-touched the file's pages.
static void populate_logs(bool write) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    if (line.size() < 9 || line.find(".logbuffer") == std::string::npos)
      continue;
    unsigned long a, b;
    if (sscanf(line.c_str(), "%lx-%lx", &a, &b) != 2) continue;
    if (b - a < (1ul << 20)) continue;
    if (madvise((void*)a, b - a, write ? MADV_POPULATE_WRITE : MADV_POPULATE_READ))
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
// AnonHugePages of this process, in kB: how much of it is on huge pages.
static u64 anon_huge_kb() {
  std::ifstream smaps("/proc/self/smaps_rollup");
  std::string line;
  while (std::getline(smaps, line))
    if (line.rfind("AnonHugePages:", 0) == 0)
      return strtoull(line.c_str() + 14, nullptr, 10);
  return 0;
}

static aeron_t* start_client(const Params& P, int ccore, int ownCore) {
  pin(ccore);  // the client's conductor thread inherits this
  aeron_context_t* ctx;
  aeron_t* a;
  CK(aeron_context_init(&ctx));
  CK(aeron_context_set_dir(ctx, P.dir.c_str()));
  CK(aeron_init(&a, ctx));
  CK(aeron_start(a));
  pin(ownCore);
  return a;
}

// ---------------------------------------------------------------- matcher
template <class B>
struct MatchState {
  B* b;
  u64* ticks;
  u8* types;
  Shared* sh;
  size_t done_count = 0;  // messages processed
  bool verify;
};

template <class B>
static void on_block(void* cd, const uint8_t* buf, size_t len, int32_t,
                     int32_t) {
  auto& s = *(MatchState<B>*)cd;
  Shared& sh = *s.sh;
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
  if (s.verify)
    for (size_t frame_index = 0; frame_index < cnt; ++frame_index) {
      const uint8_t* frame = buf + frame_index * kFrame;
      if (*(const int32_t*)frame != (int32_t)kFrame ||
          *(const uint16_t*)(frame + 6) != 1)
        ++sh.badFrames;
    }
  ++sh.blocks;
  if (cnt > sh.maxBlock) sh.maxBlock = cnt;
  B& b = *s.b;
  u64* ticks = s.ticks + s.done_count;
  u8* types = s.types + s.done_count;
  const uint8_t* pl = buf + kHdr;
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
  if constexpr (std::is_same_v<B, NoopBook>) {
    // No book: read each request (so the read is not optimised away) and stamp
    // its completion, as the engines' done callback does.
    for (size_t frame_index = 0; frame_index < cnt; ++frame_index) {
      const uint8_t* frame = buf + frame_index * kFrame;
      const auto& request = *(const lob::request*)(frame + kHdr);
      b.cks += (u64)request.qty + request.price + request.type + request.side;
      stamp(frame_index, __rdtsc());
      types[frame_index] = request.type == (u8)lob::request_type::cancel  ? CANCEL
                           : request.type == (u8)lob::request_type::amend ? AMEND
                           : request.side == (u8)lob::side::buy           ? MATCH
                                                                          : ADD;
    }
    s.done_count += cnt;
    return;
  } else
  b.b.process(
      lob::strided_requests(reinterpret_cast<const std::byte*>(pl), kFrame,
                            cnt),
      [&](u32, u32 owner, u32 qty, u32, u32) {
        b.cks += mix(owner) * (u64)qty;
      },
      [&](size_t frame_index, const auto&) {
        stamp(frame_index, __rdtsc());
        const uint8_t* frame = buf + frame_index * kFrame;
        const auto& request = *(const lob::request*)(frame + kHdr);
        types[frame_index] = request.type == (u8)lob::request_type::cancel  ? CANCEL
                             : request.type == (u8)lob::request_type::amend ? AMEND
                             : request.side == (u8)B::Book::side::buy       ? MATCH
                                                                            : ADD;
      });
  s.done_count += cnt;
}

template <class B>
static void matcher_main(const Workload& w, Variant& v, Shared* sh, u64* ticks,
                         u8* types, const Params& P, int stream) {
  aeron_t* a = start_client(P, P.ccore, P.mcore);
  char uri[128];
  snprintf(uri, sizeof uri, "aeron:ipc?term-length=%s", P.term.c_str());
  aeron_async_add_subscription_t* as;
  CK(aeron_async_add_subscription(&as, a, uri, stream, nullptr, nullptr,
                                  nullptr, nullptr));
  aeron_subscription_t* sub = nullptr;
  int rc;
  while ((rc = aeron_async_add_subscription_poll(&sub, as)) == 0) {
  }
  CK(rc);
  // Engine and warm-up, directly as the load test does.
  auto bp = std::make_unique<B>(w.nBooks, v.hw + 1, true);
  B& b = *bp;
  const Msg* m = w.msgs.data();
  const u64* h = v.hnd.data();
  for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
  const size_t nTimed = w.msgs.size() - w.timedFrom;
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
  MatchState<B> st{&b, ticks, types, sh, 0, P.verify};
  sh->matcherReady.store(1, std::memory_order_release);
  const u64 f0 = minflt();
  while (st.done_count < nTimed) {
    long polled = aeron_subscription_block_poll(sub, on_block<B>, &st,
                                                kBlockFrames * kFrame);
    if (polled < 0) {
      fprintf(stderr, "block_poll: %s\n", aeron_errmsg());
      _exit(2);
    }
    if (sh->failed.load(std::memory_order_relaxed)) _exit(3);
  }
  sh->matcherFaults = minflt() - f0;
  keep(b.cks);
  sh->processed = st.done_count;
  // noop keeps no book, so it has nothing to check against the reference.
  sh->ok = std::is_same_v<B, NoopBook> ||
           (b.cks == w.refCks && b.lots() == w.refLots);
  sh->matcherDone.store(1, std::memory_order_release);
  while (!sh->producerDone.load(std::memory_order_acquire)) {
  }
  aeron_subscription_close(sub, nullptr, nullptr);
  aeron_close(a);
  _exit(0);
}

// --------------------------------------------------------------- producer
static void producer_main(const Pay* pay, size_t nTimed, double nsPerTick,
                          double rateHz, u32 burstN, Shared* sh,
                          const Params& P, int stream) {
  aeron_t* a = start_client(P, P.ccore + 1, P.pcore);
  char uri[128];
  snprintf(uri, sizeof uri, "aeron:ipc?term-length=%s", P.term.c_str());
  aeron_async_add_exclusive_publication_t* ap;
  CK(aeron_async_add_exclusive_publication(&ap, a, uri, stream));
  aeron_exclusive_publication_t* pub = nullptr;
  int rc;
  while ((rc = aeron_async_add_exclusive_publication_poll(&pub, ap)) == 0) {
  }
  CK(rc);
  populate_logs(true);
  sh->mlockProducer = lock_all_memory("producer");
  while (!sh->matcherReady.load(std::memory_order_acquire)) {
    if (sh->failed.load(std::memory_order_relaxed)) _exit(3);
  }
  while (!aeron_exclusive_publication_is_connected(pub)) {
  }
  const u32 N = burstN < 1 ? 1 : burstN;
  u64 period = (u64)(1e9 / (nsPerTick * rateHz) + 0.5);
  if (period < 1) period = 1;
  u64 bp = 0, admin = 0, notc = 0;
  const u64 f0 = minflt();
  _mm_lfence();
  const u64 t0 = __rdtsc();
  _mm_lfence();
  for (size_t index = 0; index < nTimed; ++index) {
    const u64 arr = t0 + (index / N) * (u64)N * period;
    while (__rdtsc() < arr) {
    }
    aeron_buffer_claim_t c;
    int64_t claim_result;
    bool counted = false;
    while ((claim_result = aeron_exclusive_publication_try_claim(pub, kHdr, &c)) < 0) {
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
    memcpy(c.data, &pay[index], 32);
    memcpy(c.frame_header + 24, &arr, 8);
    aeron_buffer_claim_commit(&c);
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
  aeron_close(a);
  _exit(0);
}

// ----------------------------------------------------------------- parent
struct Eng {
  std::string name;
  Variant v;
  std::vector<Pay> pay;
  void (*matcher)(const Workload&, Variant&, Shared*, u64*, u8*,
                  const Params&, int);
};

// The same requests RT16BlkT::prepare builds.
// noop has no book of its own: its requests are shaped for the rt16 book.
template <class B>
static void build_blk(Eng& engine, const Workload& w) {
  using RequestBook = typename std::conditional_t<std::is_same_v<B, NoopBook>,
                                                  RT16BlkT, B>::Book;
  const size_t timed_count = w.msgs.size() - w.timedFrom;
  engine.pay.resize(timed_count);
  const u64* handles = engine.v.hnd.data();
  const u32* books = engine.v.hbook.data();
  for (size_t index = 0; index < timed_count; ++index)
    engine.pay[index] = to_request<RequestBook>(
        w.msgs[w.timedFrom + index], handles[w.timedFrom + index],
        books[w.timedFrom + index]);
}

struct Res {
  bool ok = false;
  size_t n = 0;
  PctFull all, add, cxl, mat, amd;
  double addP50 = 0, cxlP50 = 0, matP50 = 0;
  u64 maxBlock = 0, bp = 0, admin = 0, pads = 0, bad = 0, blocks = 0;
  u64 mf = 0, pf = 0, matcherHugeKb = 0;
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
  Params P;
  if (const char* d = getenv("AERON_DIR")) P.dir = d;
  auto parse_list = [](const std::string& s, auto one) {
    using T = decltype(one(std::string()));
    std::vector<T> out;
    size_t i = 0;
    while (i <= s.size()) {
      size_t comma = s.find(',', i);
      out.push_back(one(s.substr(i, comma == std::string::npos ? comma : comma - i)));
      if (comma == std::string::npos) break;
      i = comma + 1;
    }
    return out;
  };
  auto parse_rate = [](const std::string& tok) {
    double mult = 1;
    std::string t = tok;
    if (!t.empty() && (t.back() == 'K' || t.back() == 'k')) {
      mult = 1e3;
      t.pop_back();
    } else if (!t.empty() && (t.back() == 'M' || t.back() == 'm')) {
      mult = 1e6;
      t.pop_back();
    }
    return atof(t.c_str()) * mult;
  };
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("per=", 0) == 0) perBook = (u32)atoi(a.c_str() + 4);
    else if (a.rfind("timed=", 0) == 0) timed = (size_t)atol(a.c_str() + 6);
    else if (a.rfind("csv=", 0) == 0) csvName = argv[i] + 4;
    else if (a.rfind("churn=", 0) == 0) churn = atof(a.c_str() + 6);
    else if (a.rfind("amend=", 0) == 0) amendFrac = atof(a.c_str() + 6);
    else if (a.rfind("seed=", 0) == 0) seedOff = strtoull(a.c_str() + 5, nullptr, 10);
    else if (a.rfind("only=", 0) == 0) only = a.substr(5);
    else if (a.rfind("aeron_dir=", 0) == 0) P.dir = a.substr(10);
    else if (a.rfind("term=", 0) == 0) P.term = a.substr(5);
    else if (a.rfind("hist=", 0) == 0) g_hist = atoi(a.c_str() + 5) != 0;
    else if (a.rfind("verify=", 0) == 0) P.verify = atoi(a.c_str() + 7) != 0;
    else if (a.rfind("mcore=", 0) == 0) P.mcore = atoi(a.c_str() + 6);
    else if (a.rfind("pcore=", 0) == 0) P.pcore = atoi(a.c_str() + 6);
    else if (a.rfind("ccore=", 0) == 0) P.ccore = atoi(a.c_str() + 6);
    else if (a.rfind("load=", 0) == 0) loadRates = parse_list(a.substr(5), parse_rate);
    else if (a.rfind("burst=", 0) == 0)
      bursts = parse_list(a.substr(6), [](const std::string& t) {
        return (u32)atoi(t.c_str());
      });
    else books.push_back((u32)atoi(a.c_str()));
  }
  if (books.empty()) books = {10};
  if (loadRates.empty()) loadRates = {1e6};
  {
    // Largest the term can be is 1 GiB; a run must fit in one term.
    size_t termBytes = P.term.back() == 'g' ? (size_t)atol(P.term.c_str()) << 30
                                            : (size_t)atol(P.term.c_str()) << 20;
    if (timed * kFrame + (1 << 20) > termBytes) {
      fprintf(stderr, "timed=%zu needs %zu bytes; raise term= (max 1g)\n",
              timed, timed * kFrame);
      return 1;
    }
  }
  pin(8);  // the parent only waits; keep it off the benchmark cores
  u64 tt0 = __rdtsc();
  double a0 = now_ns();
  while (now_ns() - a0 < 2e8) {
  }
  double nsPerTick = (now_ns() - a0) / (double)(__rdtsc() - tt0);
  printf("tsc %.3f GHz, %u orders per book, %zu timed messages, aeron dir %s, "
         "term %s, matcher cpu %d, producer cpu %d, conductors cpu %d/%d\n",
         1.0 / nsPerTick, perBook, timed, P.dir.c_str(), P.term.c_str(),
         P.mcore, P.pcore, P.ccore, P.ccore + 1);

  Shared* sh = (Shared*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  u64* ticks = (u64*)mmap(nullptr, timed * 8, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  u8* types = (u8*)mmap(nullptr, timed, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  FILE* csv = fopen(csvName, "w");
  fprintf(csv,
          "books,mix,variant,transport,rate,burst,ok,n,mean,p50,p90,p99,p999,"
          "p9999,max,add_p50,add_p99,add_p999,add_max,cancel_p50,cancel_p99,"
          "cancel_p999,cancel_max,match_p50,match_p99,match_p999,match_max,"
          "max_block,backpressure,admin_action,pad_blocks,bad_frames,"
          "matcher_minflt,producer_minflt,amend_p50,amend_p99,amend_p999,"
          "amend_max,mlockall_matcher,mlockall_producer,turn,clamped,worst_negative_ticks\n");
  FILE* hcsv = nullptr;
  if (g_hist) {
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
      Cfg c{nb,    perBook, mixi, 0.5, timed, churn, 99 + nb * 7 + (u64)mixi + seedOff * 1000,
            amendFrac};
      Workload w = generate(c);
      std::vector<std::unique_ptr<Eng>> engs;
      // One engine per name in only=, in the order given: that order is the
      // order the engines take turns inside each (rate, burst), so a driver
      // script can rotate it from pass to pass.
      auto add_engine = [&](auto tag) {
        using Variant_t = typename decltype(tag)::type;
        auto engine = std::make_unique<Eng>();
        bind<Variant_t>(engine->v);
        engine->matcher = matcher_main<Variant_t>;
        engine->v.rec(w);
        build_blk<Variant_t>(*engine, w);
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
      print_workload(nb, w, mixName[mixi]);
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
            pid_t mp = fork();
            if (mp == 0) {
              engine.matcher(w, engine.v, sh, ticks, types, P, st);
              _exit(0);
            }
            pid_t pp = fork();
            if (pp == 0) {
              producer_main(engine.pay.data(), timed, nsPerTick, rate, burst, sh, P,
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
            Res R;
            R.fail = bad;
            R.ok = !bad && sh->ok && engine.v.ok && sh->processed == timed &&
                   sh->badFrames == 0;
            R.n = (size_t)sh->processed;
            if (!R.ok) anyRunFailed = true;
            std::vector<u64> all, addL, cxlL, matL, amdL;
            for (size_t index = 0; index < (bad ? 0 : timed); ++index) {
              all.push_back(ticks[index]);
              (types[index] == ADD      ? addL
               : types[index] == CANCEL ? cxlL
               : types[index] == AMEND  ? amdL
                                        : matL)
                  .push_back(ticks[index]);
            }
            if (hcsv) {  // before pct_full reorders the samples
              RunHist hist;
              hist.type[0].add_ticks(all, nsPerTick);
              hist.type[1].add_ticks(addL, nsPerTick);
              hist.type[2].add_ticks(cxlL, nsPerTick);
              hist.type[3].add_ticks(matL, nsPerTick);
              hist.type[4].add_ticks(amdL, nsPerTick);
              char rateText[32], burstText[32];
              snprintf(rateText, sizeof rateText, "%.0f", rate);
              snprintf(burstText, sizeof burstText, "%u", burst);
              if (!bad)
                write_hist_rows(hcsv, nb, mixName[mixi], engine.v.name, rateText,
                                burstText, hist);
            }
            R.all = pct_full(all, nsPerTick);
            R.add = pct_full(addL, nsPerTick);
            R.cxl = pct_full(cxlL, nsPerTick);
            R.mat = pct_full(matL, nsPerTick);
            R.amd = pct_full(amdL, nsPerTick);
            R.maxBlock = sh->maxBlock;
            R.bp = sh->backPressure;
            R.admin = sh->adminAction;
            R.pads = sh->padBlocks;
            R.bad = sh->badFrames;
            R.mf = sh->matcherFaults;
            R.pf = sh->producerFaults;
            R.matcherHugeKb = sh->matcherHugeKb;
            R.mlockMatcher = sh->mlockMatcher;
            R.mlockProducer = sh->mlockProducer;
            R.clamped = sh->clampedSamples;
            R.worstNegative = sh->worstNegativeTicks;
            char matcherLock[48], producerLock[48];
            lock_status(R.mlockMatcher, matcherLock, sizeof matcherLock);
            lock_status(R.mlockProducer, producerLock, sizeof producerLock);
            printf("  %-13s aeron rate %10.0f burst %5u n %8zu %s | mean %6.1f "
                   "p50 %6.1f p90 %7.1f p99 %8.1f p999 %9.1f p9999 %10.1f max "
                   "%10.1f | add p50 %6.1f p99 %8.1f p999 %9.1f | cxl p50 %6.1f "
                   "p99 %8.1f p999 %9.1f | match p50 %6.1f p99 %8.1f p999 %9.1f "
                   "| maxblk %llu backpressure %llu admin %llu pad %llu bad "
                   "%llu minflt m %llu p %llu | mlockall m %s p %s | matcher AnonHugePages %llu kB | turn %zu clamped %llu (worst %llu ticks)\n",
                   engine.v.name, rate, burst, R.n, R.ok ? "OK" : "MISMATCH",
                   R.all.mean, R.all.p50, R.all.p90, R.all.p99, R.all.p999,
                   R.all.p9999, R.all.mx, R.add.p50, R.add.p99, R.add.p999,
                   R.cxl.p50, R.cxl.p99, R.cxl.p999, R.mat.p50, R.mat.p99,
                   R.mat.p999, (unsigned long long)R.maxBlock,
                   (unsigned long long)R.bp, (unsigned long long)R.admin,
                   (unsigned long long)R.pads, (unsigned long long)R.bad,
                   (unsigned long long)R.mf, (unsigned long long)R.pf, matcherLock,
                   producerLock, (unsigned long long)R.matcherHugeKb, turn,
                   (unsigned long long)R.clamped, (unsigned long long)R.worstNegative);
            if (!amdL.empty())
              printf("  %-13s   amend p50 %6.1f p99 %8.1f p999 %9.1f max %10.1f\n",
                     "", R.amd.p50, R.amd.p99, R.amd.p999, R.amd.mx);
            fprintf(csv,
                    "%u,%s,%s,aeron,%.0f,%u,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,"
                    "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
                    "%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
                    "%.2f,%.2f,%.2f,%.2f,%s,%s,%zu,%llu,%llu\n",
                    nb, mixName[mixi], engine.v.name, rate, burst, (int)R.ok, R.n,
                    R.all.mean, R.all.p50, R.all.p90, R.all.p99, R.all.p999,
                    R.all.p9999, R.all.mx, R.add.p50, R.add.p99, R.add.p999,
                    R.add.mx, R.cxl.p50, R.cxl.p99, R.cxl.p999, R.cxl.mx,
                    R.mat.p50, R.mat.p99, R.mat.p999, R.mat.mx,
                    (unsigned long long)R.maxBlock, (unsigned long long)R.bp,
                    (unsigned long long)R.admin, (unsigned long long)R.pads,
                    (unsigned long long)R.bad, (unsigned long long)R.mf,
                    (unsigned long long)R.pf, R.amd.p50, R.amd.p99, R.amd.p999,
                    R.amd.mx, matcherLock, producerLock, turn,
                    (unsigned long long)R.clamped,
                    (unsigned long long)R.worstNegative);
          }
    }
  fclose(csv);
  if (hcsv) fclose(hcsv);
  // Non-zero if any run failed or mismatched, so a driver script cannot mistake
  // a run where every row is ok=0 for a success.
  return anyRunFailed ? 3 : 0;
}
