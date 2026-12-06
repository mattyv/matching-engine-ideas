// lob_bench.cpp - order book queue layouts, many books on one core.
// Measures back-to-back throughput and serialised (lfence+rdtsc) per-message
// latency, and checks every variant's fills against a reference model.
//
// Build: g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench
// Run:   ./lob_bench 1 100 500 csv=out.csv            (book counts; default set
// of variants)
//        ./lob_bench 100 only=classic,rt16t           (chosen variants)
//        ./lob_bench 100 only=all                     (every variant)
// Options: per=N orders per book (10000), timed=N timed messages (2000000),
// csv=FILE, only=LIST|all,
//          churn=X warm-up churn as a multiple of the default (2.0); raise it
//          to age every book table=live|all (all) size the ID table (loc[]) to
//          live orders instead of every order ever added -- a LIFO free list of
//          table slots, reused as orders die. load=LIST   comma-separated
//          arrival rates in messages/sec (K/M suffixes ok, e.g.
//                      1M,5M,10M,20M). Presence switches into load-test mode
//                      (below).
//          burst=LIST  comma-separated burst sizes (default 1; burst N means N
//          messages arrive
//                      together, groups spaced N/rate apart, so the average
//                      rate is unchanged).
// Also writes FILE.bins.csv: latency by message type, order size, book depth
// and queue position. Load-test mode (load=): single thread, open loop, no
// coordinated omission. Every number so far is either back-to-back throughput
// or one-message-at-a-time latency; this mode instead gives each timed message
// a fixed arrival tick from its (rate, burst) and reports completion tick minus
// arrival tick, so queueing behind a slow message (e.g. a match sweeping many
// orders) is counted. The harness spins (TSC + _mm_pause) until a message's
// arrival tick, or runs it immediately if already behind (a backlog). The
// "+pfc"/"+pfc2" look-ahead prefetches only a message that has itself already
// arrived, since a real engine cannot look past what it has received. Runs the
// throughput and serialised-latency passes only when load= is absent; the
// correctness check always runs. Writes FILE.load.csv: one row per (books, mix,
// variant, rate, burst) with overall and per-type (add/cancel/match)
// percentiles, the late-start fraction and the largest backlog. Run 6 additions
// (not in the default set): rt8, rt8t, and prefetching versions NAME+pfc
// (light) and NAME+pf (two-stage) of classic, rt16 and rt8. Merge variants (not
// in the default set): bm256m, rt16m, classicm (and their +pfc forms). On a
// cancel that leaves a node at most half full, pour its orders into a
// same-price neighbour node, so churn does not leave the book full of
// quarter-empty nodes. A moved order's handle changes, so these variants keep
// a loc[] table from external order id to current handle, read on every cancel;
// classicm pays that same table read as a fair baseline against the linked
// list. ck8, ck8m (not in the default set): the chunk-and-offset bitmap, Matt's
// unary bitmap fixed for large orders -- eight 8-bit chunks per node, each with
// its own 16-bit offset for the chunk's first order. ck8m merges on cancel
// exactly as bm256m/rt16m do (and their +pfc forms). bm256t, bm256tq, rt16tq
// (not in the default set): a level-side tail cache (bitmap+freeTags, or the
// running-totals TC+BF) so add() never reads the tail node; bm256tq/rt16tq add
// the ID table and merging. bm256i, rt16i (not in the default set): the ID
// table with merge_node never called, a control that isolates the table's cost
// from merging's. bm256d, rt16d (not in the default set): deferred merging.
// Same half/quarter/eighth trigger as bm256q/rt16q, but the trigger only
// prefetches the node's neighbours and identity line and remembers the node;
// the merge itself is attempted 8 cancels later, once those lines have arrived.
// bm256td, rt16td (not in the default set): bm256d/rt16d's deferred merging
// combined with the tail cache that bm256t/bm256tq (bitmap+freeTags) and rt16tq
// (TC+BF) have, so add() never reads the tail node even on these
// merge-with-a-table-and-ID-lookup variants. bm256ts, bm256tl (not in the
// default set, +pfc each): bm256t's tail cache with the cancel upkeep's load
// removed -- bm256ts stores to a branch-free selected address in the side array
// (SEL), bm256tl moves the cache into the level entry itself so the store lands
// on a line cancel already touches (LIN). bm256tsd, bm256tld (not in the
// default set, +pfc each): bm256ts/bm256tl combined with the ID table, merging
// and deferred merging (as bm256td is to bm256t). Needs AVX-512 (BW, VL, VBMI2)
// and BMI2 for the node variants. See docs/design.md for the layouts.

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
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu;
static const u32 P = 128;  // price levels per book

static inline u64 mix(u64 x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}
static inline void keep(u64 v) { asm volatile("" : : "r"(v) : "memory"); }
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

struct Arena {
  void* p = nullptr;
  size_t sz = 0;
  void init(size_t bytes, bool touch) {
    sz = (bytes + (1u << 21) - 1) & ~(size_t)((1u << 21) - 1);
    if (!sz) sz = 1u << 21;
    p = mmap(nullptr, sz, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
      perror("mmap");
      exit(1);
    }
    madvise(p, sz, MADV_HUGEPAGE);
    if (touch) memset(p, 0, sz);
  }
  ~Arena() {
    if (p) munmap(p, sz);
  }
};

// Set to w.nAdds (or w.nSlots, under table=live) immediately before every book
// construction (see bind<B>), so a merge variant's loc[] table (ext order id,
// or live slot -> current handle) can be sized for this workload.
static size_t g_orderIds = 0;
// table=live: g_slotOf points at the workload's slotOf[] (ext -> live table
// slot) and tix() maps an external order id through it; table=all (default)
// leaves g_slotOf null and tix() is the identity.
static const u32* g_slotOf = nullptr;
static inline u32 tix(u32 ext) { return g_slotOf ? g_slotOf[ext] : ext; }
// Set from the table= command-line option; read by the three lambdas in
// bind<B>.
static bool g_tableLive = false;
static u32 g_blk = 64;  // blk=N: cap on a process() block (rt16blk)

// AMEND (amend=F): ext names the live order; book, price and qty are its new
// price and size. Same price and a lower size reduces in place (keeps queue
// priority); anything else is cancel + re-add at the back, as
// lob::rt16_engine::amend() does. Adds are all sells, so a re-add never trades.
enum : u32 { ADD = 0, CANCEL = 1, MATCH = 2, AMEND = 3 };
struct Msg {
  u32 type, book, price, qty, ext;
};
struct Level {
  u32 head, tail, total, pad;
};
// Level32 (bm256tl, bm256tld): the TCB tail cache kept inside the level entry
// itself -- bitmap in tcBitmap, freeTags in the inherited pad field -- so
// cancel's upkeep store lands on a line cancel already touches instead of a
// separate side array. 32 bytes so two levels share one cache line.
struct alignas(32) Level32 : Level {
  u64 tcBitmap;
  u64 spare;
};
static_assert(sizeof(Level32) == 32, "Level32 must be 32 bytes");

template <class LV>
struct LadderT {  // all books' levels in one flat array; one occupancy bit per
                  // level
  std::vector<LV> lv;
  std::vector<u64> occ;
  // extra: SEL/LIN add one dummy entry past the last real level (index nBooks *
  // P) to absorb a cancel's select-address store when the cancelled-from node
  // is not the level's tail. Every other caller passes extra=0, giving the same
  // size and layout as before.
  void init(u32 nBooks, u32 extra = 0) {
    lv.assign((size_t)nBooks * P + extra, LV{NIL, NIL, 0, 0});
    occ.assign((size_t)nBooks * 2, 0);
  }
  void set(u32 g) { occ[g >> 6] |= 1ull << (g & 63); }
  void clr(u32 g) { occ[g >> 6] &= ~(1ull << (g & 63)); }
  u32 best(u32 book) const {
    u64 a = occ[(size_t)book * 2];
    if (a) return book * P + (u32)_tzcnt_u64(a);
    u64 b = occ[(size_t)book * 2 + 1];
    if (b) return book * P + 64 + (u32)_tzcnt_u64(b);
    return NIL;
  }
};
using Ladder = LadderT<Level>;

// ---------------------------------------------------------------- noop
struct NoopBook {
  static const char* name() { return "noop"; }
  u64 cks = 0;
  NoopBook(u32, u32, bool) {}
  u64 add(u32 g, u32 q, u32 e) {
    keep(g + q + e);
    return 0;
  }
  void cancel(u64 h) { keep(h); }
  u64 amend(u64 h, u32 g, u32 q) {
    keep(h + g + q);
    return h;
  }
  void match(u32 b, u32 q) { keep(b + q); }
  u64 lots() const { return 0; }
  u32 high_water() const { return 0; }
  double mb() const { return 0; }
};

// ------------------------------------------------------------- classic
// C16 (run 6): the same list with a 16-byte order. The identity moves to its
// own array, as the node designs already do, and the padding goes. Four orders
// per line instead of two.
template <bool C16, bool MAP = false>
struct ClassicT {
  static const char* name() {
    return MAP ? "classicm" : C16 ? "classic16" : "classic";
  }
  static constexpr bool MAPPED = MAP;
  struct Order32 {
    u32 next, prev, qty, level, ext, pad[3];
  };  // 32 bytes
  struct Order16 {
    u32 next, prev, qty, level;
  };  // 16 bytes
  using Order = std::conditional_t<C16, Order16, Order32>;
  Arena A, I, Aloc;
  Order* pool;
  u32* ids = nullptr;
  u32* loc = nullptr;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  ClassicT(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    A.init((size_t)cap * sizeof(Order), touch);
    pool = (Order*)A.p;
    L_.init(nBooks);
    if constexpr (C16) {
      I.init((size_t)cap * 4, touch);
      ids = (u32*)I.p;
    }
    // "classicm" (MAP): the fair baseline for the merge variants -- same
    // ext-id-to-handle table read on every cancel, same table shape, but
    // classic itself never moves an order's handle.
    if constexpr (MAP) {
      Aloc.init((size_t)g_orderIds * 4, touch);
      loc = (u32*)Aloc.p;
    }
  }
  void set_id(u32 i, Order& o, u32 ext) {
    if constexpr (C16)
      ids[i] = ext;
    else
      o.ext = ext;
  }
  u32 get_id(u32 i, const Order& o) const {
    if constexpr (C16)
      return ids[i];
    else
      return o.ext;
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (C16 ? 20.0 : 32.0) / 1e6; }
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
  u64 add(u32 g, u32 qty, u32 ext) {
    u32 i = alloc();
    Order& o = pool[i];
    Level& L = L_.lv[g];
    o.qty = qty;
    o.level = g;
    set_id(i, o, ext);
    o.next = NIL;
    o.prev = L.tail;
    if (L.tail != NIL)
      pool[L.tail].next = i;
    else {
      L.head = i;
      L_.set(g);
    }
    L.tail = i;
    L.total += qty;
    totalLots += qty;
    if constexpr (MAP) {
      u32 ti = tix(ext);
      loc[ti] = i;
      return ti;
    }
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
    if (L.head == NIL) L_.clr(o.level);
    o.next = freeHead;
    freeHead = i;
  }
  void cancel(u64 h) {
    if constexpr (MAP) h = loc[h];
    u32 i = (u32)h;
    Order& o = pool[i];
    Level& L = L_.lv[o.level];
    L.total -= o.qty;
    totalLots -= o.qty;
    unlink(i, o, L);
  }
  // Same level and no larger: reduce in place, keeping queue position.
  // Otherwise cancel and re-add at the back of g (the handle is unchanged for
  // the mapped book: tix(ext); for the plain one, alloc() hands back the slot
  // just freed).
  u64 amend(u64 h, u32 g, u32 qty) {
    u32 i = (u32)h;
    if constexpr (MAP) i = loc[h];
    Order& o = pool[i];
    if (o.level == g && qty <= o.qty) {
      const u32 d = o.qty - qty;
      o.qty = qty;
      L_.lv[g].total -= d;
      totalLots -= d;
      return h;
    }
    const u32 ext = get_id(i, o);
    cancel(h);
    return add(g, qty, ext);
  }
  // Prefetch hooks for the "+pf" variants: pf1 runs 8 messages ahead, pf2 runs
  // 4 ahead and may read what pf1 fetched to find the next line.
  void pfc(u64 h) {
    if constexpr (MAP)
      _mm_prefetch((const char*)(&loc[h]), _MM_HINT_T0);
    else
      _mm_prefetch((const char*)(&pool[(u32)h]), _MM_HINT_T0);
  }
  // "+pfc" on a mapped book also gets a second prefetch, of the node loc[h]
  // points to (see pf_hook).
  void pfc2(u64 h) {
    if constexpr (MAP) _mm_prefetch((const char*)(&pool[loc[h]]), _MM_HINT_T0);
  }
  void pf1(const Msg& m, u64 h) {
    if (m.type == CANCEL)
      _mm_prefetch((const char*)(&pool[(u32)h]), _MM_HINT_T0);
    else if (m.type == ADD)
      _mm_prefetch((const char*)(&L_.lv[m.book * P + m.price]), _MM_HINT_T0);
    else {
      u32 g = L_.best(m.book);
      if (g != NIL) _mm_prefetch((const char*)(&L_.lv[g]), _MM_HINT_T0);
    }
  }
  void pf2(const Msg& m, u64 h) {
    if (m.type == CANCEL) {
      const Order& o = pool[(u32)h];
      _mm_prefetch((const char*)(&L_.lv[o.level]), _MM_HINT_T0);
      if (o.prev != NIL)
        _mm_prefetch((const char*)(&pool[o.prev]), _MM_HINT_T0);
      if (o.next != NIL)
        _mm_prefetch((const char*)(&pool[o.next]), _MM_HINT_T0);
    } else if (m.type == ADD) {
      u32 t = L_.lv[m.book * P + m.price].tail;
      if (t != NIL) _mm_prefetch((const char*)(&pool[t]), _MM_HINT_T0);
    } else {
      u32 g = L_.best(m.book);
      if (g != NIL) {
        u32 i = L_.lv[g].head;
        if (i != NIL) _mm_prefetch((const char*)(&pool[i]), _MM_HINT_T0);
      }
    }
  }
  void match(u32 book, u32 Q) {
    while (Q) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 i = L.head;
      Order& o = pool[i];
      u32 t = Q < o.qty ? Q : o.qty;
      cks += mix(get_id(i, o)) * t;
      o.qty -= t;
      L.total -= t;
      totalLots -= t;
      Q -= t;
      if (o.qty == 0) unlink(i, o, L);
    }
  }
};
using ClassicBook = ClassicT<false>;

// -------------------------------------------------------------- node32
template <bool X>
struct Node32T {
  static constexpr u32 S = X ? 16 : 32;
  static constexpr bool MAPPED = false;
  u32* idp(u32 n) {
    if constexpr (X)
      return nodes[n].ids;
    else
      return cold + (size_t)n * 32;
  }
  static const char* name() { return X ? "node32x" : "node32"; }
  struct alignas(64) Node {
    u32 bitmap, offset, next, prev, level, freeTags;
    u8 tags[32];
    u8 pad[8];
    u32 ids[X ? 16 : 0];
  };
  Arena A, C;
  Node* nodes;
  u32* cold;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  Node32T(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == (X ? 128 : 64));
    A.init((size_t)cap * sizeof(Node), touch);
    C.init(X ? 4096 : (size_t)cap * 32 * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks);
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (X ? 128.0 : 64.0 + 128.0) / 1e6; }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "node32 pool full\n");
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
    if (L.head == NIL) L_.clr(N.level);
    N.next = freeHead;
    freeHead = n;
  }
  static inline u32 sel(u32 bm, u32 r) {
    return _tzcnt_u32(_pdep_u32(1u << r, bm));
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (qty <= 32 && n != NIL) {
      Node& N = nodes[n];
      u32 used = 32 - _lzcnt_u32(N.bitmap);
      if (used + qty <= 32 && (u32)_mm_popcnt_u32(N.bitmap) < S) {
        u32 cnt = _mm_popcnt_u32(N.bitmap), tag = _tzcnt_u32(N.freeTags);
        N.freeTags &= N.freeTags - 1;
        N.bitmap |= 1u << (used + qty - 1);
        N.tags[cnt] = (u8)tag;
        idp(n)[tag] = ext;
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
    N.freeTags = X ? 0xFFFEu : ~1u;
    N.tags[0] = 0;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    idp(m)[0] = ext;
    return (u64)m << 5;
  }
  void pfc(u64 h) {
    _mm_prefetch((const char*)(&nodes[(u32)(h >> 5)]), _MM_HINT_T0);
  }
  void cancel(u64 h) {
    u32 n = (u32)(h >> 5), tag = (u32)(h & 31);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u32 cnt = _mm_popcnt_u32(N.bitmap);
    __m256i row = _mm256_loadu_si256((const __m256i*)N.tags);
    u32 hits = (u32)_mm256_movemask_epi8(
        _mm256_cmpeq_epi8(row, _mm256_set1_epi8((char)tag)));
    hits &= (cnt == 32) ? ~0u : ((1u << cnt) - 1);
    u32 r = _tzcnt_u32(hits);
    u32 end = sel(N.bitmap, r), start = r ? sel(N.bitmap, r - 1) + 1 : 0;
    u32 qty = end - start + 1;
    if (r == 0) {
      qty += N.offset;
      N.offset = 0;
    }
    u64 bm = N.bitmap, low = bm & ((1ull << start) - 1), high = bm >> (end + 1);
    N.bitmap = (u32)(low | (high << start));
    _mm256_storeu_si256((__m256i*)N.tags,
                        _mm256_maskz_compress_epi8(~(1u << r), row));
    N.freeTags |= 1u << tag;
    L.total -= qty;
    totalLots -= qty;
    if (N.bitmap == 0) drop_node(n, N, L);
  }
  void match(u32 book, u32 Q) {
    while (Q) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = idp(n);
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
        u32 fb = N.bitmap & ((1u << Q) - 1), cnt = _mm_popcnt_u32(N.bitmap);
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
        if (nfull) memmove(N.tags, N.tags + nfull, cnt - nfull);
        L.total -= Q;
        totalLots -= Q;
        Q = 0;
      }
    }
  }
};

// ------------------------------------------------- node64h (two lines)
struct Node64HBook {
  static const char* name() { return "node64h"; }
  struct alignas(64) Node {
    u64 bitmap;
    u32 offset, next, prev, level;
    u64 freeTags;
    u8 tags[64];
    u8 pad[32];
  };
  Arena A, C;
  Node* nodes;
  u32* cold;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  Node64HBook(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == 128);
    A.init((size_t)cap * 128, touch);
    C.init((size_t)cap * 64 * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks);
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (128.0 + 256.0) / 1e6; }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "node64h pool full\n");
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
    if (L.head == NIL) L_.clr(N.level);
    N.next = freeHead;
    freeHead = n;
  }
  static inline u32 sel(u64 bm, u32 r) {
    return (u32)_tzcnt_u64(_pdep_u64(1ull << r, bm));
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (qty <= 64 && n != NIL) {
      Node& N = nodes[n];
      u32 used = 64 - (u32)_lzcnt_u64(N.bitmap);
      if (used + qty <= 64) {
        u32 cnt = (u32)_mm_popcnt_u64(N.bitmap),
            tag = (u32)_tzcnt_u64(N.freeTags);
        N.freeTags &= N.freeTags - 1;
        N.bitmap |= 1ull << (used + qty - 1);
        N.tags[cnt] = (u8)tag;
        cold[(size_t)n * 64 + tag] = ext;
        return ((u64)n << 6) | tag;
      }
    }
    u32 m = alloc();
    Node& N = nodes[m];
    if (qty <= 64) {
      N.bitmap = 1ull << (qty - 1);
      N.offset = 0;
    } else {
      N.bitmap = 1ull;
      N.offset = qty - 1;
    }
    N.freeTags = ~1ull;
    N.tags[0] = 0;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    cold[(size_t)m * 64] = ext;
    return (u64)m << 6;
  }
  void cancel(u64 h) {
    u32 n = (u32)(h >> 6), tag = (u32)(h & 63);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u32 cnt = (u32)_mm_popcnt_u64(N.bitmap), r;
    if (cnt <= 32) {  // stays inside the first cache line
      __m256i row = _mm256_loadu_si256((const __m256i*)N.tags);
      u32 hits = (u32)_mm256_movemask_epi8(
          _mm256_cmpeq_epi8(row, _mm256_set1_epi8((char)tag)));
      hits &= (cnt == 32) ? ~0u : ((1u << cnt) - 1);
      r = _tzcnt_u32(hits);
      _mm256_storeu_si256((__m256i*)N.tags,
                          _mm256_maskz_compress_epi8(~(1u << r), row));
    } else {
      __m512i row = _mm512_loadu_si512(N.tags);
      u64 hits = _mm512_cmpeq_epi8_mask(row, _mm512_set1_epi8((char)tag));
      hits &= (cnt == 64) ? ~0ull : ((1ull << cnt) - 1);
      r = (u32)_tzcnt_u64(hits);
      _mm512_storeu_si512(N.tags,
                          _mm512_maskz_compress_epi8(~(1ull << r), row));
    }
    u32 end = sel(N.bitmap, r), start = r ? sel(N.bitmap, r - 1) + 1 : 0;
    u32 qty = end - start + 1;
    if (r == 0) {
      qty += N.offset;
      N.offset = 0;
    }
    u64 bm = N.bitmap, low = bm & ((1ull << start) - 1),
        high = end == 63 ? 0 : bm >> (end + 1);
    N.bitmap = low | (high << start);
    N.freeTags |= 1ull << tag;
    L.total -= qty;
    totalLots -= qty;
    if (N.bitmap == 0) drop_node(n, N, L);
  }
  void match(u32 book, u32 Q) {
    while (Q) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = cold + (size_t)n * 64;
      if (N.offset) {
        u32 t = Q < N.offset ? Q : N.offset;
        cks += mix(cd[N.tags[0]]) * t;
        N.offset -= t;
        Q -= t;
        L.total -= t;
        totalLots -= t;
        if (!Q) break;
      }
      u32 used = 64 - (u32)_lzcnt_u64(N.bitmap);
      if (Q >= used) {
        u64 bm = N.bitmap;
        u32 prev = 0, i = 0;
        while (bm) {
          u32 e = (u32)_tzcnt_u64(bm);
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
        u64 fb = N.bitmap & ((1ull << Q) - 1), bm = fb;
        u32 cnt = (u32)_mm_popcnt_u64(N.bitmap);
        u32 nfull = (u32)_mm_popcnt_u64(fb), prev = 0, i = 0;
        while (bm) {
          u32 e = (u32)_tzcnt_u64(bm);
          cks += mix(cd[N.tags[i]]) * (u64)(e + 1 - prev);
          N.freeTags |= 1ull << N.tags[i];
          prev = e + 1;
          bm &= bm - 1;
          ++i;
        }
        u32 rem = Q - prev;
        if (rem) cks += mix(cd[N.tags[nfull]]) * (u64)rem;
        N.bitmap >>= Q;
        if (nfull) memmove(N.tags, N.tags + nfull, cnt - nfull);
        L.total -= Q;
        totalLots -= Q;
        Q = 0;
      }
    }
  }
};

// ---------------------------------------- node64p (one line, 6-bit tags)
// 64 lots, up to 60 orders. Layout: bitmap 8 | 45 bytes of 6-bit tags | 3 bytes
// level+counter | 8 bytes meta. meta: bits 0-15 offset, 16-39 next, 40-63 prev.
// lc: bits 0-17 level, 18-23 next-tag counter.
struct Node64PBook {
  static const char* name() { return "node64p"; }
  struct alignas(64) Node {
    u64 bitmap;
    u8 tg[45];
    u8 lc[3];
    u64 meta;
  };
  static const u32 NIL24 = 0xFFFFFF;
  static const u64 TAGMASK = ((1ull << 45) - 1) << 8;
  Arena A, C;
  Node* nodes;
  u32* cold;
  Ladder L_;
  u32 freeHead = NIL24, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  __m512i PERM_IN, SHIFTS, PERM_OUT, M3F;
  Node64PBook(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == 64);
    if (cap >= NIL24 || (u64)nBooks * P >= (1u << 18)) {
      fprintf(stderr, "node64p limits\n");
      exit(1);
    }
    A.init((size_t)cap * 64, touch);
    C.init((size_t)cap * 64 * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks);
    alignas(64) u8 pi[64], sh[64], po[64];
    for (int k = 0; k < 8; ++k)
      for (int b = 0; b < 8; ++b) {
        pi[8 * k + b] = b < 6 ? (u8)(8 + 6 * k + b) : 0;
        sh[8 * k + b] = (u8)(6 * b);
      }
    for (int d = 0; d < 64; ++d) {
      if (d < 8 || d >= 56) {
        po[d] = 0;
        continue;
      }
      int k = (d - 8) / 6, b = (d - 8) % 6;
      po[d] = (u8)(8 * k + (b < 3 ? b : b + 1));
    }
    PERM_IN = _mm512_load_si512(pi);
    SHIFTS = _mm512_load_si512(sh);
    PERM_OUT = _mm512_load_si512(po);
    M3F = _mm512_set1_epi8(0x3F);
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (64.0 + 256.0) / 1e6; }
  static inline u32 m_off(const Node& N) { return (u32)(N.meta & 0xFFFF); }
  static inline u32 m_next(const Node& N) {
    return (u32)((N.meta >> 16) & 0xFFFFFF);
  }
  static inline u32 m_prev(const Node& N) { return (u32)(N.meta >> 40); }
  static inline void set_off(Node& N, u32 v) {
    N.meta = (N.meta & ~0xFFFFull) | v;
  }
  static inline void set_next(Node& N, u32 v) {
    N.meta = (N.meta & ~(0xFFFFFFull << 16)) | ((u64)v << 16);
  }
  static inline void set_prev(Node& N, u32 v) {
    N.meta = (N.meta & ~(0xFFFFFFull << 40)) | ((u64)v << 40);
  }
  static inline u32 get_lc(const Node& N) {
    return (u32)N.lc[0] | ((u32)N.lc[1] << 8) | ((u32)N.lc[2] << 16);
  }
  static inline void put_lc(Node& N, u32 v) {
    N.lc[0] = (u8)v;
    N.lc[1] = (u8)(v >> 8);
    N.lc[2] = (u8)(v >> 16);
  }
  inline __m512i unpack(const Node& N) const {
    __m512i v = _mm512_load_si512(&N);
    return _mm512_and_si512(_mm512_multishift_epi64_epi8(
                                SHIFTS, _mm512_permutexvar_epi8(PERM_IN, v)),
                            M3F);
  }
  inline void repack(Node& N, __m512i x) const {
    __m512i y = _mm512_maddubs_epi16(x, _mm512_set1_epi16(0x4001));
    __m512i z = _mm512_madd_epi16(y, _mm512_set1_epi32(0x10000001));
    _mm512_mask_storeu_epi8(&N, TAGMASK, _mm512_permutexvar_epi8(PERM_OUT, z));
  }
  static inline void set_tag(Node& N, u32 i, u32 tag) {
    u32 o = 6 * i;
    u8* p = N.tg + (o >> 3);
    u32 s = o & 7;
    u16 v;
    memcpy(&v, p, 2);
    v = (u16)((v & ~(63u << s)) | (tag << s));
    memcpy(p, &v, 2);
  }
  u32 alloc() {
    if (freeHead != NIL24) {
      u32 i = freeHead;
      freeHead = m_next(nodes[i]);
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "node64p pool full\n");
      exit(1);
    }
    return fresh++;
  }
  void drop_node(u32 n, Node& N, Level& L, u32 g) {
    u32 pv = m_prev(N), nx = m_next(N);
    if (pv != NIL24)
      set_next(nodes[pv], nx);
    else
      L.head = nx == NIL24 ? NIL : nx;
    if (nx != NIL24)
      set_prev(nodes[nx], pv);
    else
      L.tail = pv == NIL24 ? NIL : pv;
    if (L.head == NIL) L_.clr(g);
    set_next(N, freeHead);
    freeHead = n;
  }
  static inline u32 sel(u64 bm, u32 r) {
    return (u32)_tzcnt_u64(_pdep_u64(1ull << r, bm));
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (qty <= 64 && n != NIL) {
      Node& N = nodes[n];
      u32 used = 64 - (u32)_lzcnt_u64(N.bitmap),
          cnt = (u32)_mm_popcnt_u64(N.bitmap);
      if (used + qty <= 64 && cnt < 60) {
        u32 lc = get_lc(N), cand = lc >> 18;
        __m512i t = unpack(N);
        u64 live = (1ull << cnt) - 1;
        while (_mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8((char)cand)) & live)
          cand = (cand + 1) & 63;
        put_lc(N, (lc & 0x3FFFF) | (((cand + 1) & 63) << 18));
        set_tag(N, cnt, cand);
        N.bitmap |= 1ull << (used + qty - 1);
        cold[(size_t)n * 64 + cand] = ext;
        return ((u64)n << 6) | cand;
      }
    }
    u32 m = alloc();
    Node& N = nodes[m];
    u32 off = 0;
    if (qty <= 64)
      N.bitmap = 1ull << (qty - 1);
    else {
      N.bitmap = 1ull;
      off = qty - 1;
    }
    if (off > 0xFFFF) {
      fprintf(stderr, "node64p offset overflow\n");
      exit(1);
    }
    N.meta =
        (u64)off | ((u64)NIL24 << 16) | ((u64)(n == NIL ? NIL24 : n) << 40);
    put_lc(N, g | (1u << 18));
    N.tg[0] = 0;
    if (n != NIL)
      set_next(nodes[n], m);
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    cold[(size_t)m * 64] = ext;
    return (u64)m << 6;
  }
  void cancel(u64 h) {
    u32 n = (u32)(h >> 6), tag = (u32)(h & 63);
    Node& N = nodes[n];
    u32 g = get_lc(N) & 0x3FFFF;
    Level& L = L_.lv[g];
    u32 cnt = (u32)_mm_popcnt_u64(N.bitmap);
    __m512i t = unpack(N);
    u64 hits = _mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8((char)tag)) &
               ((1ull << cnt) - 1);
    u32 r = (u32)_tzcnt_u64(hits);
    u32 end = sel(N.bitmap, r), start = r ? sel(N.bitmap, r - 1) + 1 : 0;
    u32 qty = end - start + 1;
    if (r == 0) {
      qty += m_off(N);
      set_off(N, 0);
    }
    u64 bm = N.bitmap, low = bm & ((1ull << start) - 1),
        high = end == 63 ? 0 : bm >> (end + 1);
    N.bitmap = low | (high << start);
    L.total -= qty;
    totalLots -= qty;
    if (N.bitmap == 0)
      drop_node(n, N, L, g);
    else
      repack(N, _mm512_maskz_compress_epi8(~(1ull << r), t));
  }
  void match(u32 book, u32 Q) {
    while (Q) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = cold + (size_t)n * 64;
      __m512i t = unpack(N);
      alignas(64) u8 tb[64];
      _mm512_store_si512(tb, t);
      u32 off = m_off(N);
      if (off) {
        u32 x = Q < off ? Q : off;
        cks += mix(cd[tb[0]]) * x;
        set_off(N, off - x);
        Q -= x;
        L.total -= x;
        totalLots -= x;
        if (!Q) break;
      }
      u32 used = 64 - (u32)_lzcnt_u64(N.bitmap);
      if (Q >= used) {
        u64 bm = N.bitmap;
        u32 prev = 0, i = 0;
        while (bm) {
          u32 e = (u32)_tzcnt_u64(bm);
          cks += mix(cd[tb[i]]) * (u64)(e + 1 - prev);
          prev = e + 1;
          bm &= bm - 1;
          ++i;
        }
        Q -= used;
        L.total -= used;
        totalLots -= used;
        N.bitmap = 0;
        drop_node(n, N, L, g);
      } else {
        u64 fb = N.bitmap & ((1ull << Q) - 1), bm = fb;
        u32 nfull = (u32)_mm_popcnt_u64(fb), prev = 0, i = 0;
        while (bm) {
          u32 e = (u32)_tzcnt_u64(bm);
          cks += mix(cd[tb[i]]) * (u64)(e + 1 - prev);
          prev = e + 1;
          bm &= bm - 1;
          ++i;
        }
        u32 rem = Q - prev;
        if (rem) cks += mix(cd[tb[nfull]]) * (u64)rem;
        N.bitmap >>= Q;
        if (nfull) repack(N, _mm512_maskz_compress_epi8(~0ull << nfull, t));
        L.total -= Q;
        totalLots -= Q;
        Q = 0;
      }
    }
  }
};

// ------------------------------------------- rt16 (running totals, u16 + tags)
// BF (run 8): the tail-cache update on cancel without a branch. "Was that the
// tail node" is close to a coin toss, and the branch cost rt8t about 2 ns per
// message before it was removed there. DEF (run 9): deferred merging. The Q
// trigger is unchanged, but it only prefetches the node's neighbours and
// identity line and remembers the node; the merge itself runs 8 cancels later,
// once those lines have arrived. Only meaningful with M and Q true.
// TK (rt16tdk): the header engine's ticket bookkeeping, for a like-for-like
// comparison with rt16blk. loc entries become {location, client} pairs, the
// node row holds the ticket instead of the client id, tickets come from a LIFO
// free list, and a fill reads the client from loc and frees the ticket, as
// rt16_engine's entry_client and release_filled do. Needs M.
template <bool X, bool TC, bool BF = false, bool M = false, bool Q = false,
          bool NOMERGE = false, bool DEF = false, bool TK = false>
struct RT16T {
  static_assert(!TK || M);
  u32* idp(u32 n) {
    if constexpr (X)
      return nodes[n].ids;
    else
      return cold + (size_t)n * 16;
  }
  static const char* name() {
    if constexpr (M) {
      if constexpr (TK) return "rt16tdk";
      if constexpr (TC && DEF) return "rt16td";
      if constexpr (TC) return "rt16tq";
      if constexpr (DEF) return "rt16d";
      return NOMERGE ? "rt16i" : (Q ? "rt16q" : "rt16m");
    }
    if constexpr (BF) return "rt16tb";
    if constexpr (X) return TC ? "rt16xt" : "rt16x";
    return TC ? "rt16t" : "rt16";
  }
  static constexpr bool MAPPED = M;
  struct alignas(64) Node {
    u32 next, prev, level;
    u16 freeTags;
    u8 cnt, pad;
    u16 cum[16];
    u8 tags[16];
    u32 ids[X ? 16 : 0];
  };
  Arena A, C, Aloc;
  Node* nodes;
  u32* cold;
  u32* loc = nullptr;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u32 tkFree = NIL, tkFresh = 0;  // TK: ticket free list and next fresh ticket
  u64 cks = 0, totalLots = 0;
  // rt16d (DEF): a ring of up to 8 pending merges, each due 8 cancels after it
  // was scheduled.
  u32 pend[8];
  u32 pendN = 0;
  RT16T(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == (X ? 128 : 64));
    A.init((size_t)cap * sizeof(Node), touch);
    C.init(X ? 4096 : (size_t)cap * 16 * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks);
    // rt16m (M): ext-id -> handle table, so a merged-away node's orders can
    // still be found by cancel.
    if constexpr (M) {
      Aloc.init((size_t)g_orderIds * (TK ? 8 : 4), touch);
      loc = (u32*)Aloc.p;
    }
    if constexpr (DEF)
      for (u32 i = 0; i < 8; ++i) pend[i] = NIL;
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * 128.0 / 1e6; }
  // The location word of loc entry t (TK: the first of a pair).
  u32& lref(u32 t) {
    if constexpr (TK)
      return loc[2 * (size_t)t];
    else
      return loc[t];
  }
  // A row entry's client id (TK: looked up through the ticket).
  u32 client(u32 rowv) {
    if constexpr (TK)
      return loc[2 * (size_t)rowv + 1];
    else
      return rowv;
  }
  u32 new_ticket(u32 ext) {
    u32 t;
    if (tkFree != NIL) {
      t = tkFree;
      tkFree = loc[2 * (size_t)t];
    } else
      t = tkFresh++;
    loc[2 * (size_t)t + 1] = ext;
    return t;
  }
  void release_ticket(u32 t) {
    if constexpr (TK) {
      loc[2 * (size_t)t] = tkFree;
      tkFree = t;
    }
  }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "rt16 pool full\n");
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
    if (L.head == NIL) L_.clr(N.level);
    if constexpr (TC)
      if (N.next == NIL && N.prev != NIL) {
        Node& Pn = nodes[N.prev];
        L.pad = ((u32)Pn.cum[Pn.cnt - 1] << 16) | Pn.freeTags;
      }
    // rt16d (DEF): mark the node dead so a deferred merge coming due later,
    // after this node has been freed (and maybe reused), can tell -- cancel's
    // own drop already leaves cnt at 0, but merge_node's drop does not, so this
    // has to live here to cover every path.
    if constexpr (DEF) N.cnt = 0;
    N.next = freeHead;
    freeHead = n;
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (n != NIL) {
      Node& N = nodes[n];
      u32 c, last, ft;
      if constexpr (TC) {
        ft = L.pad & 0xFFFFu;
        last = L.pad >> 16;
        c = 16 - (u32)_mm_popcnt_u32(ft);
      } else {
        c = N.cnt;
        last = N.cum[c - 1];
        ft = N.freeTags;
      }
      if (c < 16 && last + qty <= 65535) {
        u32 tag = _tzcnt_u32(ft);
        ft &= ft - 1;
        N.freeTags = (u16)ft;
        N.cum[c] = (u16)(last + qty);
        N.tags[c] = (u8)tag;
        N.cnt = (u8)(c + 1);
        u32 rid = ext;
        if constexpr (TK) rid = new_ticket(ext);
        idp(n)[tag] = rid;
        if constexpr (TC) L.pad = ((last + qty) << 16) | ft;
        u64 hd = ((u64)n << 4) | tag;
        if constexpr (M) {
          u32 ti = TK ? rid : tix(ext);
          lref(ti) = (u32)hd;
          return ti;
        }
        return hd;
      }
    }
    if (qty > 65535) {
      fprintf(stderr, "rt16 qty too large\n");
      exit(1);
    }
    u32 m = alloc();
    Node& N = nodes[m];
    N.cum[0] = (u16)qty;
    N.tags[0] = 0;
    N.cnt = 1;
    N.freeTags = 0xFFFE;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    u32 rid = ext;
    if constexpr (TK) rid = new_ticket(ext);
    idp(m)[0] = rid;
    if constexpr (TC) L.pad = (qty << 16) | 0xFFFEu;
    u64 hd = (u64)m << 4;
    if constexpr (M) {
      u32 ti = TK ? rid : tix(ext);
      lref(ti) = (u32)hd;
      return ti;
    }
    return hd;
  }
  void pfc(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&lref((u32)h)), _MM_HINT_T0);
    else
      _mm_prefetch((const char*)(&nodes[(u32)(h >> 4)]), _MM_HINT_T0);
  }
  void pfc2(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&nodes[lref((u32)h) >> 4]), _MM_HINT_T0);
  }
  void pf1(const Msg& m, u64 h) {
    if (m.type == CANCEL)
      _mm_prefetch((const char*)(&nodes[(u32)(h >> 4)]), _MM_HINT_T0);
    else if (m.type == ADD)
      _mm_prefetch((const char*)(&L_.lv[m.book * P + m.price]), _MM_HINT_T0);
    else {
      u32 g = L_.best(m.book);
      if (g != NIL) _mm_prefetch((const char*)(&L_.lv[g]), _MM_HINT_T0);
    }
  }
  void pf2(const Msg& m, u64 h) {
    if (m.type == CANCEL)
      _mm_prefetch((const char*)(&L_.lv[nodes[(u32)(h >> 4)].level]),
                   _MM_HINT_T0);
    else if (m.type == ADD) {
      u32 t = L_.lv[m.book * P + m.price].tail;
      if (t != NIL) _mm_prefetch((const char*)(&nodes[t]), _MM_HINT_T0);
    } else {
      u32 g = L_.best(m.book);
      if (g != NIL) {
        u32 i = L_.lv[g].head;
        if (i != NIL) {
          _mm_prefetch((const char*)(&nodes[i]), _MM_HINT_T0);
          _mm_prefetch((const char*)idp(i), _MM_HINT_T0);
        }
      }
    }
  }
  // rt16d (DEF): a merge scheduled 8 cancels ago comes due now, before a
  // cancel's or amend's own order is looked up -- that merge may move the very
  // order about to be found via loc[h].
  void run_due() {
    if constexpr (DEF) {
      u32 due = pend[pendN & 7];
      pend[pendN & 7] = NIL;
      if (due != NIL) {
        Node& D = nodes[due];
        if (D.cnt != 0 && D.cnt <= 8) merge_node(due, D, L_.lv[D.level]);
      }
    }
  }
  void cancel(u64 h) {
    run_due();
    cancel_body(h);
  }
  // As rt16_engine::amend(): same level and a lower size reduces in place
  // (queue position kept; ticks the merge ring like the header, without
  // advancing it); same size is a no-op; otherwise cancel and re-add at the
  // back of g. The re-add takes the same handle: tix(ext) for M, and for TK
  // the ticket the cancel just pushed on the LIFO free list.
  u64 amend(u64 h, u32 g, u32 qty) {
    run_due();
    u64 hd = h;
    if constexpr (M) hd = lref((u32)h);
    const u32 n = (u32)(hd >> 4), tag = (u32)(hd & 15);
    Node& N = nodes[n];
    __m128i trow = _mm_loadu_si128((const __m128i*)N.tags);
    const u32 r = _tzcnt_u32(
        (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(trow, _mm_set1_epi8((char)tag))) &
        ((1u << N.cnt) - 1));
    const u32 cur = (u32)N.cum[r] - (r ? (u32)N.cum[r - 1] : 0u);
    if (N.level == g && qty <= cur) {
      const u32 d = cur - qty;
      __m256i row = _mm256_loadu_si256((const __m256i*)N.cum);
      row = _mm256_mask_sub_epi16(row, (__mmask16)(0xFFFFu << r), row,
                                  _mm256_set1_epi16((short)d));
      _mm256_storeu_si256((__m256i*)N.cum, row);
      Level& L = L_.lv[g];
      L.total -= d;
      totalLots -= d;
      if constexpr (TC)
        if (L.tail == n) L.pad -= d << 16;
      return h;
    }
    const u32 ext = client(idp(n)[tag]);
    cancel_body(h);
    return add(g, qty, ext);
  }
  void cancel_body(u64 h) {
    if constexpr (M) {
      const u32 tk = (u32)h;
      h = lref(tk);
      release_ticket(tk);  // TK: the header engine frees the ticket on cancel
    }
    u32 n = (u32)(h >> 4), tag = (u32)(h & 15);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u32 c = N.cnt;
    __m128i trow = _mm_loadu_si128((const __m128i*)N.tags);
    u32 hits =
        (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(trow, _mm_set1_epi8((char)tag))) &
        ((1u << c) - 1);
    u32 r = _tzcnt_u32(hits);
    u32 qty = (u32)N.cum[r] - (r ? (u32)N.cum[r - 1] : 0u);
    __m256i row = _mm256_loadu_si256((const __m256i*)N.cum);
    row = _mm256_mask_sub_epi16(row, (__mmask16)(0xFFFFu << (r + 1)), row,
                                _mm256_set1_epi16((short)qty));
    _mm256_storeu_si256((__m256i*)N.cum, _mm256_maskz_compress_epi16(
                                             (__mmask16) ~(1u << r), row));
    _mm_storeu_si128((__m128i*)N.tags,
                     _mm_maskz_compress_epi8((__mmask16) ~(1u << r), trow));
    N.cnt = (u8)(c - 1);
    N.freeTags = (u16)(N.freeTags | (1u << tag));
    L.total -= qty;
    totalLots -= qty;
    if constexpr (TC && BF) {
      // The node's last total drops by qty whichever slot went, so no need to
      // look at r.
      u32 isT = (u32)(L.tail == n) & (u32)(c > 1);
      u32 np = (((L.pad >> 16) - qty) << 16) | N.freeTags;
      L.pad = (L.pad & (isT - 1)) | (np & (0u - isT));
    } else if constexpr (TC)
      if (L.tail == n && c > 1) {
        u32 last = (r == c - 1) ? (u32)N.cum[r - 1] : (L.pad >> 16) - qty;
        L.pad = (last << 16) | N.freeTags;
      }
    if (c == 1) {
      drop_node(n, N, L);
      if constexpr (DEF) ++pendN;
      return;
    }
    // rt16m only (M, no TC/BF): a cancel that leaves the node at most half full
    // tries to pour its orders into a same-price neighbour, so churn does not
    // leave the book full of quarter-empty nodes. rt16q (Q): calmer trigger,
    // retried only when the count is exactly half, a quarter or an eighth.
    // rt16i (NOMERGE): same ID table, but merge_node is never called -- a
    // control for the merge variants. rt16d (DEF): same trigger as rt16q, but
    // merge_node is not called here -- the node's neighbour and identity lines
    // are only prefetched, and the merge itself waits 8 cancels (see the top of
    // this function).
    if constexpr (M) {
      if constexpr (DEF) {
        if constexpr (Q) {
          if (N.cnt == 8 || N.cnt == 4 || N.cnt == 2) {
            if (N.next != NIL)
              _mm_prefetch((const char*)(&nodes[N.next]), _MM_HINT_T0);
            if (N.prev != NIL)
              _mm_prefetch((const char*)(&nodes[N.prev]), _MM_HINT_T0);
            _mm_prefetch((const char*)idp(n), _MM_HINT_T0);
            pend[pendN & 7] = n;
          }
        }
      } else if constexpr (NOMERGE) { /* table only, no merge */
      } else if constexpr (Q) {
        if (N.cnt == 8 || N.cnt == 4 || N.cnt == 2) merge_node(n, N, L);
      } else if (N.cnt <= 8)
        merge_node(n, N, L);
    }
    if constexpr (DEF) ++pendN;
  }
  // Append N into its prev, or else prepend it into its next, when either
  // neighbour has room (merged node's order count and both nodes' last
  // cumulative totals must each fit). Queue order is kept: prev's orders, then
  // N's, then next's. N is freed exactly once, via drop_node, on either path.
  void merge_node(u32 n, Node& N, Level& L) {
    u32 cN = N.cnt, lastN = N.cum[cN - 1];
    u32 p = N.prev;
    if (p != NIL) {
      Node& Pn = nodes[p];
      u32 cP = Pn.cnt, lastP = Pn.cum[cP - 1];
      if (cP + cN <= 16 && (u32)lastP + lastN <= 65535) {
        for (u32 i = 0; i < cN; ++i) {
          Pn.cum[cP + i] = (u16)(N.cum[i] + lastP);
          u32 t = _tzcnt_u32(Pn.freeTags);
          Pn.freeTags &= Pn.freeTags - 1;
          Pn.tags[cP + i] = (u8)t;
          u32 ident = idp(n)[N.tags[i]];
          idp(p)[t] = ident;
          lref(TK ? ident : tix(ident)) = ((u32)p << 4) | t;
        }
        Pn.cnt = (u8)(cP + cN);
        // If N was the tail, Pn becomes the new tail; drop_node (below) reloads
        // L.pad from Pn, whose cum/freeTags are already updated above.
        drop_node(n, N, L);
        return;
      }
    }
    u32 x = N.next;
    if (x != NIL) {
      Node& Xn = nodes[x];
      u32 cX = Xn.cnt, lastX = Xn.cum[cX - 1];
      if (cX + cN <= 16 && (u32)lastX + lastN <= 65535) {
        for (u32 j = cX; j-- > 0;) Xn.cum[j + cN] = (u16)(Xn.cum[j] + lastN);
        memmove(Xn.tags + cN, Xn.tags, cX);
        for (u32 i = 0; i < cN; ++i) {
          Xn.cum[i] = N.cum[i];
          u32 t = _tzcnt_u32(Xn.freeTags);
          Xn.freeTags &= Xn.freeTags - 1;
          Xn.tags[i] = (u8)t;
          u32 ident = idp(n)[N.tags[i]];
          idp(x)[t] = ident;
          lref(TK ? ident : tix(ident)) = ((u32)x << 4) | t;
        }
        Xn.cnt = (u8)(cX + cN);
        // N can never be the tail here (x = N.next is non-NIL), so drop_node
        // below won't touch L.pad; but if x itself is the tail, its last
        // total/freeTags just changed -- refresh now.
        if constexpr (TC)
          if (L.tail == x)
            L.pad = ((u32)Xn.cum[Xn.cnt - 1] << 16) | Xn.freeTags;
        drop_node(n, N, L);
      }
    }
  }
  void match(u32 book, u32 Qty) {
    while (Qty) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = idp(n);
      u32 c = N.cnt, T = N.cum[c - 1];
      if (Qty >= T) {
        u32 prev = 0;
        for (u32 i = 0; i < c; ++i) {
          u32 e = N.cum[i];
          cks += mix(client(cd[N.tags[i]])) * (u64)(e - prev);
          release_ticket(cd[N.tags[i]]);
          prev = e;
        }
        Qty -= T;
        L.total -= T;
        totalLots -= T;
        drop_node(n, N, L);
      } else {
        __m256i row = _mm256_loadu_si256((const __m256i*)N.cum),
                q = _mm256_set1_epi16((short)Qty);
        u32 k = _mm_popcnt_u32((u32)_mm256_cmple_epu16_mask(row, q) &
                               ((1u << c) - 1)),
            prev = 0;
        for (u32 i = 0; i < k; ++i) {
          u32 e = N.cum[i];
          cks += mix(client(cd[N.tags[i]])) * (u64)(e - prev);
          release_ticket(cd[N.tags[i]]);
          N.freeTags = (u16)(N.freeTags | (1u << N.tags[i]));
          prev = e;
        }
        u32 rem = Qty - prev;
        if (rem) cks += mix(client(cd[N.tags[k]])) * (u64)rem;
        row = _mm256_subs_epu16(row, q);
        if (k) {
          __mmask16 keep = (__mmask16)(0xFFFFu << k);
          _mm256_storeu_si256((__m256i*)N.cum,
                              _mm256_maskz_compress_epi16(keep, row));
          __m128i trow = _mm_loadu_si128((const __m128i*)N.tags);
          _mm_storeu_si128((__m128i*)N.tags,
                           _mm_maskz_compress_epi8(keep, trow));
          N.cnt = (u8)(c - k);
        } else
          _mm256_storeu_si256((__m256i*)N.cum, row);
        if constexpr (TC)
          if (L.tail == n) L.pad = ((T - Qty) << 16) | N.freeTags;
        L.total -= Qty;
        totalLots -= Qty;
        Qty = 0;
      }
    }
  }
};

// --------------- rt8 (run 6): one 64-byte line per node, 8 orders, identities
// inline, tombstones Running totals as in rt16, but a cancel leaves its slot in
// place with zero size, so there is no tag row, no tag search and no compress.
// The handle is (node, slot). A node is freed when every used slot is dead.
// Worked example, three orders of 5, 2 and 4 lots: cum = 5 7 11. Cancel the
// middle one: subtract 2 from its slot and every later slot -> cum = 5 5 9. A
// slot whose total equals the one before it is dead; a match walks straight
// over it.
template <bool TC>
struct RT8T {
  static const char* name() { return TC ? "rt8t" : "rt8"; }
  static constexpr bool MAPPED = false;
  struct alignas(64) Node {
    u32 next, prev, level;
    u8 used, dead;
    u16 pad;
    u16 cum[8];
    u32 ids[8];
  };
  Arena A;
  Node* nodes;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  RT8T(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == 64);
    A.init((size_t)cap * sizeof(Node), touch);
    nodes = (Node*)A.p;
    L_.init(nBooks);
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * 64.0 / 1e6; }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "rt8 pool full\n");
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
    if (L.head == NIL) L_.clr(N.level);
    if constexpr (TC)
      if (N.next == NIL && N.prev != NIL) {
        Node& Pn = nodes[N.prev];
        L.pad = ((u32)Pn.cum[Pn.used - 1] << 16) | Pn.used;
      }
    N.next = freeHead;
    freeHead = n;
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (n != NIL) {
      Node& N = nodes[n];
      u32 c, last;
      if constexpr (TC) {
        c = L.pad & 0xFFFFu;
        last = L.pad >> 16;
      } else {
        c = N.used;
        last = N.cum[c - 1];
      }
      if (c < 8 && last + qty <= 65535) {
        N.cum[c] = (u16)(last + qty);
        N.ids[c] = ext;
        N.used = (u8)(c + 1);
        if constexpr (TC) L.pad = ((last + qty) << 16) | (c + 1);
        return ((u64)n << 3) | c;
      }
    }
    if (qty > 65535) {
      fprintf(stderr, "rt8 qty too large\n");
      exit(1);
    }
    u32 m = alloc();
    Node& N = nodes[m];
    N.cum[0] = (u16)qty;
    N.ids[0] = ext;
    N.used = 1;
    N.dead = 0;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    if constexpr (TC) L.pad = (qty << 16) | 1u;
    return (u64)m << 3;
  }
  void pfc(u64 h) {
    _mm_prefetch((const char*)(&nodes[(u32)(h >> 3)]), _MM_HINT_T0);
  }
  void pf1(const Msg& m, u64 h) {
    if (m.type == CANCEL)
      _mm_prefetch((const char*)(&nodes[(u32)(h >> 3)]), _MM_HINT_T0);
    else if (m.type == ADD)
      _mm_prefetch((const char*)(&L_.lv[m.book * P + m.price]), _MM_HINT_T0);
    else {
      u32 g = L_.best(m.book);
      if (g != NIL) _mm_prefetch((const char*)(&L_.lv[g]), _MM_HINT_T0);
    }
  }
  void pf2(const Msg& m, u64 h) {
    if (m.type == CANCEL)
      _mm_prefetch((const char*)(&L_.lv[nodes[(u32)(h >> 3)].level]),
                   _MM_HINT_T0);
    else if (m.type == ADD) {
      u32 t = L_.lv[m.book * P + m.price].tail;
      if (t != NIL) _mm_prefetch((const char*)(&nodes[t]), _MM_HINT_T0);
    } else {
      u32 g = L_.best(m.book);
      if (g != NIL) {
        u32 i = L_.lv[g].head;
        if (i != NIL) _mm_prefetch((const char*)(&nodes[i]), _MM_HINT_T0);
      }
    }
  }
  void cancel(u64 h) {
    u32 n = (u32)(h >> 3), s = (u32)(h & 7);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u32 qty = (u32)N.cum[s] - (s ? (u32)N.cum[s - 1] : 0u);
    __m128i row = _mm_loadu_si128((const __m128i*)N.cum);
    row = _mm_mask_sub_epi16(row, (__mmask8)(0xFFu << s), row,
                             _mm_set1_epi16((short)qty));
    _mm_storeu_si128((__m128i*)N.cum, row);
    L.total -= qty;
    totalLots -= qty;
    u32 d = (u32)N.dead + 1, c = N.used;
    N.dead = (u8)d;
    if (d == c) {
      drop_node(n, N, L);
      return;
    }
    if constexpr (TC)
      L.pad -=
          (qty << 16) &
          (0u - (u32)(L.tail == n));  // no branch: tail or not is a coin toss
  }
  void match(u32 book, u32 Q) {
    while (Q) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      u32 c = N.used, T = N.cum[c - 1], prev = 0;
      if (Q >= T) {
        for (u32 i = 0; i < c; ++i) {
          u32 e = N.cum[i];
          if (e != prev) {
            cks += mix(N.ids[i]) * (u64)(e - prev);
            prev = e;
          }
        }
        Q -= T;
        L.total -= T;
        totalLots -= T;
        drop_node(n, N, L);
      } else {
        __m128i row = _mm_loadu_si128((const __m128i*)N.cum),
                q = _mm_set1_epi16((short)Q);
        u32 k = _mm_popcnt_u32((u32)_mm_cmple_epu16_mask(row, q) &
                               ((1u << c) - 1)),
            killed = 0;
        for (u32 i = 0; i < k; ++i) {
          u32 e = N.cum[i];
          if (e != prev) {
            cks += mix(N.ids[i]) * (u64)(e - prev);
            prev = e;
            ++killed;
          }
        }
        u32 rem = Q - prev;
        if (rem) cks += mix(N.ids[k]) * (u64)rem;
        _mm_storeu_si128((__m128i*)N.cum, _mm_subs_epu16(row, q));
        N.dead = (u8)(N.dead + killed);
        if constexpr (TC)
          if (L.tail == n) L.pad -= Q << 16;
        L.total -= Q;
        totalLots -= Q;
        Q = 0;
      }
    }
  }
};

// "+pf" wrapper: same book, but the harness calls its prefetch hooks for
// upcoming messages.
template <class B>
struct PF : B {
  using B::B;
  static const char* name() {
    static std::string s = std::string(B::name()) + "+pf";
    return s.c_str();
  }
};
template <class T>
struct IsPF : std::false_type {};
template <class B>
struct IsPF<PF<B>> : std::true_type {};
// "+pfc": the light version. One prefetch, 8 messages ahead, of a cancel's
// target line only. No branch: the recorded handle is 0 for adds and matches,
// so those prefetch line 0, which is hot.
template <class B>
struct PFC : B {
  using B::B;
  static const char* name() {
    static std::string s = std::string(B::name()) + "+pfc";
    return s.c_str();
  }
};
template <class T>
struct IsPFC : std::false_type {};
template <class B>
struct IsPFC<PFC<B>> : std::true_type {};

// ------------------------- bm16 / bm256 (bitmap in units + leftover row +
// tags) DEF (run 9): deferred merging. The Q trigger is unchanged, but it only
// prefetches the node's neighbours and identity line and remembers the node;
// the merge itself runs 8 cancels later, once those lines have arrived. Only
// meaningful with M and Q true.
template <int SH, bool X, bool M = false, bool Q = false, bool TCB = false,
          bool NOMERGE = false, bool DEF = false, bool SEL = false,
          bool LIN = false>
struct BmT {
  u32* idp(u32 n) {
    if constexpr (X)
      return nodes[n].ids;
    else
      return cold + (size_t)n * S;
  }
  static const char* name() {
    if constexpr (TCB && SEL && DEF) return "bm256tsd";
    if constexpr (TCB && LIN && DEF) return "bm256tld";
    if constexpr (TCB && SEL) return "bm256ts";
    if constexpr (TCB && LIN) return "bm256tl";
    if constexpr (TCB && DEF) return "bm256td";
    if constexpr (TCB) return M ? "bm256tq" : "bm256t";
    if constexpr (M) {
      if constexpr (DEF) return "bm256d";
      return NOMERGE ? "bm256i" : (Q ? "bm256q" : "bm256m");
    }
    return SH == 4 ? (X ? "bm16x" : "bm16") : (X ? "bm256x" : "bm256");
  }
  static constexpr bool MAPPED = M;
  static constexpr u32 S = X ? 16 : (SH == 4 ? 24 : 20),
                       LB = X ? 16 : (SH == 4 ? 16 : 20), SMASK = (1u << S) - 1,
                       LMASK = (1u << SH) - 1;
  struct alignas(64) Node {
    u64 bitmap;
    u32 next, prev, level, freeTags;
    u8 lo[LB];
    u8 tags[S];
    alignas(X ? 64 : 4) u32 ids[X ? 16 : 0];
  };
  // TCB (bm256t, bm256tq): the tail node's bitmap and free-tag mask, mirrored
  // beside the level (one entry per level, same indexing as Ladder.lv) so add()
  // never has to read the node.
  struct TailC {
    u64 bitmap;
    u32 freeTags;
    u32 spare;
  };
  typedef unsigned __int128 u128;
  // SEL/LIN: LIN moves the cache into the level entry (Level32); every other
  // mode (including SEL, which only changes how cancel writes to it) keeps the
  // plain side-array Ladder.
  using LV = std::conditional_t<LIN, Level32, Level>;
  using Lad = LadderT<LV>;
  Arena A, C, Aloc, Atc;
  Node* nodes;
  u32* cold;
  u32* loc = nullptr;
  TailC* tc = nullptr;
  Lad L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  // bm256d (DEF): a ring of up to 8 pending merges, each due 8 cancels after it
  // was scheduled.
  u32 pend[8];
  u32 pendN = 0;
  // SEL/LIN: index of the single extra tc[]/lv[] slot (one past the last real
  // level) that absorbs a cancel's select-address store when the cancelled-from
  // node is not the level's tail.
  u32 dummyLv = 0;
  static_assert(!TCB || (SH == 8 && !X),
                "bm256t/bm256tq need SH==8 and X==false");
  static_assert(TCB || !SEL, "SEL requires TCB");
  static_assert(TCB || !LIN, "LIN requires TCB");
  static_assert(!(SEL && LIN), "choose SEL or LIN, not both");
  BmT(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == (X ? 128 : 64));
    A.init((size_t)cap * sizeof(Node), touch);
    C.init(X ? 4096 : (size_t)cap * S * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks, LIN ? 1u : 0u);
    // bm256m (M): ext-id -> handle table; leftover bytes are byte-granular (SH
    // == 8), which the merge code below relies on for a plain memcpy/memmove of
    // the leftover row.
    if constexpr (M) {
      static_assert(SH == 8, "bm256m requires byte leftovers");
      Aloc.init((size_t)g_orderIds * 4, touch);
      loc = (u32*)Aloc.p;
    }
    // SEL/LIN: the dummy slot's index, one past the last real level -- always
    // in bounds since L_.init above (LIN) or the Atc.init below (SEL) allocated
    // exactly one extra entry for it.
    if constexpr (SEL || LIN) dummyLv = nBooks * P;
    if constexpr (TCB && !LIN) {
      Atc.init((size_t)(nBooks * P + (SEL ? 1u : 0u)) * sizeof(TailC), touch);
      tc = (TailC*)Atc.p;
    }
    if constexpr (DEF)
      for (u32 i = 0; i < 8; ++i) pend[i] = NIL;
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (X ? 128.0 : 64.0 + S * 4.0) / 1e6; }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "%s pool full\n", name());
      exit(1);
    }
    return fresh++;
  }
  // Tail-cache storage: the three TCB modes (plain side array, SEL, LIN) differ
  // only in these two helpers. ix is the real level index for every call site
  // except cancel's own upkeep under SEL/LIN, which may pass the dummy index
  // instead (see cancel() below).
  inline void tc_get(u32 ix, u64& bm, u32& ft) const {
    // LIN: L_.lv[ix] is already a Level32& here (LV == Level32 for this
    // instantiation) -- no cast.
    if constexpr (LIN) {
      const LV& Lv = L_.lv[ix];
      bm = Lv.tcBitmap;
      ft = Lv.pad;
    } else {
      bm = tc[ix].bitmap;
      ft = tc[ix].freeTags;
    }
  }
  inline void tc_set(u32 ix, u64 bm, u32 ft) {
    if constexpr (LIN) {
      LV& Lv = L_.lv[ix];
      Lv.tcBitmap = bm;
      Lv.pad = ft;
    } else {
      tc[ix].bitmap = bm;
      tc[ix].freeTags = ft;
    }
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
    if (L.head == NIL) L_.clr(N.level);
    // TCB: dropping the tail hands the cache to the node that becomes the new
    // tail (the previous node), whose bitmap/freeTags are already current --
    // every caller that changes them (cancel, match, merge_node) does so before
    // calling drop_node.
    if constexpr (TCB)
      if (N.next == NIL && N.prev != NIL) {
        Node& Pn = nodes[N.prev];
        tc_set(N.level, Pn.bitmap, Pn.freeTags);
      }
    // bm256d (DEF): mark the node dead so a deferred merge coming due later,
    // after this node has been freed (and maybe reused), can tell -- cancel
    // already leaves bitmap at 0, but merge_node's drop does not, so this has
    // to live here to cover every path.
    if constexpr (DEF) N.bitmap = 0;
    N.next = freeHead;
    freeHead = n;
  }
  static inline u32 sel(u64 bm, u32 r) {
    return (u32)_tzcnt_u64(_pdep_u64(1ull << r, bm));
  }
  static inline void row_remove(u8* p, u32 nm, u32 keep) {
    __m256i r = _mm256_maskz_loadu_epi8(nm, p);
    _mm256_mask_storeu_epi8(p, nm, _mm256_maskz_compress_epi8(keep & nm, r));
  }
  static inline u32 lo_get(const Node& N, u32 i) {
    if constexpr (SH == 4)
      return (N.lo[i >> 1] >> ((i & 1) * 4)) & 15u;
    else
      return N.lo[i];
  }
  static inline void lo_set(Node& N, u32 i, u32 v) {
    if constexpr (SH == 4) {
      u32 s = (i & 1) * 4;
      N.lo[i >> 1] = (u8)((N.lo[i >> 1] & ~(15u << s)) | (v << s));
    } else
      N.lo[i] = (u8)v;
  }
  static inline void lo_drop(Node& N, u32 r) {
    if constexpr (SH == 4) {
      u128 v;
      memcpy(&v, N.lo, 16);
      u128 low = v & ((((u128)1) << (4 * r)) - 1);
      v = low | ((v >> (4 * r + 4)) << (4 * r));
      memcpy(N.lo, &v, 16);
    } else
      row_remove(N.lo, SMASK, ~(1u << r));
  }
  static inline void lo_shift(Node& N, u32 k) {
    if constexpr (SH == 4) {
      u128 v;
      memcpy(&v, N.lo, 16);
      v >>= 4 * k;
      memcpy(N.lo, &v, 16);
    } else
      row_remove(N.lo, SMASK, ~0u << k);
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    u32 hi = qty >> SH, lo = qty & LMASK;
    if (hi > 63) {
      fprintf(stderr, "%s qty too large\n", name());
      exit(1);
    }
    if (n != NIL) {
      // TCB: the fit decision, the count and the free tag come from the cache,
      // never from a load of the tail node -- the whole point of the cache is
      // to keep this add a pure write.
      u64 bm;
      u32 ft;
      if constexpr (TCB) {
        tc_get(g, bm, ft);
      } else {
        Node& N = nodes[n];
        bm = N.bitmap;
        ft = N.freeTags;
      }
      u32 used = 64 - (u32)_lzcnt_u64(bm), c = (u32)_mm_popcnt_u64(bm);
      if (c < S && used + hi + 1 <= 64) {
        u32 tag = _tzcnt_u32(ft);
        ft &= ft - 1;
        u64 newBm = bm | (1ull << (used + hi));
        Node& N = nodes[n];
        N.bitmap = newBm;
        N.freeTags = ft;
        lo_set(N, c, lo);
        N.tags[c] = (u8)tag;
        idp(n)[tag] = ext;
        if constexpr (TCB) tc_set(g, newBm, ft);
        u64 hd = ((u64)n << 5) | tag;
        if constexpr (M) {
          u32 ti = tix(ext);
          loc[ti] = (u32)hd;
          return ti;
        }
        return hd;
      }
    }
    u32 m = alloc();
    Node& N = nodes[m];
    N.bitmap = 1ull << hi;
    N.lo[0] = (u8)lo;
    N.tags[0] = 0;
    N.freeTags = SMASK & ~1u;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    idp(m)[0] = ext;
    if constexpr (TCB) tc_set(g, N.bitmap, N.freeTags);
    u64 hd = (u64)m << 5;
    if constexpr (M) {
      u32 ti = tix(ext);
      loc[ti] = (u32)hd;
      return ti;
    }
    return hd;
  }
  void pfc(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&loc[h]), _MM_HINT_T0);
    else
      _mm_prefetch((const char*)(&nodes[(u32)(h >> 5)]), _MM_HINT_T0);
  }
  void pfc2(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&nodes[loc[h] >> 5]), _MM_HINT_T0);
  }
  void cancel(u64 h) {
    if constexpr (DEF) {
      // A merge scheduled 8 cancels ago comes due now, before this cancel's own
      // order is looked up -- that merge may move the very order this cancel is
      // about to find via loc[h].
      u32 due = pend[pendN & 7];
      pend[pendN & 7] = NIL;
      if (due != NIL) {
        Node& D = nodes[due];
        if (D.bitmap != 0 && (u32)_mm_popcnt_u64(D.bitmap) * 2 <= S)
          merge_node(due, D, L_.lv[D.level]);
      }
    }
    if constexpr (M) h = loc[h];
    u32 n = (u32)(h >> 5), tag = (u32)(h & 31);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u64 bm = N.bitmap;
    u32 c = (u32)_mm_popcnt_u64(bm);
    __m256i row = _mm256_maskz_loadu_epi8(SMASK, N.tags);
    u32 hits = (u32)_mm256_cmpeq_epi8_mask(row, _mm256_set1_epi8((char)tag)) &
               ((1u << c) - 1);
    u32 r = _tzcnt_u32(hits);
    u32 end = sel(bm, r), start = r ? sel(bm, r - 1) + 1 : 0;
    u32 qty = ((end - start) << SH) | lo_get(N, r);
    u64 low = bm & ((1ull << start) - 1),
        high = end == 63 ? 0 : bm >> (end + 1);
    N.bitmap = low | (high << start);
    lo_drop(N, r);
    _mm256_mask_storeu_epi8(
        N.tags, SMASK, _mm256_maskz_compress_epi8(~(1u << r) & SMASK, row));
    N.freeTags |= 1u << tag;
    L.total -= qty;
    totalLots -= qty;
    if constexpr (TCB) {
      if constexpr (SEL || LIN) {
        // Select-address store: no load. The real slot gets the node's fresh
        // values when n is the level's tail; otherwise the store lands on the
        // dummy slot and is thrown away -- branch-free by construction (index
        // arithmetic, not a branch on which slot to touch).
        u32 isT = (u32)(L.tail == n);
        u32 mi = 0u - isT;
        u32 ix = (N.level & mi) | (dummyLv & ~mi);
        tc_set(ix, N.bitmap, N.freeTags);
      } else {
        // Branch-free: blend in the node's new bitmap/freeTags only when it is
        // the level's tail.
        u32 isT = (u32)(L.tail == n);
        u64 mB = (u64)0 - (u64)isT;
        u32 mF = 0u - isT;
        u64 curB;
        u32 curF;
        tc_get(N.level, curB, curF);
        tc_set(N.level, (curB & ~mB) | (N.bitmap & mB),
               (curF & ~mF) | (N.freeTags & mF));
      }
    }
    if (N.bitmap == 0) {
      drop_node(n, N, L);
      if constexpr (DEF) ++pendN;
      return;
    }
    // bm256m only (M): a cancel that leaves the node at most half full tries to
    // pour its orders into a same-price neighbour, so churn does not leave the
    // book full of quarter-empty nodes. bm256q (Q): calmer trigger, retried
    // only when the count is exactly half, a quarter or an eighth. bm256i
    // (NOMERGE): same ID table, but merge_node is never called -- a control for
    // the merge variants. bm256d (DEF): same trigger as bm256q, but merge_node
    // is not called here -- the node's neighbour and identity lines are only
    // prefetched, and the merge itself waits 8 cancels (see the top of this
    // function).
    if constexpr (M) {
      u32 cnt = (u32)_mm_popcnt_u64(N.bitmap);
      if constexpr (DEF) {
        if constexpr (Q) {
          if (cnt == 10 || cnt == 5 || cnt == 2) {
            if (N.next != NIL)
              _mm_prefetch((const char*)(&nodes[N.next]), _MM_HINT_T0);
            if (N.prev != NIL)
              _mm_prefetch((const char*)(&nodes[N.prev]), _MM_HINT_T0);
            _mm_prefetch((const char*)idp(n), _MM_HINT_T0);
            pend[pendN & 7] = n;
          }
        }
      } else if constexpr (NOMERGE) { /* table only, no merge */
      } else if constexpr (Q) {
        if (cnt == 10 || cnt == 5 || cnt == 2) merge_node(n, N, L);
      } else if (cnt * 2 <= S)
        merge_node(n, N, L);
    }
    if constexpr (DEF) ++pendN;
  }
  // Append N into its prev, or else prepend it into its next, when either
  // neighbour has room (combined order count <= S and combined bits-used <=
  // 64). Queue order is kept: prev's orders, then N's, then next's. N is freed
  // exactly once, via drop_node, on either path.
  void merge_node(u32 n, Node& N, Level& L) {
    u32 cN = (u32)_mm_popcnt_u64(N.bitmap), bN = 64 - (u32)_lzcnt_u64(N.bitmap);
    u32 g = N.level;
    u32 p = N.prev;
    if (p != NIL) {
      Node& Pn = nodes[p];
      u32 cP = (u32)_mm_popcnt_u64(Pn.bitmap),
          bP = 64 - (u32)_lzcnt_u64(Pn.bitmap);
      if (cP + cN <= S && bP + bN <= 64) {
        Pn.bitmap |= N.bitmap << bP;
        memcpy(Pn.lo + cP, N.lo,
               cN);  // byte leftovers (SH == 8): a plain byte copy
        for (u32 i = 0; i < cN; ++i) {
          u32 t = _tzcnt_u32(Pn.freeTags);
          Pn.freeTags &= Pn.freeTags - 1;
          Pn.tags[cP + i] = (u8)t;
          u32 ident = idp(n)[N.tags[i]];
          idp(p)[t] = ident;
          loc[tix(ident)] = ((u32)p << 5) | t;
        }
        // If N was the tail, Pn becomes the new tail; drop_node (below) reloads
        // the cache from Pn, whose bitmap/freeTags are already updated above.
        drop_node(n, N, L);
        return;
      }
    }
    u32 x = N.next;
    if (x != NIL) {
      Node& Xn = nodes[x];
      u32 cX = (u32)_mm_popcnt_u64(Xn.bitmap),
          bX = 64 - (u32)_lzcnt_u64(Xn.bitmap);
      if (cX + cN <= S && bX + bN <= 64) {
        Xn.bitmap = N.bitmap | (Xn.bitmap << bN);
        memmove(Xn.lo + cN, Xn.lo, cX);
        memcpy(Xn.lo, N.lo, cN);
        memmove(Xn.tags + cN, Xn.tags, cX);
        for (u32 i = 0; i < cN; ++i) {
          u32 t = _tzcnt_u32(Xn.freeTags);
          Xn.freeTags &= Xn.freeTags - 1;
          Xn.tags[i] = (u8)t;
          u32 ident = idp(n)[N.tags[i]];
          idp(x)[t] = ident;
          loc[tix(ident)] = ((u32)x << 5) | t;
        }
        // N can never be the tail here (x = N.next is non-NIL), so drop_node
        // below won't touch the cache; but if x itself is the tail, its
        // bitmap/freeTags just changed -- refresh now.
        if constexpr (TCB)
          if (L.tail == x) tc_set(g, Xn.bitmap, Xn.freeTags);
        drop_node(n, N, L);
      }
    }
  }
  void match(u32 book, u32 Qty) {
    while (Qty) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = idp(n);
      u64 bm = N.bitmap;
      u32 c = (u32)_mm_popcnt_u64(bm), i = 0, pos = 0, took = 0;
      while (i < c) {
        u32 e = (u32)_tzcnt_u64(bm >> pos), size = (e << SH) | lo_get(N, i);
        if (Qty < size) break;
        cks += mix(cd[N.tags[i]]) * (u64)size;
        N.freeTags |= 1u << N.tags[i];
        Qty -= size;
        took += size;
        pos += e + 1;
        ++i;
      }
      if (i == c) {
        L.total -= took;
        totalLots -= took;
        N.bitmap = 0;
        drop_node(n, N, L);
        continue;
      }
      if (i) {
        bm >>= pos;
        lo_shift(N, i);
        row_remove(N.tags, SMASK, ~0u << i);
      }
      if (Qty) {
        u32 e = (u32)_tzcnt_u64(bm), size = (e << SH) | lo_get(N, 0),
            rem = size - Qty;
        cks += mix(cd[N.tags[0]]) * (u64)Qty;
        took += Qty;
        Qty = 0;
        bm >>= (e - (rem >> SH));
        lo_set(N, 0, rem & LMASK);
      }
      N.bitmap = bm;
      L.total -= took;
      totalLots -= took;
      // TCB: when head and tail are the same node (a single-node level), this
      // match just changed the tail node's bitmap/freeTags -- refresh the cache
      // (full drain above goes via drop_node).
      if constexpr (TCB)
        if (L.tail == n) tc_set(g, N.bitmap, N.freeTags);
    }
  }
};

// ------------------------------------- ck8 (chunk-and-offset bitmap, Matt, 2
// Dec 2026) Matt's unary bitmap again, fixed for large orders: the 64-bit
// bitmap splits into eight 8-bit chunks, each with its own 16-bit offset. A
// chunk's first order (bit 0) can be any size, carried in its offset; later
// orders in the same chunk are plain unary, one bit per lot, a set bit ending
// each order. Worked example, sizes 100, 1, 100, 3: chunk 0 off 99, bits
// 00000011 (the 100-lot's bit 0, then the 1-lot's bit 1); chunk 1 off 99, bits
// 00001001 (the second 100-lot's bit 0, then the 3-lot's bit 3). ck8m adds
// merging, as bm256m and rt16m do.
template <bool M, bool Q = false>
struct CK8T {
  u32* idp(u32 n) { return cold + (size_t)n * 24; }
  static const char* name() { return M ? (Q ? "ck8q" : "ck8m") : "ck8"; }
  static constexpr bool MAPPED = M;
  static constexpr u32 TMASK = (1u << 24) - 1;  // 24 tags per node
  struct alignas(64) Node {
    u64 bits;
    u16 off[8];
    u32 next, prev, level, freeTags;
    u8 tags[24];
  };
  Arena A, C, Aloc;
  Node* nodes;
  u32* cold;
  u32* loc = nullptr;
  Ladder L_;
  u32 freeHead = NIL, fresh = 0, cap;
  u64 cks = 0, totalLots = 0;
  CK8T(u32 nBooks, u32 capacity, bool touch) : cap(capacity) {
    static_assert(sizeof(Node) == 64);
    A.init((size_t)cap * sizeof(Node), touch);
    C.init((size_t)cap * 24 * 4, touch);
    nodes = (Node*)A.p;
    cold = (u32*)C.p;
    L_.init(nBooks);
    // ck8m (M): ext-id -> handle table, so a merged-away node's orders can
    // still be found by cancel.
    if constexpr (M) {
      Aloc.init((size_t)g_orderIds * 4, touch);
      loc = (u32*)Aloc.p;
    }
  }
  u32 high_water() const { return fresh; }
  u64 lots() const { return totalLots; }
  double mb() const { return fresh * (64.0 + 24 * 4.0) / 1e6; }
  u32 alloc() {
    if (freeHead != NIL) {
      u32 i = freeHead;
      freeHead = nodes[i].next;
      return i;
    }
    if (fresh >= cap) {
      fprintf(stderr, "%s pool full\n", name());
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
    if (L.head == NIL) L_.clr(N.level);
    N.next = freeHead;
    freeHead = n;
  }
  static inline u32 sel(u64 bm, u32 r) {
    return (u32)_tzcnt_u64(_pdep_u64(1ull << r, bm));
  }
  u64 add(u32 g, u32 qty, u32 ext) {
    Level& L = L_.lv[g];
    u32 n = L.tail;
    L.total += qty;
    totalLots += qty;
    if (n != NIL) {
      Node& N = nodes[n];
      u32 cnt = (u32)_mm_popcnt_u64(N.bits);
      if (cnt < 24) {
        u32 hb = 64 - (u32)_lzcnt_u64(N.bits);
        u32 k = (hb - 1) >> 3, used = hb - 8 * k;
        if (used + qty <= 8) {
          N.bits |= 1ull << (hb + qty - 1);
          u32 tag = _tzcnt_u32(N.freeTags);
          N.freeTags &= N.freeTags - 1;
          N.tags[cnt] = (u8)tag;
          idp(n)[tag] = ext;
          u64 hd = ((u64)n << 5) | tag;
          if constexpr (M) {
            u32 ti = tix(ext);
            loc[ti] = (u32)hd;
            return ti;
          }
          return hd;
        } else if (k + 1 < 8 && qty <= 65536) {
          N.off[k + 1] = (u16)(qty - 1);
          N.bits |= 1ull << (8 * (k + 1));
          u32 tag = _tzcnt_u32(N.freeTags);
          N.freeTags &= N.freeTags - 1;
          N.tags[cnt] = (u8)tag;
          idp(n)[tag] = ext;
          u64 hd = ((u64)n << 5) | tag;
          if constexpr (M) {
            u32 ti = tix(ext);
            loc[ti] = (u32)hd;
            return ti;
          }
          return hd;
        }
      }
    }
    if (qty > 65536) {
      fprintf(stderr, "%s qty too large\n", name());
      exit(1);
    }
    u32 m = alloc();
    Node& N = nodes[m];
    N.bits = 1;
    N.off[0] = (u16)(qty - 1);
    N.tags[0] = 0;
    N.freeTags = 0x00FFFFFEu;
    N.level = g;
    N.next = NIL;
    N.prev = n;
    if (n != NIL)
      nodes[n].next = m;
    else {
      L.head = m;
      L_.set(g);
    }
    L.tail = m;
    idp(m)[0] = ext;
    u64 hd = (u64)m << 5;
    if constexpr (M) {
      u32 ti = tix(ext);
      loc[ti] = (u32)hd;
      return ti;
    }
    return hd;
  }
  void pfc(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&loc[h]), _MM_HINT_T0);
    else
      _mm_prefetch((const char*)(&nodes[(u32)(h >> 5)]), _MM_HINT_T0);
  }
  void pfc2(u64 h) {
    if constexpr (M)
      _mm_prefetch((const char*)(&nodes[loc[h] >> 5]), _MM_HINT_T0);
  }
  void cancel(u64 h) {
    if constexpr (M) h = loc[h];
    u32 n = (u32)(h >> 5), tag = (u32)(h & 31);
    Node& N = nodes[n];
    Level& L = L_.lv[N.level];
    u32 cnt = (u32)_mm_popcnt_u64(N.bits);
    __m256i row = _mm256_maskz_loadu_epi8(TMASK, N.tags);
    u32 hits = (u32)_mm256_cmpeq_epi8_mask(row, _mm256_set1_epi8((char)tag)) &
               ((1u << cnt) - 1);
    u32 r = _tzcnt_u32(hits);
    u32 p = sel(N.bits, r);
    u32 k = p >> 3, j = p & 7;
    u32 B = (u32)(N.bits >> (8 * k)) & 0xFFu;
    u32 qty;
    if (j > 0) {
      // A later order in the chunk: its size is the gap to the previous set bit
      // in this chunk.
      u32 below = B & ((1u << j) - 1);
      u32 pj = 31 - (u32)_lzcnt_u32(below);
      qty = j - pj;
      u32 Bp = (B & ((1u << (pj + 1)) - 1)) | ((B >> (j + 1)) << (pj + 1));
      N.bits = (N.bits & ~(0xFFull << (8 * k))) | ((u64)Bp << (8 * k));
    } else {
      // The chunk's first order: its size is the offset. The next order in the
      // chunk, if any, becomes the new first order; otherwise the whole chunk
      // is removed.
      qty = (u32)N.off[k] + 1;
      u32 rest = B & ~1u;
      if (rest) {
        u32 j2 = (u32)_tzcnt_u32(rest);
        N.off[k] = (u16)(j2 - 1);
        u32 Bp = B >> j2;
        N.bits = (N.bits & ~(0xFFull << (8 * k))) | ((u64)Bp << (8 * k));
      } else if (k == 7) {
        N.bits &= (1ull << 56) -
                  1;  // top chunk removed, nothing above it to shift down
      } else {
        u64 low = N.bits & ((1ull << (8 * k)) - 1);
        u64 high = N.bits >> (8 * (k + 1));
        N.bits = low | (high << (8 * k));
        for (u32 kk = k; kk < 7; ++kk) N.off[kk] = N.off[kk + 1];
      }
    }
    _mm256_mask_storeu_epi8(
        N.tags, TMASK, _mm256_maskz_compress_epi8(~(1u << r) & TMASK, row));
    N.freeTags |= 1u << tag;
    L.total -= qty;
    totalLots -= qty;
    if (N.bits == 0) {
      drop_node(n, N, L);
      return;
    }
    // ck8m only (M): a cancel that leaves the node at most half full tries to
    // pour its orders into a same-price neighbour, so churn does not leave the
    // book full of quarter-empty nodes. ck8q (Q): calmer trigger, retried only
    // when the count is exactly half, a quarter or an eighth.
    if constexpr (M) {
      u32 cnt2 = (u32)_mm_popcnt_u64(N.bits);
      if constexpr (Q) {
        if (cnt2 == 12 || cnt2 == 6 || cnt2 == 3) merge_node(n, N, L);
      } else if (cnt2 <= 12)
        merge_node(n, N, L);
    }
  }
  // Decode a node's orders into sizes, in queue order, by walking its set bits
  // with the chunk/offset rules: a chunk's first order (bit 0) has size
  // off[k]+1; a later order's size is the gap to the previous set bit, which is
  // always in the same chunk since chunks occupy strictly increasing,
  // contiguous bit ranges.
  static void decode(const Node& N, u32 cnt, u32* sizes) {
    u64 bm = N.bits;
    u32 prev = 0;
    for (u32 r = 0; r < cnt; ++r) {
      u32 p = (u32)_tzcnt_u64(bm);
      u32 k = p >> 3, j = p & 7;
      sizes[r] = (j == 0) ? (u32)N.off[k] + 1 : (p - prev);
      prev = p;
      bm &= bm - 1;
    }
  }
  // Lay out sizes[0..cnt) into a fresh (bits, off) image using exactly the
  // add() packing rule: join the last chunk if the next order fits, else start
  // a new chunk. False if a 9th chunk would be needed; the caller must leave
  // the destination node untouched in that case.
  static bool layout(const u32* sizes, u32 cnt, u64& outBits, u16* outOff) {
    if (cnt == 0) {
      outBits = 0;
      return true;
    }
    outBits = 1;
    outOff[0] = (u16)(sizes[0] - 1);
    for (u32 r = 1; r < cnt; ++r) {
      u32 qty = sizes[r];
      u32 hb = 64 - (u32)_lzcnt_u64(outBits);
      u32 k = (hb - 1) >> 3, used = hb - 8 * k;
      if (used + qty <= 8)
        outBits |= 1ull << (hb + qty - 1);
      else if (k + 1 < 8) {
        outOff[k + 1] = (u16)(qty - 1);
        outBits |= 1ull << (8 * (k + 1));
      } else
        return false;
    }
    return true;
  }
  // After a cancel leaves N at most half full: pour it into prev (append) or
  // next (prepend), whichever has room, re-laying the combined orders from
  // scratch so bits freed in the middle are reclaimed. If neither neighbour
  // fits it, re-lay N itself instead. Tags/identities moved to a neighbour take
  // its lowest free tag; N's own tags never change. Never touches L.total or
  // totalLots.
  void merge_node(u32 n, Node& N, Level& L) {
    u32 cN = (u32)_mm_popcnt_u64(N.bits);
    u32 sizesN[24];
    decode(N, cN, sizesN);
    u8 tagsN[24];
    for (u32 r = 0; r < cN; ++r) tagsN[r] = N.tags[r];
    u32 p = N.prev;
    if (p != NIL) {
      Node& Pn = nodes[p];
      u32 cP = (u32)_mm_popcnt_u64(Pn.bits);
      if (cP + cN <= 24) {
        u32 sizes[24];
        decode(Pn, cP, sizes);
        for (u32 r = 0; r < cN; ++r) sizes[cP + r] = sizesN[r];
        u64 newBits;
        u16 newOff[8];
        if (layout(sizes, cP + cN, newBits, newOff)) {
          Pn.bits = newBits;
          for (u32 kk = 0; kk < 8; ++kk) Pn.off[kk] = newOff[kk];
          for (u32 r = 0; r < cN; ++r) {
            u32 t = _tzcnt_u32(Pn.freeTags);
            Pn.freeTags &= Pn.freeTags - 1;
            Pn.tags[cP + r] = (u8)t;
            u32 ident = idp(n)[tagsN[r]];
            idp(p)[t] = ident;
            loc[tix(ident)] = ((u32)p << 5) | t;
          }
          drop_node(n, N, L);
          return;
        }
      }
    }
    u32 x = N.next;
    if (x != NIL) {
      Node& Xn = nodes[x];
      u32 cX = (u32)_mm_popcnt_u64(Xn.bits);
      if (cX + cN <= 24) {
        u32 sizes[24];
        for (u32 r = 0; r < cN; ++r) sizes[r] = sizesN[r];
        decode(Xn, cX, sizes + cN);
        u64 newBits;
        u16 newOff[8];
        if (layout(sizes, cN + cX, newBits, newOff)) {
          Xn.bits = newBits;
          for (u32 kk = 0; kk < 8; ++kk) Xn.off[kk] = newOff[kk];
          u8 tagsX[24];
          for (u32 r = 0; r < cX; ++r) tagsX[r] = Xn.tags[r];
          for (u32 r = 0; r < cN; ++r) {
            u32 t = _tzcnt_u32(Xn.freeTags);
            Xn.freeTags &= Xn.freeTags - 1;
            Xn.tags[r] = (u8)t;
            u32 ident = idp(n)[tagsN[r]];
            idp(x)[t] = ident;
            loc[tix(ident)] = ((u32)x << 5) | t;
          }
          for (u32 r = 0; r < cX; ++r) Xn.tags[cN + r] = tagsX[r];
          drop_node(n, N, L);
          return;
        }
      }
    }
    // Neither neighbour could take it: re-lay N itself to reclaim bits freed in
    // the middle.
    u64 newBits;
    u16 newOff[8];
    if (layout(sizesN, cN, newBits, newOff)) {
      N.bits = newBits;
      for (u32 kk = 0; kk < 8; ++kk) N.off[kk] = newOff[kk];
    }
  }
  void match(u32 book, u32 Qty) {
    while (Qty) {
      u32 g = L_.best(book);
      if (g == NIL) break;
      Level& L = L_.lv[g];
      u32 n = L.head;
      Node& N = nodes[n];
      const u32* cd = idp(n);
      u32 took = 0, i = 0;
      for (;;) {
        u32 size = (u32)N.off[0] + 1;
        if (Qty >= size) {
          cks += mix(cd[N.tags[i]]) * size;
          N.freeTags |= 1u << N.tags[i];
          Qty -= size;
          took += size;
          ++i;
          u32 chunk0 = (u32)(N.bits & 0xFFu), rest = chunk0 & ~1u;
          if (rest) {
            // Another order follows in chunk 0: it becomes the new front order.
            u32 j2 = (u32)_tzcnt_u32(rest);
            N.off[0] = (u16)(j2 - 1);
            N.bits = (N.bits & ~0xFFull) | (u64)(chunk0 >> j2);
          } else {
            // Chunk 0 is now empty: drop it, and every other chunk moves down
            // one.
            N.bits >>= 8;
            for (u32 kk = 0; kk < 7; ++kk) N.off[kk] = N.off[kk + 1];
          }
          if (N.bits == 0) break;
        } else {
          if (Qty) {
            cks += mix(cd[N.tags[i]]) * Qty;
            N.off[0] -= (u16)Qty;
            took += Qty;
            Qty = 0;
          }
          break;
        }
      }
      L.total -= took;
      totalLots -= took;
      if (N.bits == 0) {
        drop_node(n, N, L);
        continue;
      }
      if (i) {
        __m256i row = _mm256_maskz_loadu_epi8(TMASK, N.tags);
        _mm256_mask_storeu_epi8(
            N.tags, TMASK, _mm256_maskz_compress_epi8((~0u << i) & TMASK, row));
      }
    }
  }
};

// ------------------------------------------------------ workload + reference
// Latency bins (run 7): every message is labelled when it is generated, so
// latency can be reported by order size and by where the order sits in the
// book.
//   size  : lots in the add, in the cancelled order, or in the match
//   depth : price level counted from the top of the book (matches always start
//   at the top) queue : add    = orders already resting at that level
//           cancel = where the order sits in its level's queue
//           match  = resting orders the match touched
static const char* const kSizeBin[5] = {"1", "2-4", "5-19", "20-99", "100+"};
static const char* const kDepthBin[4] = {"top", "1-7", "8-31", "32+"};
static const char* const kQueueBin[4][4] = {
    {"empty", "1-15", "16-63", "64+"},
    {"oldest", "front half", "back half", "newest"},
    {"1", "2-3", "4-7", "8+"},
    {"size down", "price move", "-", "-"}};  // amend: its kind
static inline u8 size_bin(u32 q) {
  return q <= 1 ? 0 : q <= 4 ? 1 : q <= 19 ? 2 : q <= 99 ? 3 : 4;
}
static inline u8 depth_bin(u32 p) {
  return p == 0 ? 0 : p <= 7 ? 1 : p <= 31 ? 2 : 3;
}
static inline u8 make_bin(u8 sz, u8 dp, u8 qu) {
  return (u8)(sz | (dp << 3) | (qu << 5));
}
struct Workload {
  std::vector<u8> bin;  // one label per message, parallel to msgs
  std::vector<Msg> msgs;
  size_t timedFrom = 0;
  u32 nAdds = 0, nBooks = 0, liveTarget = 0;
  u64 refCks = 0, refLots = 0;
  size_t nAdd = 0, nCancel = 0, nMatch = 0, nAmend = 0;
  size_t nAmendAll = 0;  // amends anywhere, warm-up included
  // table=live: slotOf[ext] is the live table slot handed to that order (a LIFO
  // free list, reused as orders die); nSlots is the count of distinct slots
  // ever handed out.
  std::vector<u32> slotOf;
  u32 nSlots = 0;
};
struct Cfg {
  u32 nBooks, perBook;
  int mix;
  double loc;
  size_t timed;
  double churn;
  u64 seed;
  double amend = 0;  // amend=F: fraction of warm-up and timed steps that amend
};

static u32 draw_qty(Rng& r, int mix) {
  if (mix == 0) return 1;
  if (mix == 1) {
    u32 q = 1;
    while (q < 20 && r.uni() < 0.7) ++q;
    return q;
  }
  if (mix == 2) return 40 + r.below(361);
  // mix 3, "mixed": an assumed exchange-like spread, not fitted to any data.
  // Half the orders are one lot, sizes cluster on round numbers, and a 2% tail
  // of 200 to 1000 lots carries about 60% of the volume. Median 1 lot, mean
  // about 20, 98% of orders under 256 lots.
  double u = r.uni();
  if (u < 0.50) return 1;
  if (u < 0.75) return 2 + r.below(4);  // 2-5
  if (u < 0.90) {
    u32 k = r.below(5);
    return k < 2 ? 10 : k == 2 ? 20 : 6 + r.below(15);
  }  // 6-20
  if (u < 0.98) {
    u32 k = r.below(5);
    return k == 0 ? 25 : k == 1 ? 50 : k == 2 ? 100 : 21 + r.below(80);
  }                               // 21-100
  return 100 * (2 + r.below(9));  // 200-1000
}
static u32 draw_match(Rng& r, int mix) {
  if (mix == 0) return 1 + r.below(5);
  if (mix == 1) return 1 + r.below(10);
  if (mix == 2) return 40 + r.below(361);
  return draw_qty(r, 3) +
         draw_qty(r, 3);  // aggressors run a little larger than resting orders
}

static Workload generate(const Cfg& c) {
  // seq: arrival order at the order's current level. Equal to its index
  // unless an amend re-added it, so amend=0 workloads are unchanged.
  struct RO {
    u32 g, qty;
    bool alive;
    u32 seq;
  };
  // A queue entry is stale once its order is dead or re-added elsewhere.
  struct QE {
    u32 e, seq;
  };
  Workload w;
  w.nBooks = c.nBooks;
  Rng r(c.seed);
  u32 target = c.nBooks * c.perBook;
  w.liveTarget = target;
  size_t G = (size_t)c.nBooks * P;
  std::vector<RO> o;
  std::vector<std::deque<QE>> q(G);
  u32 nextSeq = 0;
  std::vector<u64> tot(G, 0);
  std::vector<u32> cnt(G, 0);
  std::vector<u32> live, pos;
  std::vector<u32> recent(4096, NIL);
  u32 rc = 0;
  // table=live modelling: a LIFO free list of table slots, reused as orders
  // die. Draws no random numbers and changes no generated message, so it is
  // purely a side channel recorded in w.slotOf.
  std::vector<u32> freeSlots;
  u32 nextSlot = 0;
  auto pick_book = [&]() {
    double u = r.uni();
    u32 b = (u32)(c.nBooks * u * u);
    return b >= c.nBooks ? c.nBooks - 1 : b;
  };
  auto kill = [&](u32 e) {
    u32 p = pos[e], last = live.back();
    live[p] = last;
    pos[last] = p;
    live.pop_back();
    pos[e] = NIL;
    o[e].alive = false;
    --cnt[o[e].g];
    freeSlots.push_back(w.slotOf[e]);
  };
  auto do_add = [&]() {
    u32 book = pick_book();
    double u = r.uni();
    u32 price = (u32)(P * u * u);
    if (price >= P) price = P - 1;
    u32 g = book * P + price, qty = draw_qty(r, c.mix), e = (u32)o.size();
    o.push_back({g, qty, true, nextSeq});
    q[g].push_back({e, nextSeq++});
    tot[g] += qty;
    pos.push_back((u32)live.size());
    live.push_back(e);
    recent[rc++ & 4095] = e;
    u32 slot;
    if (!freeSlots.empty()) {
      slot = freeSlots.back();
      freeSlots.pop_back();
    } else
      slot = nextSlot++;
    w.slotOf.push_back(slot);
    u32 n = cnt[g]++;
    w.bin.push_back(make_bin(size_bin(qty), depth_bin(price),
                             n == 0    ? 0
                             : n <= 15 ? 1
                             : n <= 63 ? 2
                                       : 3));
    w.msgs.push_back({ADD, book, price, qty, e});
    w.refLots += qty;
  };
  auto valid = [&](const QE& x) {
    return o[x.e].alive && o[x.e].seq == x.seq;
  };
  auto pick_live = [&]() {  // cancel's and amend's target
    u32 e = NIL;
    if (c.loc > 0 && r.uni() < c.loc)
      for (int k = 0; k < 4 && e == NIL; ++k) {
        u32 cand = recent[r.below(4096)];
        if (cand != NIL && o[cand].alive) e = cand;
      }
    if (e == NIL) e = live[r.below((u32)live.size())];
    return e;
  };
  auto do_cancel = [&]() {
    u32 e = pick_live();
    {  // seq rises with arrival, so within a level it gives the queue order
      auto& dq = q[o[e].g];
      while (!valid(dq.front())) dq.pop_front();
      while (!valid(dq.back())) dq.pop_back();
      u32 s = o[e].seq, f = dq.front().seq, b = dq.back().seq;
      u8 where = s == f                            ? 0
                 : s == b                          ? 3
                 : (u64)(s - f) * 2 < (u64)(b - f) ? 1
                                                   : 2;
      w.bin.push_back(
          make_bin(size_bin(o[e].qty), depth_bin(o[e].g % P), where));
    }
    tot[o[e].g] -= o[e].qty;
    w.refLots -= o[e].qty;
    kill(e);
    w.msgs.push_back({CANCEL, 0, 0, 0, e});
  };
  // 70% size down in place (new size uniform in [1, old-1]); 30%, or any
  // 1-lot, a price move of 1-3 ticks either way at the same size (re-added at
  // the back). All resting orders are sells and matches are IOC, so nothing
  // ever crosses. The live count does not change.
  auto do_amend = [&]() {
    u32 e = pick_live();
    RO& x = o[e];
    const u32 book = x.g / P, price = x.g % P, old = x.qty;
    const bool move = old == 1 || r.uni() >= 0.7;
    w.bin.push_back(make_bin(size_bin(old), depth_bin(price), move ? 1 : 0));
    if (!move) {
      const u32 nq = 1 + r.below(old - 1);
      x.qty = nq;
      tot[x.g] -= old - nq;
      w.refLots -= old - nq;
      w.msgs.push_back({AMEND, book, price, nq, e});
      return;
    }
    const u32 d = 1 + r.below(3);
    const bool up = r.below(2) != 0;
    u32 np = up ? price + d : price - d;  // wraps past 0: caught below
    if (np >= P) np = up ? price - d : price + d;
    tot[x.g] -= old;
    --cnt[x.g];
    x.g = book * P + np;
    tot[x.g] += old;
    ++cnt[x.g];
    x.seq = nextSeq++;
    q[x.g].push_back({e, x.seq});
    w.msgs.push_back({AMEND, book, np, old, e});
  };
  auto do_match = [&]() {
    u32 book = pick_book(), Q = draw_match(r, c.mix);
    w.msgs.push_back({MATCH, book, 0, Q, 0});
    u32 touched = 0;
    u8 szb = size_bin(Q);
    size_t at = w.bin.size();
    w.bin.push_back(0);
    for (u32 p = 0; p < P && Q; ++p) {
      size_t g = (size_t)book * P + p;
      while (tot[g] && Q) {
        if (!valid(q[g].front())) {
          q[g].pop_front();
          continue;
        }
        u32 e = q[g].front().e;
        u32 t = Q < o[e].qty ? Q : o[e].qty;
        w.refCks += mix(e) * t;
        o[e].qty -= t;
        tot[g] -= t;
        w.refLots -= t;
        Q -= t;
        ++touched;
        if (o[e].qty == 0) {
          kill(e);
          q[g].pop_front();
        }
      }
    }
    w.bin[at] = make_bin(szb, 0,
                         touched <= 1   ? 0
                         : touched <= 3 ? 1
                         : touched <= 7 ? 2
                                        : 3);
  };
  auto step = [&](bool count) {
    // amend=0 draws nothing extra, so existing workloads are unchanged.
    if (c.amend > 0 && !live.empty() && r.uni() < c.amend) {
      do_amend();
      ++w.nAmendAll;
      if (count) ++w.nAmend;
      return;
    }
    double u = r.uni();
    if (u < 0.05) {
      do_match();
      if (count) ++w.nMatch;
      return;
    }
    double pAdd = live.size() < target ? 0.6 : 0.4;
    if (live.empty() || r.uni() < pAdd) {
      do_add();
      if (count) ++w.nAdd;
    } else {
      do_cancel();
      if (count) ++w.nCancel;
    }
  };
  while (live.size() < target) do_add();
  size_t churnMsgs = (size_t)(c.churn * 2.1 * target);
  for (size_t i = 0; i < churnMsgs; ++i) step(false);
  w.timedFrom = w.msgs.size();
  for (size_t i = 0; i < c.timed; ++i) step(true);
  w.nAdds = (u32)o.size();
  w.nSlots = nextSlot;
  return w;
}

// -------------------------------------------------------------- harness
// A variant with BLOCK is driven through prepare() and run(), not apply().
template <class B>
inline constexpr bool IsBlk = requires { B::BLOCK; };
template <class B>
static inline void pf_hook(B& b, const Msg* m, const u64* h, size_t i,
                           size_t n) {
  if constexpr (IsPFC<B>::value) {
    if (i + 8 < n) b.pfc(h[i + 8]);
    // Mapped books (bm256m, rt16m, classicm) get a second prefetch: of the node
    // the loc[] table (just touched above) points to. Non-cancel handles are 0,
    // so this touches loc[0] and its node harmlessly -- no branch needed.
    if constexpr (B::MAPPED)
      if (i + 4 < n) b.pfc2(h[i + 4]);
  }
  if constexpr (IsPF<B>::value) {
    if (i + 8 < n) b.pf1(m[i + 8], h[i + 8]);
    if (i + 4 < n) b.pf2(m[i + 4], h[i + 4]);
  }
}
// Load-test mode's prefetch hook: the same lookahead as pf_hook (8 messages for
// "+pfc"/"+pf", plus 4 for "+pfc2"/"pf2" on mapped books), but gated on arrival
// -- a real engine can only prefetch a message it has already received.
// now/t0/period/N describe the arrival schedule (see the load loop below);
// timedFrom converts an absolute message index back to its 0-based position in
// the timed region, which the schedule is defined over. Never changes pf_hook
// itself.
template <class B>
static inline void load_pf_hook(B& b, const Msg* m, const u64* h, size_t i,
                                size_t n, size_t timedFrom, u64 now, u64 t0,
                                u64 period, u32 N) {
  auto arrived = [&](size_t i2) {
    size_t k2 = i2 - timedFrom;
    return t0 + (k2 / N) * (u64)N * period <= now;
  };
  if constexpr (IsPFC<B>::value) {
    if (i + 8 < n && arrived(i + 8)) b.pfc(h[i + 8]);
    if constexpr (B::MAPPED)
      if (i + 4 < n && arrived(i + 4)) b.pfc2(h[i + 4]);
  }
  if constexpr (IsPF<B>::value) {
    if (i + 8 < n && arrived(i + 8)) b.pf1(m[i + 8], h[i + 8]);
    if (i + 4 < n && arrived(i + 4)) b.pf2(m[i + 4], h[i + 4]);
  }
}
// AMEND on a variant without amend(): stop loudly rather than misreport.
template <class B>
static inline u64 do_amend(B& b, u64 h, u32 g, u32 q) {
  if constexpr (requires { b.amend(h, g, q); })
    return b.amend(h, g, q);
  else {
    fprintf(stderr, "%s does not implement AMEND; run it with amend=0\n",
            B::name());
    exit(1);
  }
}
template <class B>
static inline void apply(B& b, const Msg& m, u64 h) {
  switch (m.type) {
    case ADD:
      b.add(m.book * P + m.price, m.qty, m.ext);
      break;
    case CANCEL:
      b.cancel(h);
      break;
    case AMEND:
      do_amend(b, h, m.book * P + m.price, m.qty);
      break;
    default:
      b.match(m.book, m.qty);
  }
}
static double now_ns() {
  return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
// mu = mean per message type. On AMD Zen, RDTSC ticks in ~10 ns steps, so
// p50/p99 are coarse there; use mu.
struct BinStat {
  u8 type, bin;
  u32 n;
  double mean, p50, p99;
};
struct OpLat {
  double p50[4] = {}, p99[4] = {}, mu[4] = {}, mean = 0;
  std::vector<BinStat> bins;
};
// Load-test mode (load=): mean/p50/p90/p99/p99.9/p99.99/max in ns, computed by
// repeated nth_element (each call is a correct order statistic over the whole
// range regardless of prior partitioning).
struct PctFull {
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, mx = 0;
};
static PctFull pct_full(std::vector<u64>& x, double nsPerTick) {
  PctFull r;
  if (x.empty()) return r;
  double sum = 0;
  for (u64 t : x) sum += (double)t;
  size_t n = x.size();
  r.mean = sum / (double)n * nsPerTick;
  auto nth = [&](double frac) {
    size_t idx = (size_t)(frac * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    std::nth_element(x.begin(), x.begin() + idx, x.end());
    return (double)x[idx] * nsPerTick;
  };
  r.p50 = nth(0.50);
  r.p90 = nth(0.90);
  r.p99 = nth(0.99);
  r.p999 = nth(0.999);
  r.p9999 = nth(0.9999);
  std::nth_element(x.begin(), x.end() - 1, x.end());
  r.mx = (double)x[n - 1] * nsPerTick;
  return r;
}
// Overall and per-type (add/cancel/match) percentiles for one (variant, rate,
// burst) load run, plus the fraction of messages that started late (arrived
// before being picked up -- see the load loop) and the largest backlog
// observed, in messages.
struct LoadStat {
  bool ok = false;
  size_t n = 0;
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, mx = 0;
  double addP50 = 0, addP99 = 0, addP999 = 0, addMax = 0;
  double cxlP50 = 0, cxlP99 = 0, cxlP999 = 0, cxlMax = 0;
  double matchP50 = 0, matchP99 = 0, matchP999 = 0, matchMax = 0;
  double amdP50 = 0, amdP99 = 0, amdP999 = 0, amdMax = 0;
  double lateFrac = 0;
  u64 maxBacklog = 0;
};
struct Variant {
  const char* name;
  std::vector<u64> hnd;
  u32 hw = 0;
  bool ok = false;
  double mb = 0;
  std::function<void(const Workload&)> rec;
  std::function<double(const Workload&)> thr;
  std::function<OpLat(const Workload&, double)> lat;
  std::function<LoadStat(const Workload&, double, double, u32)>
      load;  // nsPerTick, rate (msg/s), burst
};
template <class B>
static Variant make() {
  Variant v;
  v.name = B::name();
  Variant* self = nullptr;
  (void)self;
  return v;
}
template <class B>
static void bind(Variant& v) {
  v.name = B::name();
  v.rec = [&v](const Workload& w) {
    // mapped books size loc[] from g_orderIds before construction; table=live
    // shrinks it to the live-slot count and routes lookups through g_slotOf.
    if (g_tableLive) {
      g_slotOf = w.slotOf.data();
      g_orderIds = w.nSlots;
    } else {
      g_slotOf = nullptr;
      g_orderIds = w.nAdds;
    }
    B b(w.nBooks, 2 * w.liveTarget + 65536, false);
    std::vector<u64> h(w.nAdds);
    v.hnd.assign(w.msgs.size(), 0);
    for (size_t i = 0; i < w.msgs.size(); ++i) {
      const Msg& m = w.msgs[i];
      if (m.type == ADD)
        h[m.ext] = b.add(m.book * P + m.price, m.qty, m.ext);
      else if (m.type == CANCEL) {
        v.hnd[i] = h[m.ext];
        b.cancel(v.hnd[i]);
      } else if (m.type == AMEND) {
        v.hnd[i] = h[m.ext];  // a re-add may hand back a new handle
        h[m.ext] = do_amend(b, v.hnd[i], m.book * P + m.price, m.qty);
      } else
        b.match(m.book, m.qty);
    }
    v.hw = b.high_water();
    v.mb = b.mb();
    v.ok = std::string(B::name()) == "noop" ||
           (b.cks == w.refCks && b.lots() == w.refLots);
  };
  v.thr = [&v](const Workload& w) {
    if (g_tableLive) {
      g_slotOf = w.slotOf.data();
      g_orderIds = w.nSlots;
    } else {
      g_slotOf = nullptr;
      g_orderIds = w.nAdds;
    }
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    double t0, t1;
    if constexpr (IsBlk<B>) {
      b.prepare(w, h);
      const size_t nt = n - w.timedFrom;
      t0 = now_ns();
      for (size_t k = 0; k < nt;) {
        const size_t cnt = std::min<size_t>(g_blk, nt - k);
        b.run(k, cnt, [](size_t, const auto&) {});
        k += cnt;
      }
      t1 = now_ns();
    } else {
      t0 = now_ns();
      for (size_t i = w.timedFrom; i < n; ++i) {
        pf_hook(b, m, h, i, n);
        apply(b, m[i], h[i]);
      }
      t1 = now_ns();
    }
    keep(b.cks);
    return (t1 - t0) / (double)(n - w.timedFrom);
  };
  v.lat = [&v](const Workload& w, double nsPerTick) {
    if (g_tableLive) {
      g_slotOf = w.slotOf.data();
      g_orderIds = w.nSlots;
    } else {
      g_slotOf = nullptr;
      g_orderIds = w.nAdds;
    }
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    std::vector<u32> lat[4];
    for (auto& x : lat) x.reserve(n - w.timedFrom);
    double sum = 0, sumk[4] = {0, 0, 0, 0};
    std::vector<std::vector<u32>> binned[4];
    for (auto& x : binned) x.resize(128);
    for (size_t i = w.timedFrom; i < n; ++i) {
      _mm_lfence();
      u64 t0 = __rdtsc();
      _mm_lfence();
      pf_hook(b, m, h, i, n);  // inside the timed window: the prefetch cost is
                               // charged to this message
      apply(b, m[i], h[i]);
      _mm_lfence();
      u64 t1 = __rdtsc();
      _mm_lfence();
      lat[m[i].type].push_back((u32)(t1 - t0));
      sum += (double)(t1 - t0);
      sumk[m[i].type] += (double)(t1 - t0);
      binned[m[i].type][w.bin[i] & 127].push_back((u32)(t1 - t0));
    }
    OpLat r;
    r.mean = sum / (double)(n - w.timedFrom) * nsPerTick;
    for (int k = 0; k < 4; ++k) {
      auto& x = lat[k];
      if (x.empty()) continue;
      r.mu[k] = sumk[k] / (double)x.size() * nsPerTick;
      size_t a = x.size() / 2, z = (size_t)(x.size() * 0.99);
      std::nth_element(x.begin(), x.begin() + a, x.end());
      r.p50[k] = x[a] * nsPerTick;
      std::nth_element(x.begin(), x.begin() + z, x.end());
      r.p99[k] = x[z] * nsPerTick;
    }
    for (int k = 0; k < 4; ++k)
      for (int bi = 0; bi < 128; ++bi) {
        auto& x = binned[k][bi];
        if (x.size() < 50) continue;  // too few to mean anything
        double sm = 0;
        for (u32 t : x) sm += t;
        size_t a = x.size() / 2, z = (size_t)(x.size() * 0.99);
        std::nth_element(x.begin(), x.begin() + a, x.end());
        double p50 = x[a] * nsPerTick;
        std::nth_element(x.begin(), x.begin() + z, x.end());
        r.bins.push_back({(u8)k, (u8)bi, (u32)x.size(),
                          sm / (double)x.size() * nsPerTick, p50,
                          x[z] * nsPerTick});
      }
    return r;
  };
  v.load = [&v](const Workload& w, double nsPerTick, double rateHz,
                u32 burstN) {
    if (g_tableLive) {
      g_slotOf = w.slotOf.data();
      g_orderIds = w.nSlots;
    } else {
      g_slotOf = nullptr;
      g_orderIds = w.nAdds;
    }
    B b(w.nBooks, v.hw + 1, true);
    const Msg* m = w.msgs.data();
    const u64* h = v.hnd.data();
    size_t n = w.msgs.size();
    for (size_t i = 0; i < w.timedFrom; ++i) apply(b, m[i], h[i]);
    size_t nTimed = n - w.timedFrom;
    LoadStat ls;
    if (nTimed == 0) {
      ls.ok = std::string(B::name()) == "noop" ||
              (b.cks == w.refCks && b.lots() == w.refLots);
      return ls;
    }
    u32 N = burstN < 1 ? 1 : burstN;
    // Ticks per message at rateHz, rounded to the nearest tick and floored at 1
    // -- on a coarse- ticking TSC (the AMD box ticks in ~10 ns steps) a very
    // high rate could otherwise round to 0.
    u64 period = (u64)(1e9 / (nsPerTick * rateHz) + 0.5);
    if (period < 1) period = 1;
    struct Rec {
      u64 ticks;
      u8 type;
    };
    std::vector<Rec> recs(nTimed);  // value-initialised: zeroed, so touched,
                                    // before the timed loop
    u64 maxBacklog = 0, prevArr = 0;
    size_t lateCount = 0;
    if constexpr (IsBlk<B>) b.prepare(w, h);  // before the clock starts
    _mm_lfence();
    u64 t0 = __rdtsc();
    _mm_lfence();
    if constexpr (IsBlk<B>) {
      // Block mode: each step takes every message that has arrived and is not
      // yet applied (at least the one it waited for), up to g_blk, and gives
      // each its own plain rdtsc as it completes.
      for (size_t k = 0; k < nTimed;) {
        u64 arr = t0 + (k / N) * (u64)N * period;
        u64 now = __rdtsc();
        bool late = now >= arr;
        if (!late) {
          do {
            now = __rdtsc();
          } while (now < arr);
        }
        u64 gmax = (now - t0) / ((u64)N * period);
        size_t lastArrived =
            (size_t)std::min<u64>((u64)nTimed - 1, (gmax + 1) * (u64)N - 1);
        u64 backlog = (u64)(lastArrived - k + 1);
        if (backlog > maxBacklog) maxBacklog = backlog;
        size_t cnt = (size_t)std::min<u64>(backlog, g_blk);
        lateCount += late ? cnt : cnt - 1;
        b.run(k, cnt, [&](size_t j, const auto&) {
          size_t kk = k + j;
          recs[kk].ticks = __rdtsc() - (t0 + (kk / N) * (u64)N * period);
          recs[kk].type = (u8)m[w.timedFrom + kk].type;
        });
        k += cnt;
      }
    } else
    for (size_t k = 0; k < nTimed; ++k) {
      size_t i = w.timedFrom + k;
      u64 arr = t0 + (k / N) * (u64)N * period;
      // One plain rdtsc per message: this read is also the previous message's
      // completion time. A serialised read after every message (lfence) cost
      // about 30 ns and stopped work on one message overlapping the next, which
      // swamped the 10 to 20 ns being measured (run 13, first try).
      u64 now = __rdtsc();
      if (k) recs[k - 1].ticks = now - prevArr;
      prevArr = arr;
      bool late = now >= arr;
      if (!late) {
        do {
          now = __rdtsc();
        } while (now < arr);
      } else
        ++lateCount;  // no pause: it would overshoot the arrival by tens of ns
      // Backlog: every timed message (this one included) whose arrival tick is
      // <= now and that has not been applied yet. Arrival only ever increases
      // with k, so that is a contiguous run ending at the last message whose
      // group has fully arrived by now.
      u64 gmax = (now - t0) / ((u64)N * period);
      size_t lastArrived =
          (size_t)std::min<u64>((u64)nTimed - 1, (gmax + 1) * (u64)N - 1);
      u64 backlog = (u64)(lastArrived - k + 1);
      if (backlog > maxBacklog) maxBacklog = backlog;
      load_pf_hook(b, m, h, i, n, w.timedFrom, now, t0, period, N);
      apply(b, m[i], h[i]);
      recs[k].type = (u8)m[i].type;
    }
    if constexpr (!IsBlk<B>) recs[nTimed - 1].ticks = __rdtsc() - prevArr;
    keep(b.cks);
    ls.ok = std::string(B::name()) == "noop" ||
            (b.cks == w.refCks && b.lots() == w.refLots);
    ls.n = nTimed;
    ls.lateFrac = (double)lateCount / (double)nTimed;
    ls.maxBacklog = maxBacklog;
    std::vector<u64> all, addL, cxlL, matL, amdL;
    all.reserve(nTimed);
    for (const Rec& rr : recs) {
      all.push_back(rr.ticks);
      if (rr.type == ADD)
        addL.push_back(rr.ticks);
      else if (rr.type == CANCEL)
        cxlL.push_back(rr.ticks);
      else if (rr.type == AMEND)
        amdL.push_back(rr.ticks);
      else
        matL.push_back(rr.ticks);
    }
    PctFull af = pct_full(all, nsPerTick);
    ls.mean = af.mean;
    ls.p50 = af.p50;
    ls.p90 = af.p90;
    ls.p99 = af.p99;
    ls.p999 = af.p999;
    ls.p9999 = af.p9999;
    ls.mx = af.mx;
    PctFull pa = pct_full(addL, nsPerTick);
    ls.addP50 = pa.p50;
    ls.addP99 = pa.p99;
    ls.addP999 = pa.p999;
    ls.addMax = pa.mx;
    PctFull pc = pct_full(cxlL, nsPerTick);
    ls.cxlP50 = pc.p50;
    ls.cxlP99 = pc.p99;
    ls.cxlP999 = pc.p999;
    ls.cxlMax = pc.mx;
    PctFull pm = pct_full(matL, nsPerTick);
    ls.matchP50 = pm.p50;
    ls.matchP99 = pm.p99;
    ls.matchP999 = pm.p999;
    ls.matchMax = pm.mx;
    PctFull pd = pct_full(amdL, nsPerTick);
    ls.amdP50 = pd.p50;
    ls.amdP99 = pd.p99;
    ls.amdP999 = pd.p999;
    ls.amdMax = pd.mx;
    return ls;
  };
}

// ------------------------------------------------- VM noise calibration
static double cal_cpu() {
  u64 x = 88172645463325252ULL;
  double t0 = now_ns();
  for (int i = 0; i < 40000000; ++i) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  double t1 = now_ns();
  keep(x);
  return (t1 - t0) / 40e6;
}
static Arena g_chaseA;
static u32* g_chase = nullptr;
static const u32 CHASE_N = 1u << 23;
static double cal_mem() {
  if (!g_chase) {
    g_chaseA.init((size_t)CHASE_N * 4, true);
    g_chase = (u32*)g_chaseA.p;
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
  keep(p);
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

// ---------------------------------------------------- rt16hdr:
// lob::rt16_engine<> header adapter Times include/lob/rt16_engine.hpp
// (extracted from rt16td) against the variant it came from. Default config ==
// rt16td's knobs (tail cache + ID table + deferred merging, ring 8). Benchmark
// book b is instrument b: an ADD rests on the SELL side at the given price; a
// MATCH is an immediate_or_cancel BUY at the most aggressive price, which can
// only trade against those resting sells. cancel() needs an instrument the
// generic harness's apply(b, m, h) never passes, so add() packs it into the
// high bits of the u64 handle it returns -- no extra memory read on the cancel
// path -- and cancel()/pfc() unpack it back out.
// Build: g++ -O2 -march=native -std=c++26 -DNDEBUG -DLOB_WITH_HEADER -Iinclude
//        bench/lob_bench.cpp -o lob_bench_hdr
#ifdef LOB_WITH_HEADER
#include "lob/classic_engine.hpp"
#include "lob/rt16_engine.hpp"
// Sized for the documented maximum run (CLAUDE.md: up to 500 books, 10,000
// resting orders per book -- liveTarget 5,000,000), with the same 2x + slack
// margin the harness's own node-capacity formula uses elsewhere. The
// constructor below checks the node pool and exits loudly rather than
// silently running out if a run ever needs more -- raise them if that
// happens.
// Experiment knob: -DRT16HDR_FLATTEN.
#ifdef RT16HDR_FLATTEN
#define RT16HDR_FLAT [[gnu::flatten]]
#else
#define RT16HDR_FLAT
#endif
struct RT16HdrPolicy : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = 10'100'000;
  static constexpr std::size_t max_live_orders = 5'100'000;
};
struct RT16HdrT {
  using Book = lob::rt16_engine<RT16HdrPolicy>;
  using Handle = Book::handle;
  static const char* name() { return "rt16hdr"; }
  static constexpr bool MAPPED = false;
  Book b;
  u64 cks = 0;
  // capacity is the harness's generic per-phase sizing hint (2 * liveTarget
  // + 65536 while recording, node_high_water() + 1 while timing) for
  // variants whose pools are constructor arguments. This adapter's pools are
  // fixed on RT16HdrPolicy instead, so capacity only feeds the check below.
  RT16HdrT(u32 nBooks, u32 capacity, bool) : b(nBooks) {
    // Only the node pool is checked here. g_orderIds counts every add ever,
    // but tickets bound live orders; a run that outgrows max_live_orders gets
    // rejects, which the reference check reports as MISMATCH.
    if ((size_t)capacity > Book::node_capacity) {
      fprintf(
          stderr,
          "rt16hdr: this run needs more capacity than RT16HdrPolicy provides "
          "(capacity=%u, orderIds=%zu, node_capacity=%zu, max_live_orders=%zu) "
          "-- raise RT16HdrPolicy's constants\n",
          capacity, (size_t)g_orderIds, Book::node_capacity,
          Book::max_live_orders);
      exit(1);
    }
    // table=live sizes g_orderIds to the live-slot count and routes lookups
    // through g_slotOf; this adapter passes ext ids straight through as plain
    // client ids now (the engine no longer indexes anything by id), so that
    // indirection buys it nothing here. Left unsupported because it has never
    // been exercised against the ticket design, not because it would read out
    // of bounds.
    if (g_tableLive) {
      fprintf(stderr, "rt16hdr does not support table=live\n");
      exit(1);
    }
  }
  static Handle unpack(u64 h) { return Handle(h & 0xFFFFFFFFULL); }
  RT16HDR_FLAT u64 add(u32 g, u32 qty, u32 ext) {
    u32 book = g / Book::levels_per_book, price = g % Book::levels_per_book;
    auto res = b.add(book, Book::side::sell, price, qty, ext,
                     [](u32, u32, u32, u32) {});
    return ((u64)book << 32) | res.resting.value();
  }
  RT16HDR_FLAT void cancel(u64 h) { b.cancel((u32)(h >> 32), unpack(h)); }
  RT16HDR_FLAT u64 amend(u64 h, u32 g, u32 qty) {
    const u32 book = (u32)(h >> 32);
    auto res = b.amend(book, unpack(h), g % Book::levels_per_book, qty,
                       [&](u32 id, u32 q, u32, u32) { cks += mix(id) * (u64)q; });
    return ((u64)book << 32) | res.resting.value();
  }
  RT16HDR_FLAT void match(u32 book, u32 Qty) {
    b.add(
        book, Book::side::buy, Book::levels_per_book - 1, Qty, 0,
        [&](u32 id, u32 qty, u32, u32) { cks += mix(id) * (u64)qty; },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return b.resting_lots(); }
  u32 high_water() const { return (u32)b.node_high_water(); }
  // memory_bytes() counts the whole ID table (sized to
  // RT16HdrPolicy::max_live_orders, not to this run), so subtract that fixed
  // size here to keep the column comparable to variants whose mb() does not
  // count theirs.
  double mb() const {
    return (double)(b.memory_bytes() - Book::max_live_orders * sizeof(u32)) /
           1e6;
  }
};

// rt16blk: the same engine and policy, driven through process(). The harness
// builds the request array for the timed messages before the clock starts
// (that is the input side's work, not the matcher's) and hands process()
// blocks of at most g_blk requests. Warm-up still goes through add/cancel.
struct RT16BlkT : RT16HdrT {
  using RT16HdrT::RT16HdrT;
  static const char* name() { return "rt16blk"; }
  static constexpr bool BLOCK = true;
  std::vector<lob::request> reqs;  // reqs[k] is timed message timedFrom + k
  // h[i] is message i's recorded handle: instrument << 32 | ticket.
  void prepare(const Workload& w, const u64* h) {
    reqs.assign(w.msgs.size() - w.timedFrom, lob::request{});
    for (size_t k = 0; k < reqs.size(); ++k) {
      const size_t i = w.timedFrom + k;
      const Msg& m = w.msgs[i];
      lob::request& q = reqs[k];
      if (m.type == ADD) {
        const u32 g = m.book * P + m.price;
        q.type = (u8)lob::request_type::add;
        q.instrument = g / Book::levels_per_book;
        q.price = g % Book::levels_per_book;
        q.qty = m.qty;
        q.order_id = m.ext;
        q.side = (u8)Book::side::sell;
      } else if (m.type == CANCEL) {
        q.type = (u8)lob::request_type::cancel;
        q.instrument = (u32)(h[i] >> 32);
        q.handle = h[i] & 0xFFFFFFFFULL;
      } else if (m.type == AMEND) {
        q.type = (u8)lob::request_type::amend;
        q.side = (u8)Book::side::sell;  // every resting order in the workload
        q.instrument = (u32)(h[i] >> 32);
        q.handle = h[i] & 0xFFFFFFFFULL;
        static_assert(Book::levels_per_book == P);
        q.price = m.price;
        q.qty = m.qty;
      } else {
        q.type = (u8)lob::request_type::add;
        q.instrument = m.book;
        q.price = Book::levels_per_book - 1;
        q.qty = m.qty;
        q.side = (u8)Book::side::buy;
        q.tif = (u8)Book::time_in_force::immediate_or_cancel;
      }
    }
  }
  // Applies timed messages k .. k+cnt-1; done(j, result) gets j relative to k.
  template <class Done>
  void run(size_t k, size_t cnt, Done&& done) {
    b.process(
        std::span<const lob::request>(reqs.data() + k, cnt),
        [&](u32 id, u32 qty, u32, u32) { cks += mix(id) * (u64)qty; },
        done);
  }
};

// classicblk: lob::classic_engine<> (include/lob/classic_engine.hpp), the
// baseline with rt16_engine's full contract (tickets, crossing check, results,
// leaves, rejects), driven exactly as rt16blk is: process() blocks of at most
// g_blk requests built before the clock starts, warm-up through add/cancel.
// Same pool sizing as RT16HdrPolicy: node_capacity counts 32-byte orders here,
// max_live_orders is the ticket table.
struct ClassicHdrPolicy : lob::classic_default_policy {
  static constexpr std::size_t node_capacity = 5'100'000;
  static constexpr std::size_t max_live_orders = 5'100'000;
};
struct ClassicBlkT {
  using Book = lob::classic_engine<ClassicHdrPolicy>;
  using Handle = Book::handle;
  static const char* name() { return "classicblk"; }
  static constexpr bool MAPPED = false;
  static constexpr bool BLOCK = true;
  Book b;
  u64 cks = 0;
  ClassicBlkT(u32 nBooks, u32 capacity, bool) : b(nBooks) {
    // The pool holds live orders; the harness's capacity hint is 2 * liveTarget
    // + 65536 (nodes, with slack), so only the ticket table bounds this run.
    (void)capacity;
    if (g_tableLive) {
      fprintf(stderr, "classicblk does not support table=live\n");
      exit(1);
    }
  }
  static Handle unpack(u64 h) { return Handle(h & 0xFFFFFFFFULL); }
  u64 add(u32 g, u32 qty, u32 ext) {
    u32 book = g / Book::levels_per_book, price = g % Book::levels_per_book;
    auto res = b.add(book, Book::side::sell, price, qty, ext,
                     [](u32, u32, u32, u32) {});
    return ((u64)book << 32) | res.resting.value();
  }
  void cancel(u64 h) { b.cancel((u32)(h >> 32), unpack(h)); }
  u64 amend(u64 h, u32 g, u32 qty) {
    const u32 book = (u32)(h >> 32);
    auto res = b.amend(book, unpack(h), g % Book::levels_per_book, qty,
                       [&](u32 id, u32 q, u32, u32) { cks += mix(id) * (u64)q; });
    return ((u64)book << 32) | res.resting.value();
  }
  void match(u32 book, u32 Qty) {
    b.add(
        book, Book::side::buy, Book::levels_per_book - 1, Qty, 0,
        [&](u32 id, u32 qty, u32, u32) { cks += mix(id) * (u64)qty; },
        Book::time_in_force::immediate_or_cancel);
  }
  u64 lots() const { return b.resting_lots(); }
  u32 high_water() const { return (u32)b.node_high_water(); }
  // memory_bytes() counts the whole ticket table; subtract it as rt16hdr does.
  double mb() const {
    return (double)(b.memory_bytes() - Book::max_live_orders * sizeof(u32)) /
           1e6;
  }
  std::vector<lob::request> reqs;  // reqs[k] is timed message timedFrom + k
  // h[i] is message i's recorded handle: instrument << 32 | ticket.
  void prepare(const Workload& w, const u64* h) {
    static_assert(Book::levels_per_book == P);
    reqs.assign(w.msgs.size() - w.timedFrom, lob::request{});
    for (size_t k = 0; k < reqs.size(); ++k) {
      const size_t i = w.timedFrom + k;
      const Msg& m = w.msgs[i];
      lob::request& q = reqs[k];
      if (m.type == ADD) {
        const u32 g = m.book * P + m.price;
        q.type = (u8)lob::request_type::add;
        q.instrument = g / Book::levels_per_book;
        q.price = g % Book::levels_per_book;
        q.qty = m.qty;
        q.order_id = m.ext;
        q.side = (u8)Book::side::sell;
      } else if (m.type == CANCEL) {
        q.type = (u8)lob::request_type::cancel;
        q.instrument = (u32)(h[i] >> 32);
        q.handle = h[i] & 0xFFFFFFFFULL;
      } else if (m.type == AMEND) {
        q.type = (u8)lob::request_type::amend;
        q.side = (u8)Book::side::sell;  // every resting order in the workload
        q.instrument = (u32)(h[i] >> 32);
        q.handle = h[i] & 0xFFFFFFFFULL;
        q.price = m.price;
        q.qty = m.qty;
      } else {
        q.type = (u8)lob::request_type::add;
        q.instrument = m.book;
        q.price = Book::levels_per_book - 1;
        q.qty = m.qty;
        q.side = (u8)Book::side::buy;
        q.tif = (u8)Book::time_in_force::immediate_or_cancel;
      }
    }
  }
  // Applies timed messages k .. k+cnt-1; done(j, result) gets j relative to k.
  template <class Done>
  void run(size_t k, size_t cnt, Done&& done) {
    b.process(
        std::span<const lob::request>(reqs.data() + k, cnt),
        [&](u32 id, u32 qty, u32, u32) { cks += mix(id) * (u64)qty; },
        done);
  }
};
#endif

// The per-workload header line. Unchanged at amend=0 (scripts parse it).
[[maybe_unused]] static void print_workload(u32 nb, const Workload& w, const char* mix) {
  printf("\nbooks=%u live=%u mix=%s  (timed adds %zu, cancels %zu, matches %zu",
         nb, w.liveTarget, mix, w.nAdd, w.nCancel, w.nMatch);
  if (w.nAmendAll) printf(", amends %zu", w.nAmend);
  printf("; %zu warm-up msgs)\n", w.timedFrom);
}

#ifndef LOB_NO_MAIN  // bench/lob_gbench.cpp includes this file for the books
                     // and the workload
int main(int argc, char** argv) {
  std::vector<u32> books;
  u32 perBook = 10000;
  size_t timed = 2000000;
  const char* csvName = "results.csv";
  std::string only;
  double churn = 2.0, amendFrac = 0;
  u64 seedOff = 0;  // seed=N: a different workload draw; 0 = the historical one
  std::vector<double> loadRates;
  std::vector<u32> burstSizes{1};
  bool loadMode = false;
  // LIST parsing shared by load= and burst=: comma-separated tokens, each
  // turned into T by parseOne.
  auto parse_list = [](const std::string& s, auto parseOne) {
    using T = decltype(parseOne(std::string()));
    std::vector<T> out;
    size_t i = 0;
    while (i <= s.size()) {
      size_t j = s.find(',', i);
      out.push_back(parseOne(
          s.substr(i, j == std::string::npos ? std::string::npos : j - i)));
      if (j == std::string::npos) break;
      i = j + 1;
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
    if (a.rfind("per=", 0) == 0)
      perBook = (u32)atoi(a.c_str() + 4);
    else if (a.rfind("timed=", 0) == 0)
      timed = (size_t)atol(a.c_str() + 6);
    else if (a.rfind("csv=", 0) == 0)
      csvName = argv[i] + 4;
    else if (a.rfind("churn=", 0) == 0)
      churn = atof(a.c_str() + 6);
    else if (a.rfind("amend=", 0) == 0)
      amendFrac = atof(a.c_str() + 6);
    else if (a.rfind("seed=", 0) == 0)
      seedOff = strtoull(a.c_str() + 5, nullptr, 10);
    else if (a.rfind("table=", 0) == 0)
      g_tableLive = (a.substr(6) == "live");
    else if (a.rfind("blk=", 0) == 0)
      g_blk = (u32)std::max(1, atoi(a.c_str() + 4));
    else if (a.rfind("only=", 0) == 0)
      only = a.substr(5);
    else if (a.rfind("load=", 0) == 0) {
      loadMode = true;
      loadRates = parse_list(a.substr(5), parse_rate);
    } else if (a.rfind("burst=", 0) == 0)
      burstSizes = parse_list(a.substr(6), [](const std::string& t) {
        return (u32)atoi(t.c_str());
      });
    else
      books.push_back((u32)atoi(a.c_str()));
  }
  if (books.empty()) books = {1, 10};
  u64 t0 = __rdtsc();
  double a = now_ns();
  while (now_ns() - a < 2e8) {
  }
  double nsPerTick = (now_ns() - a) / (double)(__rdtsc() - t0);
  printf("tsc %.3f GHz, %u orders per book, %zu timed messages, table=%s",
         1.0 / nsPerTick, perBook, timed, g_tableLive ? "live" : "all");
  if (amendFrac > 0) printf(", amend=%g", amendFrac);
  printf("\n");

  std::vector<double> calC, calM;
  u64 steal0 = steal_ticks();
  auto calibrate = [&]() {
    calC.push_back(cal_cpu());
    calM.push_back(cal_mem());
  };
  for (int i = 0; i < 5; ++i) calibrate();

  const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  const int R = 5,
            MAXV = 72;  // raised from 46 for bm256t/bm256tq/rt16tq/bm256i/rt16i
                        // (+pfc each), then to 60 for bm256d/rt16d (+pfc each),
                        // then to 64 for bm256td/rt16td (+pfc each), then to 72
                        // for bm256ts/bm256tl/ bm256tsd/bm256tld (+pfc each)
  FILE* csv = fopen(csvName, "w");
  FILE* bcsv = fopen((std::string(csvName) + ".bins.csv").c_str(), "w");
  fprintf(bcsv, "books,mix,variant,type,size,depth,queue,count,mean,p50,p99\n");
  fprintf(csv,
          "books,live,mix,variant,thr_min,thr_med,thr_max,lat_mean,add_p50,"
          "cancel_p50,match_p50,add_p99,cancel_p99,match_p99,slots,mb,ok,add_"
          "mean,cancel_mean,match_mean,amend_p50,amend_p99,amend_mean\n");
  FILE* lcsv = nullptr;
  if (loadMode) {
    lcsv = fopen((std::string(csvName) + ".load.csv").c_str(), "w");
    fprintf(
        lcsv,
        "books,mix,variant,rate,burst,ok,n,mean,p50,p90,p99,p999,p9999,max,add_"
        "p50,add_p99,add_p999,add_max,cancel_p50,cancel_p99,cancel_p999,cancel_"
        "max,match_p50,match_p99,match_p999,match_max,late_frac,max_backlog,"
        "amend_p50,amend_p99,amend_p999,amend_max\n");
  }
  for (u32 nb : books)
    // retired: the 1-lots and small mixes (settled). To bring them back, start
    // mixi at 0.
    for (int mixi = 2; mixi < 4; ++mixi) {
      Cfg c{nb, perBook, mixi, 0.5, timed, churn, 99 + nb * 7 + mixi + seedOff * 1000,
            amendFrac};
      Workload w = generate(c);
      Variant v[MAXV];
      int NV = 0;
      auto want = [&](const char* nm, bool dflt) {
        if (only.empty()) return dflt;
        if (only == "all") return true;
        return ("," + only + ",").find("," + std::string(nm) + ",") !=
               std::string::npos;
      };
      if (want("noop", true)) bind<NoopBook>(v[NV++]);
      if (want("classic", true)) bind<ClassicBook>(v[NV++]);
      // retired: if (want("node32", true)) bind<Node32T<false>>(v[NV++]);
      // retired: if (want("node32x", false)) bind<Node32T<true>>(v[NV++]);
      // retired: if (want("node64h", false)) bind<Node64HBook>(v[NV++]);
      // retired: if (want("node64p", false)) bind<Node64PBook>(v[NV++]);
      if (want("rt16", true)) bind<RT16T<false, false>>(v[NV++]);
      // retired: if (want("rt16t", true)) bind<RT16T<false, true>>(v[NV++]);
      if (want("rt16tb", false)) bind<RT16T<false, true, true>>(v[NV++]);
      if (want("rt16tb+pfc", false))
        bind<PFC<RT16T<false, true, true>>>(v[NV++]);
      // retired: if (want("rt16x", false)) bind<RT16T<true, false>>(v[NV++]);
      // retired: if (want("rt16xt", false)) bind<RT16T<true, true>>(v[NV++]);
      // retired: if (want("classic16", false)) bind<ClassicT<true>>(v[NV++]);
      // retired: if (want("classic16+pfc", false))
      // bind<PFC<ClassicT<true>>>(v[NV++]); retired: if (want("node32+pfc",
      // false)) bind<PFC<Node32T<false>>>(v[NV++]);
      if (want("bm256+pfc", false)) bind<PFC<BmT<8, false>>>(v[NV++]);
      if (want("classic+pfc", false)) bind<PFC<ClassicBook>>(v[NV++]);
      if (want("rt16+pfc", false)) bind<PFC<RT16T<false, false>>>(v[NV++]);
      // retired: if (want("rt16t+pfc", false)) bind<PFC<RT16T<false,
      // true>>>(v[NV++]); retired: if (want("rt8+pfc", false))
      // bind<PFC<RT8T<false>>>(v[NV++]); retired: if (want("rt8t+pfc", false))
      // bind<PFC<RT8T<true>>>(v[NV++]); retired: if (want("rt8", false))
      // bind<RT8T<false>>(v[NV++]); retired: if (want("rt8t", false))
      // bind<RT8T<true>>(v[NV++]); retired: if (want("classic+pf", false))
      // bind<PF<ClassicBook>>(v[NV++]); retired: if (want("rt16+pf", false))
      // bind<PF<RT16T<false, false>>>(v[NV++]); retired: if (want("rt8+pf",
      // false)) bind<PF<RT8T<false>>>(v[NV++]); retired: if (want("bm16",
      // false)) bind<BmT<4, false>>(v[NV++]); retired: if (want("bm16x",
      // false)) bind<BmT<4, true>>(v[NV++]);
      if (want("bm256", true)) bind<BmT<8, false>>(v[NV++]);
      // retired: if (want("bm256x", false)) bind<BmT<8, true>>(v[NV++]);
      // retired: if (want("bm256m", false)) bind<BmT<8, false, true>>(v[NV++]);
      // retired: if (want("rt16m", false)) bind<RT16T<false, false, false,
      // true>>(v[NV++]);
      if (want("classicm", false)) bind<ClassicT<false, true>>(v[NV++]);
      // retired: if (want("bm256m+pfc", false)) bind<PFC<BmT<8, false,
      // true>>>(v[NV++]); retired: if (want("rt16m+pfc", false))
      // bind<PFC<RT16T<false, false, false, true>>>(v[NV++]);
      if (want("classicm+pfc", false))
        bind<PFC<ClassicT<false, true>>>(v[NV++]);
      // retired: if (want("rt16q", false)) bind<RT16T<false, false, false,
      // true, true>>(v[NV++]); retired: if (want("bm256q", false)) bind<BmT<8,
      // false, true, true>>(v[NV++]); retired: if (want("ck8", false))
      // bind<CK8T<false>>(v[NV++]); retired: if (want("ck8m", false))
      // bind<CK8T<true>>(v[NV++]); retired: if (want("ck8q", false))
      // bind<CK8T<true, true>>(v[NV++]); retired: if (want("ck8+pfc", false))
      // bind<PFC<CK8T<false>>>(v[NV++]); retired: if (want("ck8m+pfc", false))
      // bind<PFC<CK8T<true>>>(v[NV++]); retired: if (want("rt16q+pfc", false))
      // bind<PFC<RT16T<false, false, false, true, true>>>(v[NV++]); retired: if
      // (want("bm256q+pfc", false)) bind<PFC<BmT<8, false, true,
      // true>>>(v[NV++]); retired: if (want("ck8q+pfc", false))
      // bind<PFC<CK8T<true, true>>>(v[NV++]); bm256t, bm256tq, rt16tq: a
      // level-side tail cache (bm256's own; rt16's TC+BF) so add() never reads
      // the tail node, bm256tq/rt16tq combined with the ID table and merging
      // (M, Q). retired: if (want("bm256t", false)) bind<BmT<8, false, false,
      // false, true>>(v[NV++]); retired: if (want("bm256t+pfc", false))
      // bind<PFC<BmT<8, false, false, false, true>>>(v[NV++]); retired: if
      // (want("bm256tq", false)) bind<BmT<8, false, true, true,
      // true>>(v[NV++]); retired: if (want("bm256tq+pfc", false))
      // bind<PFC<BmT<8, false, true, true, true>>>(v[NV++]); retired: if
      // (want("rt16tq", false)) bind<RT16T<false, true, true, true,
      // true>>(v[NV++]); retired: if (want("rt16tq+pfc", false))
      // bind<PFC<RT16T<false, true, true, true, true>>>(v[NV++]); bm256i,
      // rt16i: the ID table exactly as the merge variants have it, but
      // merge_node is never called -- a control isolating the table's own cost
      // from merging's.
      if (want("bm256i", false))
        bind<BmT<8, false, true, false, false, true>>(v[NV++]);
      if (want("bm256i+pfc", false))
        bind<PFC<BmT<8, false, true, false, false, true>>>(v[NV++]);
      if (want("rt16i", false))
        bind<RT16T<false, false, false, true, false, true>>(v[NV++]);
      if (want("rt16i+pfc", false))
        bind<PFC<RT16T<false, false, false, true, false, true>>>(v[NV++]);
      // bm256d, rt16d: deferred merging -- the same half/quarter/eighth trigger
      // as bm256q/rt16q, but the trigger only prefetches the two neighbours and
      // the node's identity line; the merge itself runs 8 cancels later, once
      // those lines have arrived.
      if (want("bm256d", false))
        bind<BmT<8, false, true, true, false, false, true>>(v[NV++]);
      if (want("bm256d+pfc", false))
        bind<PFC<BmT<8, false, true, true, false, false, true>>>(v[NV++]);
      if (want("rt16d", false))
        bind<RT16T<false, false, false, true, true, false, true>>(v[NV++]);
      if (want("rt16d+pfc", false))
        bind<PFC<RT16T<false, false, false, true, true, false, true>>>(v[NV++]);
      // bm256td, rt16td: bm256d/rt16d's deferred merging plus the tail cache
      // from bm256tq/rt16tq.
      if (want("bm256td", false))
        bind<BmT<8, false, true, true, true, false, true>>(v[NV++]);
      if (want("bm256td+pfc", false))
        bind<PFC<BmT<8, false, true, true, true, false, true>>>(v[NV++]);
      if (want("rt16td", false))
        bind<RT16T<false, true, true, true, true, false, true>>(v[NV++]);
      if (want("rt16td+pfc", false))
        bind<PFC<RT16T<false, true, true, true, true, false, true>>>(v[NV++]);
      if (want("rt16tdk+pfc", false))
        bind<PFC<RT16T<false, true, true, true, true, false, true, true>>>(
            v[NV++]);
#ifdef LOB_WITH_HEADER
      if (want("rt16hdr", false)) bind<RT16HdrT>(v[NV++]);
      // retired: if (want("rt16hdr+pfc", false)) bind<PFC<RT16HdrT>>(v[NV++]);
      // (hint_cancel() is gone; rt16blk replaces it)
      if (want("rt16blk", false)) bind<RT16BlkT>(v[NV++]);
      if (want("classicblk", false)) bind<ClassicBlkT>(v[NV++]);
#endif
      // bm256ts, bm256tl: bm256t's tail cache with the cancel upkeep's load
      // removed -- bm256ts stores to a branch-free selected address in the side
      // array (SEL), bm256tl moves the cache into the level entry so the store
      // lands on a line cancel already touches (LIN). retired: if
      // (want("bm256ts", false)) bind<BmT<8, false, false, false, true, false,
      // false, true>>(v[NV++]); retired: if (want("bm256ts+pfc", false))
      // bind<PFC<BmT<8, false, false, false, true, false, false,
      // true>>>(v[NV++]);
      if (want("bm256tl", false))
        bind<BmT<8, false, false, false, true, false, false, false, true>>(
            v[NV++]);
      if (want("bm256tl+pfc", false))
        bind<PFC<BmT<8, false, false, false, true, false, false, false, true>>>(
            v[NV++]);
      // bm256tsd, bm256tld: bm256ts/bm256tl combined with the ID table, merging
      // and deferred merging, as bm256td is to bm256t. retired: if
      // (want("bm256tsd", false)) bind<BmT<8, false, true, true, true, false,
      // true, true>>(v[NV++]); retired: if (want("bm256tsd+pfc", false))
      // bind<PFC<BmT<8, false, true, true, true, false, true, true>>>(v[NV++]);
      if (want("bm256tld", false))
        bind<BmT<8, false, true, true, true, false, true, false, true>>(
            v[NV++]);
      if (want("bm256tld+pfc", false))
        bind<PFC<BmT<8, false, true, true, true, false, true, false, true>>>(
            v[NV++]);
      if (NV == 0) {
        fprintf(stderr, "no variant matches only=%s\n", only.c_str());
        return 1;
      }
      for (int k = 0; k < NV; ++k)
        v[k].rec(w);  // correctness check: runs in every mode
      const bool am = w.nAmend > 0;
      if (loadMode) {
        print_workload(nb, w, mixName[mixi]);
        for (int k = 0; k < NV; ++k) {
          for (double rate : loadRates) {
            for (u32 burst : burstSizes) {
              LoadStat ls = v[k].load(w, nsPerTick, rate, burst);
              printf(
                  "  %-13s rate %10.0f burst %5u n %8zu %s | mean %6.1f p50 "
                  "%6.1f p90 %7.1f p99 %8.1f p999 %9.1f p9999 %10.1f max "
                  "%10.1f | add p50 %6.1f p99 %8.1f | cxl p50 %6.1f p99 %8.1f "
                  "| match p50 %6.1f p99 %8.1f | late %5.2f%% backlog %llu\n",
                  v[k].name, rate, burst, ls.n, ls.ok ? "OK" : "MISMATCH",
                  ls.mean, ls.p50, ls.p90, ls.p99, ls.p999, ls.p9999, ls.mx,
                  ls.addP50, ls.addP99, ls.cxlP50, ls.cxlP99, ls.matchP50,
                  ls.matchP99, ls.lateFrac * 100.0,
                  (unsigned long long)ls.maxBacklog);
              if (am)
                printf("  %-13s   amend p50 %6.1f p99 %8.1f p999 %9.1f max %10.1f\n",
                       "", ls.amdP50, ls.amdP99, ls.amdP999, ls.amdMax);
              fprintf(lcsv,
                      "%u,%s,%s,%.0f,%u,%d,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                      "2f,%.2f,%.4f,%llu,%.2f,%.2f,%.2f,%.2f\n",
                      nb, mixName[mixi], v[k].name, rate, burst, (int)ls.ok,
                      ls.n, ls.mean, ls.p50, ls.p90, ls.p99, ls.p999, ls.p9999,
                      ls.mx, ls.addP50, ls.addP99, ls.addP999, ls.addMax,
                      ls.cxlP50, ls.cxlP99, ls.cxlP999, ls.cxlMax, ls.matchP50,
                      ls.matchP99, ls.matchP999, ls.matchMax, ls.lateFrac,
                      (unsigned long long)ls.maxBacklog, ls.amdP50, ls.amdP99,
                      ls.amdP999, ls.amdMax);
            }
          }
        }
        fflush(stdout);
        fflush(lcsv);
      } else {
        std::vector<double> t[MAXV];
        OpLat ol[MAXV];
        for (int rep = 0; rep < R; ++rep)
          for (int k = 0; k < NV; ++k) t[k].push_back(v[k].thr(w));
        for (int k = 0; k < NV; ++k) ol[k] = v[k].lat(w, nsPerTick);
        calibrate();
        print_workload(nb, w, mixName[mixi]);
        for (int k = 0; k < NV; ++k) {
          std::sort(t[k].begin(), t[k].end());
          printf(
              "  %-13s thr ns/msg min %6.1f med %6.1f max %6.1f | lat mean "
              "%6.1f  p50 add %5.0f cxl %5.0f match %5.0f | p99 add %5.0f cxl "
              "%5.0f match %5.0f | mean add %5.1f cxl %5.1f match %5.1f | %8u "
              "slots %7.1f MB %s\n",
              v[k].name, t[k][0], t[k][R / 2], t[k][R - 1], ol[k].mean,
              ol[k].p50[0], ol[k].p50[1], ol[k].p50[2], ol[k].p99[0],
              ol[k].p99[1], ol[k].p99[2], ol[k].mu[0], ol[k].mu[1], ol[k].mu[2],
              v[k].hw, v[k].mb, v[k].ok ? "OK" : "MISMATCH");
          if (am)
            printf("  %-13s amend p50 %5.0f p99 %5.0f mean %5.1f\n", "",
                   ol[k].p50[3], ol[k].p99[3], ol[k].mu[3]);
          fprintf(csv,
                  "%u,%u,%s,%s,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%."
                  "1f,%u,%.1f,%d,%.2f,%.2f,%.2f,%.1f,%.1f,%.2f\n",
                  nb, w.liveTarget, mixName[mixi], v[k].name, t[k][0],
                  t[k][R / 2], t[k][R - 1], ol[k].mean, ol[k].p50[0],
                  ol[k].p50[1], ol[k].p50[2], ol[k].p99[0], ol[k].p99[1],
                  ol[k].p99[2], v[k].hw, v[k].mb, (int)v[k].ok, ol[k].mu[0],
                  ol[k].mu[1], ol[k].mu[2], ol[k].p50[3], ol[k].p99[3],
                  ol[k].mu[3]);
        }
        for (int k = 0; k < NV; ++k)
          for (const BinStat& b : ol[k].bins)
            fprintf(bcsv, "%u,%s,%s,%s,%s,%s,%s,%u,%.2f,%.1f,%.1f\n", nb,
                    mixName[mixi], v[k].name,
                    b.type == ADD      ? "add"
                    : b.type == CANCEL ? "cancel"
                    : b.type == AMEND  ? "amend"
                                       : "match",
                    kSizeBin[b.bin & 7], kDepthBin[(b.bin >> 3) & 3],
                    kQueueBin[b.type][(b.bin >> 5) & 3], b.n, b.mean, b.p50,
                    b.p99);
        fflush(stdout);
        fflush(csv);
        fflush(bcsv);
      }
    }
  fclose(csv);
  fclose(bcsv);
  if (lcsv) fclose(lcsv);
  for (int i = 0; i < 5; ++i) calibrate();
  auto spread = [](std::vector<double> x, const char* nm) {
    std::sort(x.begin(), x.end());
    printf(
        "noise %-4s n=%zu  min %.3f  med %.3f  max %.3f ns/op  (max/min "
        "%.2fx)\n",
        nm, x.size(), x[0], x[x.size() / 2], x.back(), x.back() / x[0]);
  };
  printf("\n");
  spread(calC, "cpu");
  spread(calM, "mem");
  printf("steal ticks during run: %llu\n",
         (unsigned long long)(steal_ticks() - steal0));
  std::ifstream mi("/proc/meminfo");
  std::string line;
  while (std::getline(mi, line))
    if (line.rfind("AnonHugePages", 0) == 0)
      printf("%s (at exit)\n", line.c_str());
  return 0;
}
#endif
