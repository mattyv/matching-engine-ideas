// fill_sim.cpp - how full do nodes stay? A portable model of the benchmark's
// workload that tracks node occupancy only, with no timing and no SIMD, so it
// runs anywhere (including an ARM Mac). It replays the same generator as
// lob_bench.cpp (same RNG, same seeds) and applies each node-management policy
// to it.
//
// Build: c++ -O2 -std=c++20 bench/fill_sim.cpp -o fill_sim
// Run:   ./fill_sim BOOKS MIX CHURN        e.g. ./fill_sim 1 0 2     (mix: 0
// 1-lots ... 3 mixed)
//
// Check against the real benchmark: at 1 book, mix 0, churn 2 the peak node
// counts must equal lob_bench's "slots" column (rt16 2609, rt8 4847 in run 6).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>
using u8 = uint8_t;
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

// One node-management policy. Nodes hold live orders in queue order; only
// counts matter here.
struct Policy {
  // LOTS: capacity counted in lots and never reused (the masked unary bitmap).
  enum Kind { APPEND, TOMBSTONE, MERGE, REUSE, GAPPED, LOTS } kind;
  std::string name;
  u32 cap, trig = 0, limit = 0;
  // GAPPED: a zone holds up to `limit` windows of `trig` consecutive arrival
  // numbers and up to `cap` live orders. Dead stretches between windows are
  // recorded as gaps, so an order's arrival number still finds it after zones
  // are merged.
  std::vector<u32> lseq, seqOf;
  struct Node {
    u32 prev = NIL, next = NIL, level = 0, used = 0;
    std::vector<u32> m;
  };
  std::vector<Node> nodes;
  std::vector<u32> freeList, head, tail, nodeOf;
  std::vector<std::vector<u32>>
      open;  // REUSE: nodes with a free slot, per level
  u64 inUse = 0, peak = 0, moves = 0, merges = 0, removes = 0;
  Policy(Kind k, std::string n, u32 c, u32 t = 0, u32 l = 0)
      : kind(k), name(std::move(n)), cap(c), trig(t), limit(l) {}
  void init(size_t levels) {
    head.assign(levels, NIL);
    tail.assign(levels, NIL);
    lseq.assign(levels, 0);
    if (kind == REUSE) open.resize(levels);
  }
  u32 win(u32 e) const { return seqOf[e] / trig; }
  u32 wins(const Node& N) const {
    u32 c = 0, last = NIL;
    for (u32 q : N.m) {
      u32 w = win(q);
      if (w != last) {
        ++c;
        last = w;
      }
    }
    return c;
  }
  bool can_merge(const Node& A,
                 const Node& B) const {  // A before B in the queue
    if (A.m.size() + B.m.size() > cap) return false;
    u32 shared =
        (!A.m.empty() && !B.m.empty() && win(A.m.back()) == win(B.m.front()))
            ? 1
            : 0;
    return wins(A) + wins(B) - shared <= limit;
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
    if (++inUse > peak) peak = inUse;
    return n;
  }
  void link_tail(u32 n, u32 g) {
    nodes[n].prev = tail[g];
    if (tail[g] != NIL)
      nodes[tail[g]].next = n;
    else
      head[g] = n;
    tail[g] = n;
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
    if (nodeOf.size() <= e) {
      nodeOf.resize(e + 1, NIL);
      seqOf.resize(e + 1, 0);
    }
    seqOf[e] = lseq[g]++;
    u32 n = NIL;
    if (kind == REUSE) {
      auto& o = open[g];
      if (!o.empty())
        n = o.back();
      else {
        n = alloc(g);
        link_tail(n, g);
        o.push_back(n);
      }
      nodes[n].m.push_back(e);
      if (nodes[n].m.size() == cap) o.pop_back();
    } else {
      n = tail[g];
      bool room = n != NIL && (kind == TOMBSTONE ? nodes[n].used < cap
                               : kind == LOTS    ? nodes[n].used + qty <= cap
                                                 : nodes[n].m.size() < cap);
      if (room && kind == GAPPED && !nodes[n].m.empty() &&
          win(nodes[n].m.back()) != seqOf[e] / trig && wins(nodes[n]) >= limit)
        room = false;
      if (!room) {
        n = alloc(g);
        link_tail(n, g);
      }
      nodes[n].m.push_back(e);
      nodes[n].used += kind == LOTS ? (qty > cap ? cap : qty) : 1;
    }
    nodeOf[e] = n;
  }
  void remove(u32 e) {
    ++removes;
    u32 n = nodeOf[e];
    Node& N = nodes[n];
    u32 g = N.level;
    bool wasFull = N.m.size() == cap;
    for (size_t i = 0; i < N.m.size(); ++i)
      if (N.m[i] == e) {
        N.m.erase(N.m.begin() + (long)i);
        break;
      }
    if (kind == REUSE) {
      auto& o = open[g];
      if (N.m.empty()) {
        for (size_t i = 0; i < o.size(); ++i)
          if (o[i] == n) {
            o.erase(o.begin() + (long)i);
            break;
          }
        if (wasFull) {
        }
        drop(n);
      } else if (wasFull)
        o.push_back(n);
      return;
    }
    if (N.m.empty()) {
      drop(n);
      return;
    }
    if (kind == GAPPED) {
      u32 p = N.prev, x = N.next;
      if (p != NIL && can_merge(nodes[p], N)) {
        for (u32 q : N.m) {
          nodes[p].m.push_back(q);
          nodeOf[q] = p;
        }
        moves += N.m.size();
        ++merges;
        N.m.clear();
        drop(n);
      } else if (x != NIL && can_merge(N, nodes[x])) {
        auto& xm = nodes[x].m;
        xm.insert(xm.begin(), N.m.begin(), N.m.end());
        for (u32 q : N.m) nodeOf[q] = x;
        moves += N.m.size();
        ++merges;
        N.m.clear();
        drop(n);
      }
      return;
    }
    if (kind == MERGE && N.m.size() <= trig) {
      u32 p = N.prev, x = N.next;
      if (p != NIL &&
          nodes[p].m.size() + N.m.size() <=
              limit) {  // append this node's orders to the previous node
        for (u32 q : N.m) {
          nodes[p].m.push_back(q);
          nodeOf[q] = p;
        }
        moves += N.m.size();
        ++merges;
        N.m.clear();
        drop(n);
      } else if (x != NIL &&
                 nodes[x].m.size() + N.m.size() <=
                     limit) {  // or put them at the front of the next node
        auto& xm = nodes[x].m;
        xm.insert(xm.begin(), N.m.begin(), N.m.end());
        for (u32 q : N.m) nodeOf[q] = x;
        moves += N.m.size();
        ++merges;
        N.m.clear();
        drop(n);
      }
    }
  }
};

int main(int argc, char** argv) {
  u32 nBooks = argc > 1 ? (u32)atoi(argv[1]) : 1;
  int mix = argc > 2 ? atoi(argv[2]) : 0;
  double churn = argc > 3 ? atof(argv[3]) : 2.0;
  u32 perBook = 10000;
  size_t timed = 2000000;
  double loc = 0.5;
  std::vector<Policy> pol;
  for (u32 k : {1u, 2u, 4u, 8u})
    pol.emplace_back(Policy::APPEND,
                     "small nodes of " + std::to_string(k) + ", gap closed", k);
  pol.emplace_back(Policy::APPEND, "rt16 today (16, tail refills)", 16);
  pol.emplace_back(Policy::APPEND, "bm256 today (20, tail refills)", 20);
  pol.emplace_back(Policy::TOMBSTONE, "rt8 today (8, tombstones)", 8);
  pol.emplace_back(Policy::MERGE, "16 + merge at <=4 into <=12", 16, 4, 12);
  pol.emplace_back(Policy::MERGE, "16 + merge at <=8 into <=16", 16, 8, 16);
  pol.emplace_back(Policy::MERGE, "20 + merge at <=10 into <=20", 20, 10, 20);
  pol.emplace_back(Policy::LOTS, "masked unary bitmap, 64 lots", 64);
  pol.emplace_back(Policy::TOMBSTONE, "byte chunks, 16 slots, tombstones", 16);
  pol.emplace_back(Policy::TOMBSTONE, "byte chunks, 32 slots, tombstones", 32);
  pol.emplace_back(Policy::GAPPED, "gapped: 16 orders, 5 windows of 16", 16, 16,
                   5);
  pol.emplace_back(Policy::GAPPED, "gapped: 16 orders, 10 windows of 8", 16, 8,
                   10);
  pol.emplace_back(Policy::GAPPED, "gapped: 20 orders, 5 windows of 16", 20, 16,
                   5);
  pol.emplace_back(Policy::REUSE, "16 + slot reuse", 16);
  pol.emplace_back(Policy::REUSE, "8 + slot reuse", 8);
  size_t G = (size_t)nBooks * P;
  for (auto& p : pol) p.init(G);

  struct RO {
    u32 g, qty;
    bool alive;
  };
  Rng r(99 + nBooks * 7 + (u64)mix);
  u32 target = nBooks * perBook;
  std::vector<RO> o;
  std::vector<std::deque<u32>> q(G);
  std::vector<u64> tot(G, 0);
  std::vector<u32> live, pos;
  std::vector<u32> recent(4096, NIL);
  u32 rc = 0;
  u64 nCancel = 0;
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
    ++nCancel;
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
        o[e].qty -= t;
        tot[g] -= t;
        Q -= t;
        if (o[e].qty == 0) {
          kill(e);
          q[g].pop_front();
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

  printf("books=%u mix=%d churn=%.0f  live orders=%zu\n", nBooks, mix, churn,
         live.size());
  printf("  %-36s %10s %10s %11s %11s %12s\n", "policy", "peak nodes",
         "nodes now", "orders/node", "fill", "moves/cancel");
  for (auto& p : pol)
    printf("  %-36s %10llu %10llu %11.2f %10.0f%% %12.3f\n", p.name.c_str(),
           (unsigned long long)p.peak, (unsigned long long)p.inUse,
           (double)live.size() / (double)p.inUse,
           100.0 * (double)live.size() / ((double)p.inUse * p.cap),
           (double)p.moves / (double)p.removes);
  return 0;
}
