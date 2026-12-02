// bitmap_sim.cpp - how full do unary-bitmap nodes stay, for different word sizes and different
// ways of compacting them? Occupancy only: no timing, no SIMD, runs anywhere.
// Same workload generator, RNG and seeds as lob_bench.cpp.
//
// A node holds a bitmap of W bits (one bit per lot, a set bit ends an order) and up to W orders.
// Cancelling closes the gap inside the node, as the real bitmap does. An order bigger than W lots
// gets a node to itself, as the real design does.
//
// Compaction policies:
//   none    a node is only freed when its last order goes (what the code does today)
//   merge   when a node drops below MIN orders and it and a neighbour fit in one node, pour them together
//   btree   as merge, and if neither neighbour can absorb it, take orders from the fuller neighbour
//           until the two are level (every node except the tail then holds at least MIN orders,
//           or is as full as its lots allow)
//
// Build: c++ -O2 -std=c++20 bench/bitmap_sim.cpp -o bitmap_sim     Run: ./bitmap_sim BOOKS MIX CHURN
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>
using u32 = uint32_t; using u64 = uint64_t;
static const u32 NIL = 0xFFFFFFFFu, P = 128;
struct Rng {
  u64 s;
  explicit Rng(u64 seed) : s(seed * 0x9E3779B97F4A7C15ULL + 1) {}
  u64 next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
  u32 below(u32 n) { return (u32)((next() >> 32) * (u64)n >> 32); }
};
static u32 draw_qty(Rng& r, int mix) {
  if (mix == 0) return 1;
  if (mix == 1) { u32 q = 1; while (q < 20 && r.uni() < 0.7) ++q; return q; }
  if (mix == 2) return 40 + r.below(361);
  double u = r.uni();
  if (u < 0.50) return 1;
  if (u < 0.75) return 2 + r.below(4);
  if (u < 0.90) { u32 k = r.below(5); return k < 2 ? 10 : k == 2 ? 20 : 6 + r.below(15); }
  if (u < 0.98) { u32 k = r.below(5); return k == 0 ? 25 : k == 1 ? 50 : k == 2 ? 100 : 21 + r.below(80); }
  return 100 * (2 + r.below(9));
}
static u32 draw_match(Rng& r, int mix) {
  if (mix == 0) return 1 + r.below(5);
  if (mix == 1) return 1 + r.below(10);
  if (mix == 2) return 40 + r.below(361);
  return draw_qty(r, 3) + draw_qty(r, 3);
}
struct RO { u32 g, qty; bool alive; };
static std::vector<RO> o;  // every order ever added; qty is what is left of it

struct Policy {
  enum Mode { NONE, MERGE, BTREE } mode; u32 W, minOrders; std::string name;
  struct Node { u32 prev = NIL, next = NIL, level = 0; bool over = false; std::vector<u32> m; };
  std::vector<Node> nodes; std::vector<u32> freeList, head, tail, nodeOf;
  u64 inUse = 0, peak = 0, moved = 0, events = 0, removes = 0, maxBurst = 0;
  Policy(Mode md, u32 w, u32 mn) : mode(md), W(w), minOrders(mn) {
    name = std::to_string(w) + "-bit, " + (md == NONE ? "wait for empty" : md == MERGE ? "merge below " + std::to_string(mn) : "merge or level below " + std::to_string(mn));
  }
  void init(size_t levels) { head.assign(levels, NIL); tail.assign(levels, NIL); }
  u32 lots(const Node& N) const { u32 s = 0; for (u32 e : N.m) s += o[e].qty; return s; }
  u32 alloc(u32 g) {
    u32 n; if (!freeList.empty()) { n = freeList.back(); freeList.pop_back(); } else { n = (u32)nodes.size(); nodes.emplace_back(); }
    nodes[n] = Node{}; nodes[n].level = g; if (++inUse > peak) peak = inUse; return n;
  }
  void drop(u32 n) {
    Node& N = nodes[n]; u32 g = N.level;
    if (N.prev != NIL) nodes[N.prev].next = N.next; else head[g] = N.next;
    if (N.next != NIL) nodes[N.next].prev = N.prev; else tail[g] = N.prev;
    freeList.push_back(n); --inUse;
  }
  void add(u32 e, u32 g, u32 qty) {
    if (nodeOf.size() <= e) nodeOf.resize(e + 1, NIL);
    u32 n = tail[g];
    bool room = n != NIL && !nodes[n].over && qty <= W && nodes[n].m.size() < W && lots(nodes[n]) + qty <= W;
    if (!room) {
      n = alloc(g); nodes[n].over = qty > W;
      nodes[n].prev = tail[g]; if (tail[g] != NIL) nodes[tail[g]].next = n; else head[g] = n; tail[g] = n;
    }
    nodes[n].m.push_back(e); nodeOf[e] = n;
  }
  bool fits(const Node& A, const Node& B) const { return !A.over && !B.over && A.m.size() + B.m.size() <= W && lots(A) + lots(B) <= W; }
  void burst(u64 k) { moved += k; ++events; if (k > maxBurst) maxBurst = k; }
  void remove(u32 e) {
    ++removes; u32 n = nodeOf[e]; Node& N = nodes[n];
    for (size_t i = 0; i < N.m.size(); ++i) if (N.m[i] == e) { N.m.erase(N.m.begin() + (long)i); break; }
    if (N.m.empty()) { drop(n); return; }
    if (mode == NONE || N.over || N.m.size() >= minOrders) return;
    u32 p = N.prev, x = N.next;
    if (p != NIL && fits(nodes[p], N)) {                       // pour this node into the one before it
      for (u32 q : N.m) { nodes[p].m.push_back(q); nodeOf[q] = p; } burst(N.m.size()); N.m.clear(); drop(n); return;
    }
    if (x != NIL && fits(N, nodes[x])) {                       // or pour it into the front of the one after
      auto& xm = nodes[x].m; xm.insert(xm.begin(), N.m.begin(), N.m.end()); for (u32 q : N.m) nodeOf[q] = x;
      burst(N.m.size()); N.m.clear(); drop(n); return;
    }
    if (mode != BTREE) return;
    // Neither neighbour can absorb it: take orders from the fuller neighbour until they are level.
    u32 d = NIL; bool fromPrev = false;
    if (p != NIL && !nodes[p].over) { d = p; fromPrev = true; }
    if (x != NIL && !nodes[x].over && (d == NIL || nodes[x].m.size() > nodes[d].m.size())) { d = x; fromPrev = false; }
    if (d == NIL) return;
    Node& D = nodes[d]; u64 k = 0; u32 mine = lots(N);
    while (D.m.size() > N.m.size() + 1) {
      u32 q = fromPrev ? D.m.back() : D.m.front();
      if (mine + o[q].qty > W) break;
      if (fromPrev) { D.m.pop_back(); N.m.insert(N.m.begin(), q); } else { D.m.erase(D.m.begin()); N.m.push_back(q); }
      nodeOf[q] = n; mine += o[q].qty; ++k;
    }
    if (k) burst(k);
  }
};

int main(int argc, char** argv) {
  u32 nBooks = argc > 1 ? (u32)atoi(argv[1]) : 1; int mix = argc > 2 ? atoi(argv[2]) : 0; double churn = argc > 3 ? atof(argv[3]) : 10.0;
  u32 perBook = 10000; size_t timed = 2000000; double loc = 0.5;
  std::vector<Policy> pol;
  for (u32 w : {8u, 16u, 32u, 64u}) {
    pol.emplace_back(Policy::NONE, w, 0);
    pol.emplace_back(Policy::MERGE, w, w / 4);
    pol.emplace_back(Policy::MERGE, w, w / 2);
    pol.emplace_back(Policy::BTREE, w, w / 2);
  }
  size_t G = (size_t)nBooks * P; for (auto& p : pol) p.init(G);
  Rng r(99 + nBooks * 7 + (u64)mix);
  u32 target = nBooks * perBook;
  std::vector<std::deque<u32>> q(G); std::vector<u64> tot(G, 0);
  std::vector<u32> live, pos; std::vector<u32> recent(4096, NIL); u32 rc = 0; u64 liveLots = 0;
  auto pick_book = [&]() { double u = r.uni(); u32 b = (u32)(nBooks * u * u); return b >= nBooks ? nBooks - 1 : b; };
  auto kill = [&](u32 e) {
    u32 p = pos[e], last = live.back(); live[p] = last; pos[last] = p; live.pop_back(); pos[e] = NIL; o[e].alive = false;
    for (auto& pl : pol) pl.remove(e);
  };
  auto do_add = [&]() {
    u32 book = pick_book(); double u = r.uni(); u32 price = (u32)(P * u * u); if (price >= P) price = P - 1;
    u32 g = book * P + price, qty = draw_qty(r, mix), e = (u32)o.size();
    o.push_back({g, qty, true}); q[g].push_back(e); tot[g] += qty; liveLots += qty;
    pos.push_back((u32)live.size()); live.push_back(e); recent[rc++ & 4095] = e;
    for (auto& pl : pol) pl.add(e, g, qty);
  };
  auto do_cancel = [&]() {
    u32 e = NIL;
    if (loc > 0 && r.uni() < loc)
      for (int k = 0; k < 4 && e == NIL; ++k) { u32 cand = recent[r.below(4096)]; if (cand != NIL && o[cand].alive) e = cand; }
    if (e == NIL) e = live[r.below((u32)live.size())];
    tot[o[e].g] -= o[e].qty; liveLots -= o[e].qty; kill(e);
  };
  auto do_match = [&]() {
    u32 book = pick_book(), Q = draw_match(r, mix);
    for (u32 p = 0; p < P && Q; ++p) {
      size_t g = (size_t)book * P + p;
      while (tot[g] && Q) {
        u32 e = q[g].front();
        if (!o[e].alive) { q[g].pop_front(); continue; }
        u32 t = Q < o[e].qty ? Q : o[e].qty;
        o[e].qty -= t; tot[g] -= t; Q -= t; liveLots -= t;
        if (o[e].qty == 0) { kill(e); q[g].pop_front(); }
      }
    }
  };
  auto step = [&]() {
    double u = r.uni();
    if (u < 0.05) { do_match(); return; }
    double pAdd = live.size() < target ? 0.6 : 0.4;
    if (live.empty() || r.uni() < pAdd) do_add(); else do_cancel();
  };
  while (live.size() < target) do_add();
  size_t churnMsgs = (size_t)(churn * 2.1 * target);
  for (size_t i = 0; i < churnMsgs + timed; ++i) step();

  printf("books=%u mix=%d churn=%.0f  live orders=%zu  live lots=%llu\n", nBooks, mix, churn, live.size(), (unsigned long long)liveLots);
  printf("  %-34s %9s %11s %10s %12s %12s %9s\n", "policy", "nodes", "orders/node", "bytes/ord", "moved/remove", "event every", "max burst");
  for (auto& p : pol) {
    // hot node: 20 bytes of header (links, level, free tags, offset) + the bitmap + one tag byte per slot, rounded to 8
    u32 bytes = (20 + p.W / 8 + p.W + 7) & ~7u;
    double opn = (double)live.size() / (double)p.inUse;
    printf("  %-34s %9llu %11.2f %10.1f %12.3f %12s %9llu\n", p.name.c_str(), (unsigned long long)p.inUse, opn, bytes / opn,
           (double)p.moved / (double)p.removes, p.events ? (std::to_string(p.removes / p.events) + " removes").c_str() : "-", (unsigned long long)p.maxBurst);
  }
  return 0;
}
