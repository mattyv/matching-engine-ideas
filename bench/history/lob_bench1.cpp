// lob_bench.cpp - compare order book layouts on synthetic flow.
// Variants: noop (harness floor), classic (price ladder + intrusive lists),
//           node32 (32-bit unary bitmap node, one cache line, byte tags).
// Build: g++ -O2 -march=native -std=c++20 lob_bench.cpp -o lob_bench
#include <immintrin.h>
#include <sys/mman.h>
#include <x86intrin.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <string>
#include <vector>

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu;

static inline u64 mix(u64 x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}
struct Rng {
  u64 s;
  explicit Rng(u64 seed) : s(seed * 0x9E3779B97F4A7C15ULL + 1) {}
  u64 next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
  u32 below(u32 n) { return (u32)((next() >> 32) * (u64)n >> 32); }
};

static void* big_alloc(size_t bytes, bool touch) {
  size_t sz = (bytes + (1u << 21) - 1) & ~(size_t)((1u << 21) - 1);
  if (sz == 0) sz = 1u << 21;
  void* p = aligned_alloc(1u << 21, sz);
  if (!p) {
    perror("alloc");
    exit(1);
  }
  madvise(p, sz, MADV_HUGEPAGE);
  if (touch)
    memset(p, 0, sz);
  else
    madvise(p, sz, MADV_DONTNEED), memset(p, 0, 0);
  return p;
}

enum : u32 { ADD = 0, CANCEL = 1, MATCH = 2 };
struct Msg {
  u32 type, price, qty, ext;
  u64 handle;
};

struct Level {
  u32 head, tail, total, pad;
};

struct Occ {  // one bit per price level
  std::vector<u64> w;
  void init(u32 P) { w.assign((P + 63) / 64, 0); }
  void set(u32 p) { w[p >> 6] |= 1ull << (p & 63); }
  void clr(u32 p) { w[p >> 6] &= ~(1ull << (p & 63)); }
  u32 best() const {
    for (size_t i = 0; i < w.size(); ++i)
      if (w[i]) return (u32)(i * 64 + _tzcnt_u64(w[i]));
    return NIL;
  }
};

// ---------------------------------------------------------------- noop
struct NoopBook {
  static const char* name() { return "noop"; }
  u64 cks = 0, sink = 0;
  NoopBook(u32, u32, bool) {}
  u64 add(u32 p, u32 q, u32 e) {
    sink += p + q + e;
    return 0;
  }
  void cancel(u64 h) { sink += h; }
  void match(u32 q) { sink += q; }
  u64 lots() const { return 0; }
  u32 high_water() const { return 0; }
  double bytes_per_slot() const { return 0; }
};

// ------------------------------------------------------------- classic
struct ClassicBook {
  static const char* name() { return "classic"; }
  struct Order {
    u32 next, prev, qty, level, ext, pad[3];
  };  // 32 bytes
  Order* pool;
  std::vector<Level> lv;
  Occ occ;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  ClassicBook(u32 P, u32 capacity, bool touch) : cap(capacity) {
    pool = (Order*)big_alloc((size_t)cap * sizeof(Order), touch);
    lv.assign(P, Level{NIL, NIL, 0, 0});
    occ.init(P);
  }
  ~ClassicBook() { free(pool); }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double bytes_per_slot() const { return sizeof(Order); }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = pool[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "classic pool full\n");
      exit(1);
    }
    return fresh++;
  }
  void release(u32 i) {
    pool[i].next = freeHead;
    freeHead = i;
  }
  u64 add(u32 price, u32 qty, u32 ext) {
    u32 i = alloc();
    Order& o = pool[i];
    Level& L = lv[price];
    o.qty = qty;
    o.level = price;
    o.ext = ext;
    o.next = NIL;
    o.prev = L.tail;
    if (L.tail != NIL)
      pool[L.tail].next = i;
    else {
      L.head = i;
      occ.set(price);
    }
    L.tail = i;
    L.total += qty;
    totalLots += qty;
    return i;
  }
  void unlink(u32 i, Order& o, Level& L) {
    if (o.prev != NIL)
      pool[o.prev].next = o.next;
    else
      L.head = o.next;
    if (o.next != NIL)
      pool[o.next].prev = o.prev;
    else
      L.tail = o.prev;
    if (L.head == NIL) occ.clr(o.level);
    release(i);
  }
  void cancel(u64 h) {
    u32 i = (u32)h;
    Order& o = pool[i];
    Level& L = lv[o.level];
    L.total -= o.qty;
    totalLots -= o.qty;
    unlink(i, o, L);
  }
  void match(u32 Q) {
    while (Q) {
      u32 b = occ.best();
      if (b == NIL) break;
      Level& L = lv[b];
      u32 i = L.head;
      Order& o = pool[i];
      u32 t = Q < o.qty ? Q : o.qty;
      cks += mix(o.ext) * t;
      o.qty -= t;
      L.total -= t;
      totalLots -= t;
      Q -= t;
      if (o.qty == 0) unlink(i, o, L);
    }
  }
};

// -------------------------------------------------------------- node32
// One 64-byte node holds up to 32 lots / 32 orders. bitmap: one bit per lot,
// a set bit ends an order. offset: extra lots belonging to the first order.
struct Node32Book {
  static const char* name() { return "node32"; }
  struct alignas(64) Node {
    u32 bitmap, offset, next, prev, level, freeTags;
    u8 tags[32];
    u8 pad[8];
  };
  Node* nodes;
  u32* cold;
  std::vector<Level> lv;
  Occ occ;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  Node32Book(u32 P, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == 64);
    nodes = (Node*)big_alloc((size_t)cap * sizeof(Node), touch);
    cold = (u32*)big_alloc((size_t)cap * 32 * sizeof(u32), touch);
    lv.assign(P, Level{NIL, NIL, 0, 0});
    occ.init(P);
  }
  ~Node32Book() {
    free(nodes);
    free(cold);
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double bytes_per_slot() const { return sizeof(Node); }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "node pool full\n");
      exit(1);
    }
    return fresh++;
  }
  void drop_node(u32 n, Node& N, Level& L) {
    if (N.prev != NIL)
      nodes[N.prev].next = N.next;
    else
      L.head = N.next;
    if (N.next != NIL)
      nodes[N.next].prev = N.prev;
    else
      L.tail = N.prev;
    if (L.head == NIL) occ.clr(N.level);
    N.next = freeHead;
    freeHead = n;
  }
  static inline u32 sel(u32 bm, u32 r) {
    return _tzcnt_u32(_pdep_u32(1u << r, bm));
  }

  u64 add(u32 price, u32 qty, u32 ext) {
    Level& L = lv[price];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (qty <= 32 && n != NIL) {
      Node& N = nodes[n];
      u32 used = 32 - _lzcnt_u32(N.bitmap);
      if (used + qty <= 32) {
        u32 cnt = _mm_popcnt_u32(N.bitmap);
        u32 tag = _tzcnt_u32(N.freeTags);
        N.freeTags &= N.freeTags - 1;
        N.bitmap |= 1u << (used + qty - 1);
        N.tags[cnt] = (u8)tag;
        cold[(size_t)n * 32 + tag] = ext;
        return ((u64)n << 5) | tag;
      }
    }
    u32 m = alloc();
    Node& N = nodes[m];
    if (qty <= 32) {
      N.bitmap = 1u << (qty - 1);
      N.offset = 0;
    } else {
      N.bitmap = 1u;
      N.offset = qty - 1;
    }
    N.freeTags = ~1u;
    N.tags[0] = 0;
    N.level = price;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      occ.set(price);
    }
    L.tail = m;
    cold[(size_t)m * 32] = ext;
    return (u64)m << 5;
  }

  void cancel(u64 h) {
    u32 n = (u32)(h >> 5), tag = (u32)(h & 31);
    Node& N = nodes[n];
    Level& L = lv[N.level];
    u32 cnt = _mm_popcnt_u32(N.bitmap);
    __m256i row = _mm256_loadu_si256((const __m256i*)N.tags);
    u32 hits = (u32)_mm256_movemask_epi8(
        _mm256_cmpeq_epi8(row, _mm256_set1_epi8((char)tag)));
    hits &= (cnt == 32) ? ~0u : ((1u << cnt) - 1);
    u32 r = _tzcnt_u32(hits);
    u32 end = sel(N.bitmap, r);
    u32 start = r ? sel(N.bitmap, r - 1) + 1 : 0;
    u32 qty = end - start + 1;
    if (r == 0) {
      qty += N.offset;
      N.offset = 0;
    }
    u64 bm = N.bitmap;
    u64 low = bm & ((1ull << start) - 1);
    u64 high = bm >> (end + 1);
    N.bitmap = (u32)(low | (high << start));
    const __m256i iota = _mm256_setr_epi8(
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19,
        20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31);
    __m256i sh = _mm256_loadu_si256((const __m256i*)(N.tags + 1));
    __m256i m = _mm256_cmpgt_epi8(iota, _mm256_set1_epi8((char)((int)r - 1)));
    _mm256_storeu_si256((__m256i*)N.tags, _mm256_blendv_epi8(row, sh, m));
    N.freeTags |= 1u << tag;
    L.total -= qty;
    totalLots -= qty;
    if (N.bitmap == 0) drop_node(n, N, L);
  }

  void match(u32 Q) {
    while (Q) {
      u32 b = occ.best();
      if (b == NIL) break;
      Level& L = lv[b];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = cold + (size_t)n * 32;
      if (N.offset) {
        u32 t = Q < N.offset ? Q : N.offset;
        cks += mix(cd[N.tags[0]]) * t;
        N.offset -= t;
        Q -= t;
        L.total -= t;
        totalLots -= t;
        if (!Q) break;
      }
      u32 used = 32 - _lzcnt_u32(N.bitmap);
      if (Q >= used) {
        u32 bm = N.bitmap, prev = 0, i = 0;
        while (bm) {
          u32 e = _tzcnt_u32(bm);
          cks += mix(cd[N.tags[i]]) * (u64)(e + 1 - prev);
          prev = e + 1;
          bm &= bm - 1;
          ++i;
        }
        Q -= used;
        L.total -= used;
        totalLots -= used;
        N.bitmap = 0;
        drop_node(n, N, L);
      } else {
        u32 fb = N.bitmap & ((1u << Q) - 1);
        u32 nfull = _mm_popcnt_u32(fb), prev = 0, i = 0, bm = fb;
        while (bm) {
          u32 e = _tzcnt_u32(bm);
          cks += mix(cd[N.tags[i]]) * (u64)(e + 1 - prev);
          N.freeTags |= 1u << N.tags[i];
          prev = e + 1;
          bm &= bm - 1;
          ++i;
        }
        u32 rem = Q - prev;
        if (rem) cks += mix(cd[N.tags[nfull]]) * (u64)rem;
        N.bitmap >>= Q;
        if (nfull) memmove(N.tags, N.tags + nfull, 32 - nfull);
        L.total -= Q;
        totalLots -= Q;
        Q = 0;
      }
    }
  }
};

// ------------------------------------------------------ workload + reference
struct Workload {
  std::vector<Msg> msgs;
  size_t prefill = 0;
  u32 nAdds = 0, P = 0;
  u64 refCks = 0, refLots = 0;
  size_t nAdd = 0, nCancel = 0, nMatch = 0;
};
struct Cfg {
  u32 live;
  int mix;
  double loc;
  size_t timed;
  u32 P;
  u64 seed;
};

static u32 draw_qty(Rng& r, int mix) {
  if (mix == 0) return 1;
  if (mix == 1) {
    u32 q = 1;
    while (q < 20 && r.uni() < 0.7) ++q;
    return q;
  }
  return 40 + r.below(361);
}
static u32 draw_match(Rng& r, int mix) {
  if (mix == 0) return 1 + r.below(5);
  if (mix == 1) return 1 + r.below(10);
  return 40 + r.below(361);
}

static Workload generate(const Cfg& c) {
  struct RO {
    u32 price, qty;
    bool alive;
  };
  Workload w;
  w.P = c.P;
  Rng r(c.seed);
  std::vector<RO> o;
  std::vector<std::deque<u32>> q(c.P);
  std::vector<u64> tot(c.P, 0);
  std::vector<u32> live, pos;
  std::vector<u32> recent(4096, NIL);
  u32 rc = 0;
  auto kill = [&](u32 e) {
    u32 p = pos[e], last = live.back();
    live[p] = last;
    pos[last] = p;
    live.pop_back();
    pos[e] = NIL;
    o[e].alive = false;
  };
  auto do_add = [&]() {
    double u = r.uni();
    u32 price = (u32)(c.P * u * u);
    if (price >= c.P) price = c.P - 1;
    u32 qty = draw_qty(r, c.mix), e = (u32)o.size();
    o.push_back({price, qty, true});
    q[price].push_back(e);
    tot[price] += qty;
    pos.push_back((u32)live.size());
    live.push_back(e);
    recent[rc++ & 4095] = e;
    w.msgs.push_back({ADD, price, qty, e, 0});
    w.refLots += qty;
  };
  auto do_cancel = [&]() {
    u32 e = NIL;
    if (c.loc > 0 && r.uni() < c.loc)
      for (int k = 0; k < 4 && e == NIL; ++k) {
        u32 cand = recent[r.below(4096)];
        if (cand != NIL && o[cand].alive) e = cand;
      }
    if (e == NIL) e = live[r.below((u32)live.size())];
    tot[o[e].price] -= o[e].qty;
    w.refLots -= o[e].qty;
    kill(e);
    w.msgs.push_back({CANCEL, 0, 0, e, 0});
  };
  auto do_match = [&]() {
    u32 Q = draw_match(r, c.mix);
    w.msgs.push_back({MATCH, 0, Q, 0, 0});
    for (u32 p = 0; p < c.P && Q; ++p) {
      while (tot[p] && Q) {
        u32 e = q[p].front();
        if (!o[e].alive) {
          q[p].pop_front();
          continue;
        }
        u32 t = Q < o[e].qty ? Q : o[e].qty;
        w.refCks += mix(e) * t;
        o[e].qty -= t;
        tot[p] -= t;
        w.refLots -= t;
        Q -= t;
        if (o[e].qty == 0) {
          kill(e);
          q[p].pop_front();
        }
      }
    }
  };
  while (live.size() < c.live) do_add();
  w.prefill = w.msgs.size();
  for (size_t i = 0; i < c.timed; ++i) {
    double u = r.uni();
    if (u < 0.05) {
      do_match();
      ++w.nMatch;
      continue;
    }
    double pAdd = live.size() < c.live ? 0.6 : 0.4;
    if (live.empty() || r.uni() < pAdd) {
      do_add();
      ++w.nAdd;
    } else {
      do_cancel();
      ++w.nCancel;
    }
  }
  w.nAdds = (u32)o.size();
  return w;
}

// -------------------------------------------------------------- harness
template <class B>
static inline void apply(B& b, const Msg& m) {
  switch (m.type) {
    case ADD:
      b.add(m.price, m.qty, m.ext);
      break;
    case CANCEL:
      b.cancel(m.handle);
      break;
    default:
      b.match(m.qty);
  }
}
template <class B>
static std::vector<Msg> record(const Workload& w, u32& highWater, bool& ok) {
  B b(w.P, w.nAdds + 1, false);
  std::vector<u64> h(w.nAdds);
  std::vector<Msg> ms = w.msgs;
  for (auto& m : ms) {
    if (m.type == ADD)
      h[m.ext] = b.add(m.price, m.qty, m.ext);
    else if (m.type == CANCEL) {
      m.handle = h[m.ext];
      b.cancel(m.handle);
    } else
      b.match(m.qty);
  }
  highWater = b.high_water();
  ok = std::string(B::name()) == "noop" ||
       (b.cks == w.refCks && b.lots() == w.refLots);
  return ms;
}
static double now_ns() {
  return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
template <class B>
static double timed_run(const Workload& w, const std::vector<Msg>& ms, u32 hw) {
  B b(w.P, hw + 1, true);
  const Msg* m = ms.data();
  size_t n = ms.size();
  for (size_t i = 0; i < w.prefill; ++i) apply(b, m[i]);
  double t0 = now_ns();
  for (size_t i = w.prefill; i < n; ++i) apply(b, m[i]);
  double t1 = now_ns();
  if (b.cks == 0xdeadbeef) puts("");
  return (t1 - t0) / (double)(n - w.prefill);
}
struct OpLat {
  double p50[3], p99[3];
};
template <class B>
static OpLat perop_run(const Workload& w, const std::vector<Msg>& ms, u32 hw,
                       double nsPerTick) {
  B b(w.P, hw + 1, true);
  const Msg* m = ms.data();
  size_t n = ms.size();
  for (size_t i = 0; i < w.prefill; ++i) apply(b, m[i]);
  std::vector<u32> lat[3];
  for (int k = 0; k < 3; ++k) lat[k].reserve(n - w.prefill);
  for (size_t i = w.prefill; i < n; ++i) {
    u64 t0 = __rdtsc();
    apply(b, m[i]);
    u64 t1 = __rdtsc();
    lat[m[i].type].push_back((u32)(t1 - t0));
  }
  OpLat r{};
  for (int k = 0; k < 3; ++k) {
    auto& v = lat[k];
    if (v.empty()) continue;
    size_t a = v.size() / 2, z = (size_t)(v.size() * 0.99);
    std::nth_element(v.begin(), v.begin() + a, v.end());
    r.p50[k] = v[a] * nsPerTick;
    std::nth_element(v.begin(), v.begin() + z, v.end());
    r.p99[k] = v[z] * nsPerTick;
  }
  return r;
}

// ------------------------------------------------- VM noise calibration
static double cal_cpu() {  // pure compute, no memory
  u64 x = 88172645463325252ULL;
  double t0 = now_ns();
  for (int i = 0; i < 40000000; ++i) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  double t1 = now_ns();
  if (x == 42) puts("");
  return (t1 - t0) / 40e6;
}
static u32* g_chase = nullptr;
static const u32 CHASE_N = 1u << 23;  // 32 MB
static double cal_mem() {             // dependent random loads, bigger than L2
  if (!g_chase) {
    g_chase = (u32*)big_alloc((size_t)CHASE_N * 4, true);
    std::vector<u32> perm(CHASE_N);
    for (u32 i = 0; i < CHASE_N; ++i) perm[i] = i;
    Rng r(7);
    for (u32 i = CHASE_N - 1; i > 0; --i)
      std::swap(perm[i], perm[r.below(i + 1)]);
    for (u32 i = 0; i < CHASE_N; ++i)
      g_chase[perm[i]] = perm[(i + 1) % CHASE_N];
  }
  u32 p = 0;
  double t0 = now_ns();
  for (int i = 0; i < 3000000; ++i) p = g_chase[p];
  double t1 = now_ns();
  if (p == 0xFFFFFFFF) puts("");
  return (t1 - t0) / 3e6;
}
static u64 steal_ticks() {
  std::ifstream f("/proc/stat");
  std::string cpu;
  u64 v[8] = {0};
  f >> cpu;
  for (int i = 0; i < 8; ++i) f >> v[i];
  return v[7];
}
static double med(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

int main(int argc, char** argv) {
  bool quick = argc > 1 && std::string(argv[1]) == "quick";
  u64 t0 = __rdtsc();
  double a = now_ns();
  while (now_ns() - a < 2e8) {
  }
  double nsPerTick = (now_ns() - a) / (double)(__rdtsc() - t0);
  printf("tsc %.3f GHz\n", 1.0 / nsPerTick);

  std::vector<double> calC, calM;
  u64 steal0 = steal_ticks();
  auto calibrate = [&]() {
    calC.push_back(cal_cpu());
    calM.push_back(cal_mem());
  };
  for (int i = 0; i < 5; ++i) calibrate();

  std::vector<u32> lives = quick
                               ? std::vector<u32>{1000, 20000}
                               : std::vector<u32>{1000, 20000, 200000, 2000000};
  const char* mixName[3] = {"1-lots", "small", "large"};
  const int R = 7;
  FILE* csv = fopen("results.csv", "w");
  fprintf(csv,
          "live,mix,cancel,variant,ns_min,ns_med,ns_max,add_p50,cancel_p50,"
          "match_p50,add_p99,cancel_p99,match_p99,slots,ok\n");
  for (u32 live : lives)
    for (int mixi = 0; mixi < 3; ++mixi)
      for (double loc : {0.0, 0.8}) {
        Cfg c{live, mixi,
              loc,  quick ? (size_t)400000 : (size_t)2000000,
              128,  1234 + live + mixi};
        Workload w = generate(c);
        u32 hw[3];
        bool ok[3];
        auto m0 = record<NoopBook>(w, hw[0], ok[0]);
        auto m1 = record<ClassicBook>(w, hw[1], ok[1]);
        auto m2 = record<Node32Book>(w, hw[2], ok[2]);
        std::vector<double> t[3];
        for (int rep = 0; rep < R; ++rep) {
          t[0].push_back(timed_run<NoopBook>(w, m0, hw[0]));
          t[1].push_back(timed_run<ClassicBook>(w, m1, hw[1]));
          t[2].push_back(timed_run<Node32Book>(w, m2, hw[2]));
        }
        OpLat ol[3] = {perop_run<NoopBook>(w, m0, hw[0], nsPerTick),
                       perop_run<ClassicBook>(w, m1, hw[1], nsPerTick),
                       perop_run<Node32Book>(w, m2, hw[2], nsPerTick)};
        calibrate();
        const char* nm[3] = {"noop", "classic", "node32"};
        printf(
            "\nlive=%u mix=%s cancel=%s  (adds %zu, cancels %zu, matches "
            "%zu)\n",
            live, mixName[mixi], loc > 0 ? "recent" : "uniform", w.nAdd,
            w.nCancel, w.nMatch);
        for (int k = 0; k < 3; ++k) {
          std::sort(t[k].begin(), t[k].end());
          printf(
              "  %-8s ns/msg min %6.1f med %6.1f max %6.1f | p50 add %5.0f cxl "
              "%5.0f match %5.0f | p99 add %5.0f cxl %5.0f match %5.0f | slots "
              "%u %s\n",
              nm[k], t[k][0], t[k][R / 2], t[k][R - 1], ol[k].p50[0],
              ol[k].p50[1], ol[k].p50[2], ol[k].p99[0], ol[k].p99[1],
              ol[k].p99[2], hw[k], ok[k] ? "OK" : "MISMATCH");
          fprintf(csv,
                  "%u,%s,%s,%s,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%u,"
                  "%d\n",
                  live, mixName[mixi], loc > 0 ? "recent" : "uniform", nm[k],
                  t[k][0], t[k][R / 2], t[k][R - 1], ol[k].p50[0], ol[k].p50[1],
                  ol[k].p50[2], ol[k].p99[0], ol[k].p99[1], ol[k].p99[2], hw[k],
                  (int)ok[k]);
        }
        fflush(stdout);
      }
  fclose(csv);
  for (int i = 0; i < 5; ++i) calibrate();
  auto spread = [](std::vector<double> v, const char* nm) {
    std::sort(v.begin(), v.end());
    printf(
        "noise %-4s n=%zu  min %.3f  med %.3f  max %.3f ns/op  (max/min "
        "%.2fx)\n",
        nm, v.size(), v[0], v[v.size() / 2], v.back(), v.back() / v[0]);
  };
  printf("\n");
  spread(calC, "cpu");
  spread(calM, "mem");
  printf("steal ticks during run: %llu\n",
         (unsigned long long)(steal_ticks() - steal0));
  (void)med;
  return 0;
}
