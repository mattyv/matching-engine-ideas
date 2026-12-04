// bitmap_sim.cpp - how many orders does a 64-byte node hold, for different ways
// of laying out the quantity bitmap and different ways of compacting nodes?
// Occupancy only: no timing, no SIMD, runs anywhere. Same workload generator,
// RNG and seeds as lob_bench.cpp.
//
// The layout being explored (Matt, 2 Dec 2026): split the bitmap word into
// chunks and give each chunk an offset. The first order in a chunk can be any
// size: its size goes in the offset and it takes one bit. Orders after it in
// the same chunk are plain unary, one bit per lot, a set bit ending each order.
// An order that does not fit in what is left of the chunk starts the next
// chunk.
//
//   sizes 100, 1, 100 with 8-bit chunks:
//     chunk 0: offset 99, bits 11000000   (the 100-lot order, then a 1-lot
//     order; 6 bits unused) chunk 1: offset 99, bits 10000000   (the second
//     100-lot order)
//
// A cancel only shifts bits inside its own chunk. A chunk with no orders left
// is removed and the chunks above it move down. Two nodes merge by putting
// one's chunks after the other's.
//
// A layout is: chunk width W bits, C chunks per node, the largest size one
// offset can carry, and T tags (the most orders a node can hold). Plain designs
// are special cases:
//   one chunk of 32 bits            = today's node32
//   T chunks of 1 bit               = a row with one entry per order (rt16,
//   bm256)
//
// Build: c++ -O2 -std=c++20 bench/bitmap_sim.cpp -o bitmap_sim     Run:
// ./bitmap_sim BOOKS MIX CHURN
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>
using u32 = uint32_t;
using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu, P = 128;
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
static u32 draw_qty(Rng& r, int mix) {
  if (mix == 0) return 1;
  if (mix == 1) {
    u32 q = 1;
    while (q < 20 && r.uni() < 0.7) ++q;
    return q;
  }
  if (mix == 2) return 40 + r.below(361);
  double u = r.uni();
  if (u < 0.50) return 1;
  if (u < 0.75) return 2 + r.below(4);
  if (u < 0.90) {
    u32 k = r.below(5);
    return k < 2 ? 10 : k == 2 ? 20 : 6 + r.below(15);
  }
  if (u < 0.98) {
    u32 k = r.below(5);
    return k == 0 ? 25 : k == 1 ? 50 : k == 2 ? 100 : 21 + r.below(80);
  }
  return 100 * (2 + r.below(9));
}
static u32 draw_match(Rng& r, int mix) {
  if (mix == 0) return 1 + r.below(5);
  if (mix == 1) return 1 + r.below(10);
  if (mix == 2) return 40 + r.below(361);
  return draw_qty(r, 3) + draw_qty(r, 3);
}
struct RO {
  u32 g, qty;
  bool alive;
};
static std::vector<RO> o;  // every order ever added; qty is what is left of it

struct Policy {
  std::string name;
  u32 W, C, offMax, T, minDiv;  // minDiv 0 = wait for empty; else merge when at
                                // most 1/minDiv used
  bool repack = false;  // true: compact by re-laying chunks greedily, instead
                        // of just concatenating chunk lists
  bool quiet = false;  // true: gate on exact T/2, T/4, T/8 occupancy instead of
                       // "at most 1/minDiv used"
  struct Node {
    u32 prev = NIL, next = NIL, level = 0, orders = 0;
    std::vector<std::vector<u32>> ch;
  };
  std::vector<Node> nodes;
  std::vector<u32> freeList, head, tail, nodeOf;
  u64 inUse = 0, moved = 0, events = 0, removes = 0, maxBurst = 0, attempts = 0,
      probes = 0;
  Policy(std::string n, u32 w, u32 c, u32 om, u32 t, u32 md)
      : name(std::move(n)), W(w), C(c), offMax(om), T(t), minDiv(md) {}
  void init(size_t levels) {
    head.assign(levels, NIL);
    tail.assign(levels, NIL);
  }
  u32 cost(u32 firstQty) const {
    return 1 + (firstQty - 1) / offMax;
  }  // chunks one leading order needs
  u32 used(const std::vector<u32>& c) const {
    u32 s = 1;
    for (size_t i = 1; i < c.size(); ++i) s += o[c[i]].qty;
    return s;
  }
  u32 layoutCost(const std::vector<std::vector<u32>>& ch) const {
    u32 s = 0;
    for (auto& c : ch) s += cost(o[c[0]].qty);
    return s;
  }
  u32 chunks(const Node& N) const { return layoutCost(N.ch); }
  // Lay a FIFO-ordered run of order ids into chunks from scratch, greedily: an
  // order joins the current chunk if what it would add still fits in W, else it
  // starts a new chunk.
  std::vector<std::vector<u32>> layout(const std::vector<u32>& ord) const {
    std::vector<std::vector<u32>> ch;
    u32 cur = 0;
    for (u32 e : ord) {
      if (!ch.empty() && cur + o[e].qty <= W) {
        ch.back().push_back(e);
        cur += o[e].qty;
      } else {
        ch.push_back({e});
        cur = 1;
      }
    }
    return ch;
  }
  // Flatten a node's chunks, optionally followed by a second node's, into one
  // ordered id list.
  std::vector<u32> flatten(const Node& A, const Node* B = nullptr) const {
    std::vector<u32> v;
    for (auto& c : A.ch)
      for (u32 e : c) v.push_back(e);
    if (B)
      for (auto& c : B->ch)
        for (u32 e : c) v.push_back(e);
    return v;
  }
  u32 alloc(u32 g) {
    u32 n;
    if (!freeList.empty()) {
      n = freeList.back();
      freeList.pop_back();
    } else {
      n = (u32)nodes.size();
      nodes.emplace_back();
    }
    nodes[n] = Node{};
    nodes[n].level = g;
    ++inUse;
    return n;
  }
  void drop(u32 n) {
    Node& N = nodes[n];
    u32 g = N.level;
    if (N.prev != NIL)
      nodes[N.prev].next = N.next;
    else
      head[g] = N.next;
    if (N.next != NIL)
      nodes[N.next].prev = N.prev;
    else
      tail[g] = N.prev;
    freeList.push_back(n);
    --inUse;
  }
  void add(u32 e, u32 g, u32 qty) {
    if (nodeOf.size() <= e) nodeOf.resize(e + 1, NIL);
    u32 n = tail[g];
    if (n != NIL && nodes[n].orders < T) {
      Node& N = nodes[n];
      if (used(N.ch.back()) + qty <= W) {
        N.ch.back().push_back(e);
        ++N.orders;
        nodeOf[e] = n;
        return;
      }
      if (chunks(N) + cost(qty) <= C) {
        N.ch.push_back({e});
        ++N.orders;
        nodeOf[e] = n;
        return;
      }
    }
    n = alloc(g);
    nodes[n].prev = tail[g];
    if (tail[g] != NIL)
      nodes[tail[g]].next = n;
    else
      head[g] = n;
    tail[g] = n;
    nodes[n].ch.push_back({e});
    nodes[n].orders = 1;
    nodeOf[e] = n;
  }
  bool fits(const Node& A, const Node& B) const {
    if (A.orders + B.orders > T) return false;
    return repack ? layoutCost(layout(flatten(A, &B))) <= C
                  : chunks(A) + chunks(B) <= C;
  }
  void burst(u64 k) {
    moved += k;
    ++events;
    if (k > maxBurst) maxBurst = k;
  }
  void remove(u32 e) {
    ++removes;
    u32 n = nodeOf[e];
    Node& N = nodes[n];
    for (size_t c = 0; c < N.ch.size(); ++c) {
      auto& v = N.ch[c];
      bool hit = false;
      for (size_t i = 0; i < v.size(); ++i)
        if (v[i] == e) {
          v.erase(v.begin() + (long)i);
          hit = true;
          break;
        }
      if (hit) {
        if (v.empty()) N.ch.erase(N.ch.begin() + (long)c);
        break;
      }
    }
    if (--N.orders == 0) {
      drop(n);
      return;
    }
    if (!minDiv) return;  // merging disabled
    if (quiet) {          // calmer trigger: exact T/2, T/4, T/8 only
      if (N.orders != T / 2 && N.orders != T / 4 && N.orders != T / 8) return;
    } else {
      if (N.orders * minDiv > T) return;  // still more than 1/minDiv used
      if (!repack && chunks(N) * minDiv > C)
        return;  // (chunk count only matters without repack)
    }
    ++attempts;
    u32 p = N.prev, x = N.next;
    bool absorbed = false;
    if (p != NIL) {
      ++probes;
      if (fits(nodes[p], N)) {
        for (auto& c : N.ch)
          for (u32 q : c) nodeOf[q] = p;
        if (repack)
          nodes[p].ch = layout(flatten(nodes[p], &N));
        else
          for (auto& c : N.ch) nodes[p].ch.push_back(std::move(c));
        nodes[p].orders += N.orders;
        burst(N.orders);
        drop(n);
        absorbed = true;
      }
    }
    if (!absorbed && x != NIL) {
      ++probes;
      if (fits(N, nodes[x])) {
        for (auto& c : N.ch)
          for (u32 q : c) nodeOf[q] = x;
        if (repack)
          nodes[x].ch = layout(flatten(N, &nodes[x]));
        else {
          auto& xc = nodes[x].ch;
          xc.insert(xc.begin(), N.ch.begin(), N.ch.end());
        }
        nodes[x].orders += N.orders;
        burst(N.orders);
        drop(n);
        absorbed = true;
      }
    }
    if (!absorbed && repack) {
      N.ch = layout(flatten(N));  // neither neighbour can take it; just repack
                                  // this node's own chunks
    }
  }
};

int main(int argc, char** argv) {
  u32 nBooks = argc > 1 ? (u32)atoi(argv[1]) : 1;
  int mix = argc > 2 ? atoi(argv[2]) : 0;
  double churn = argc > 3 ? atof(argv[3]) : 10.0;
  u32 perBook = 10000;
  size_t timed = 2000000;
  double loc = 0.5;
  struct L {
    const char* n;
    u32 W, C, om, T;
  };
  const L layouts[] = {
      {"rt16: 16 entries", 1, 16, 65535, 16},
      {"bm256: 20 entries", 1, 20, 16383, 20},
      {"node32: one 32-bit word + offset", 32, 1, 65535, 32},
      {"4 chunks of 16, 16-bit offsets", 16, 4, 65536, 32},
      {"8 chunks of 8, 8-bit offsets", 8, 8, 256, 32},
      {"8 chunks of 8, 16-bit offsets", 8, 8, 65536, 24},
      {"16 chunks of 4, 8-bit offsets", 4, 16, 256, 24},
  };
  std::vector<Policy> pol;
  for (auto& l : layouts) {
    pol.emplace_back(std::string(l.n), l.W, l.C, l.om, l.T, 0u);
    pol.emplace_back(std::string(l.n) + ", merge", l.W, l.C, l.om, l.T, 2u);
    if (l.W > 1) {
      pol.emplace_back(std::string(l.n) + ", merge+repack", l.W, l.C, l.om, l.T,
                       2u);
      pol.back().repack = true;
    }
    pol.emplace_back(std::string(l.n) + ", merge quiet", l.W, l.C, l.om, l.T,
                     2u);
    pol.back().quiet = true;
    if (l.W > 1) {
      pol.emplace_back(std::string(l.n) + ", merge+repack quiet", l.W, l.C,
                       l.om, l.T, 2u);
      pol.back().repack = true;
      pol.back().quiet = true;
    }
  }
  size_t G = (size_t)nBooks * P;
  for (auto& p : pol) p.init(G);
  Rng r(99 + nBooks * 7 + (u64)mix);
  u32 target = nBooks * perBook;
  std::vector<std::deque<u32>> q(G);
  std::vector<u64> tot(G, 0);
  std::vector<u32> live, pos;
  std::vector<u32> recent(4096, NIL);
  u32 rc = 0;
  auto pick_book = [&]() {
    double u = r.uni();
    u32 b = (u32)(nBooks * u * u);
    return b >= nBooks ? nBooks - 1 : b;
  };
  auto kill = [&](u32 e) {
    u32 p = pos[e], last = live.back();
    live[p] = last;
    pos[last] = p;
    live.pop_back();
    pos[e] = NIL;
    o[e].alive = false;
    for (auto& pl : pol) pl.remove(e);
  };
  auto do_add = [&]() {
    u32 book = pick_book();
    double u = r.uni();
    u32 price = (u32)(P * u * u);
    if (price >= P) price = P - 1;
    u32 g = book * P + price, qty = draw_qty(r, mix), e = (u32)o.size();
    o.push_back({g, qty, true});
    q[g].push_back(e);
    tot[g] += qty;
    pos.push_back((u32)live.size());
    live.push_back(e);
    recent[rc++ & 4095] = e;
    for (auto& pl : pol) pl.add(e, g, qty);
  };
  auto do_cancel = [&]() {
    u32 e = NIL;
    if (loc > 0 && r.uni() < loc)
      for (int k = 0; k < 4 && e == NIL; ++k) {
        u32 cand = recent[r.below(4096)];
        if (cand != NIL && o[cand].alive) e = cand;
      }
    if (e == NIL) e = live[r.below((u32)live.size())];
    tot[o[e].g] -= o[e].qty;
    kill(e);
  };
  auto do_match = [&]() {
    u32 book = pick_book(), Q = draw_match(r, mix);
    for (u32 p = 0; p < P && Q; ++p) {
      size_t g = (size_t)book * P + p;
      while (tot[g] && Q) {
        u32 e = q[g].front();
        if (!o[e].alive) {
          q[g].pop_front();
          continue;
        }
        u32 t = Q < o[e].qty ? Q : o[e].qty;
        if (t == o[e].qty) {
          tot[g] -= t;
          Q -= t;
          kill(e);
          o[e].qty = 0;
          q[g].pop_front();
        } else {
          o[e].qty -= t;
          tot[g] -= t;
          Q -= t;
        }
      }
    }
  };
  auto step = [&]() {
    double u = r.uni();
    if (u < 0.05) {
      do_match();
      return;
    }
    double pAdd = live.size() < target ? 0.6 : 0.4;
    if (live.empty() || r.uni() < pAdd)
      do_add();
    else
      do_cancel();
  };
  while (live.size() < target) do_add();
  size_t churnMsgs = (size_t)(churn * 2.1 * target);
  for (size_t i = 0; i < churnMsgs + timed; ++i) step();

  const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  printf(
      "books=%u mix=%s churn=%.0f  live orders=%zu   (every node is 64 "
      "bytes)\n",
      nBooks, mixName[mix], churn, live.size());
  printf("  %-56s %11s %10s %12s %14s %9s %11s %13s\n", "layout", "orders/node",
         "bytes/ord", "moved/remove", "merge every", "max moved",
         "tries/remove", "probes/remove");
  for (auto& p : pol) {
    double opn = (double)live.size() / (double)p.inUse;
    printf(
        "  %-56s %11.2f %10.1f %12.3f %14s %9llu %11.3f %13.3f\n",
        p.name.c_str(), opn, 64.0 / opn, (double)p.moved / (double)p.removes,
        p.events ? (std::to_string(p.removes / p.events) + " removes").c_str()
                 : "-",
        (unsigned long long)p.maxBurst, (double)p.attempts / (double)p.removes,
        (double)p.probes / (double)p.removes);
  }
  return 0;
}
