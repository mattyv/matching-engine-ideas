// rt16_engine_check.cpp - proves include/lob/rt16_engine.hpp matches
// lob_bench.cpp's reference model.
//
// Build: g++ -O2 -march=native -std=c++26 -Iinclude
// bench/rt16_engine_check.cpp -o rt16_engine_check Run:   ./rt16_engine_check
//
// Reuses lob_bench.cpp's generate()/Workload/Msg/mix() (via LOB_NO_MAIN, as
// lob_gbench.cpp does) so the same reference checksum and lots total that the
// benchmark's own correctness check uses are the ones compared against here.
// The header has no checksum logic of its own -- this program supplies the fill
// callback and does the accumulation.
//
// The benchmark's books are one-sided; the engine's are two-sided
// instruments. This program maps benchmark book b onto instrument b, always
// resting a benchmark ADD on the SELL side at its given price, and running a
// benchmark MATCH(book, qty) as an immediate_or_cancel BUY at the most
// aggressive price (levels_per_book - 1), which can only ever trade against
// those resting sells -- the buy side is never otherwise touched, so it never
// itself rests or crosses. For each (book count, size mix) this replays the
// generated workload through lob::rt16_engine<> (default config == "rt16td":
// tail cache + ID table + deferred merging) twice -- once plainly, once
// driving it through process() in blocks of mixed sizes, which must not change
// the result -- and through five other configs: four that each flip one knob off (or, for
// merge_delay, to immediate merging) -- tail_cache=false, merge=false,
// id_table=false with merge=false, and merge_delay=0 -- and one, WideBook,
// with levels_per_book = 200 (not a multiple of 64, and more than the two
// occupancy words 128 needs), proving the header's occupancy bitmap
// genuinely works for any levels_per_book rather than only the default's
// 128. One "OK"/"MISMATCH" line is printed per (books, mix, config); the
// process exits non-zero if any mismatched.
//
// Handle convention: this program replays under the equivalent of the
// benchmark's table=all mode (the default -- table=live is a harness-only
// indirection through g_slotOf/tix() that the header does not implement).
// The handle each BookConfig's add() returns -- a caller-assigned (node, tag)
// without the ID table, or an engine-assigned ticket with it -- is what gets
// passed to cancel(); the external order id (Msg::ext) is only ever carried
// through as the client id reported on a fill, never used to index anything.
#define LOB_NO_MAIN
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "lob/rt16_engine.hpp"
#include "lob_bench.cpp"

namespace {

// Sized for this program's own worst case: nb=100 books, 10,000 orders per
// book (liveTarget 1,000,000), with the same 2x + slack margin the
// benchmark's own node-capacity formula uses. replay() checks a workload
// against these before running it, and exits loudly rather than silently
// running out if a workload ever needs more.
constexpr std::size_t kCheckNodeCapacity = 2'200'000;
constexpr std::size_t kCheckMaxLiveOrders = 2'200'000;

struct Default : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct NoTailCache : lob::rt16_default_policy {
  static constexpr bool tail_cache = false;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct MergeOff : lob::rt16_default_policy {
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct NoTable : lob::rt16_default_policy {
  static constexpr bool id_table = false;
  static constexpr bool merge = false;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  // Unused without the table; the concept allows any value here.
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct ImmediateMerge : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 0;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
// Exercises the per-book occupancy bitmap at a levels_per_book that is neither
// 64 nor a multiple of it (200, needing four 64-bit words where the default 128
// needs exactly two). The workload's prices are all below P (128), so they fit
// within this wider level space unchanged.
struct WideBook : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};

// Replays the whole workload (warm-up churn, then the timed messages) through
// one lob::rt16_engine<BookConfig>, reproducing the benchmark's checksum
// formula via the fill callback, and reports whether the final checksum and
// resting-lots total match the reference model.
// With `recorded` null, calls add/cancel one by one and stores in `recorded`
// the handle each message uses. With it set, feeds the same messages through
// process() in blocks of varying size.
template <class BookConfig>
bool replay(const Workload& w, std::vector<std::uint64_t>* recorded,
            bool use_process, const char* label, u32 nb, int mixIdx) {
  using Book = lob::rt16_engine<BookConfig>;
  using Handle = typename Book::handle;
  using Side = typename Book::side;
  using Tif = typename Book::time_in_force;
  using OrderId = typename BookConfig::order_id;
  static_assert(Book::levels_per_book >= P,
                "rt16_engine_check: a BookConfig's levels_per_book must be at "
                "least as wide as the "
                "workload's own P, or generated prices will not fit");
  // node_capacity and max_live_orders are fixed on BookConfig now, not
  // constructor arguments -- check this workload against them rather than
  // sizing an argument.
  const std::size_t neededNodes =
      static_cast<std::size_t>(2 * w.liveTarget + 65536);
  if (neededNodes > Book::node_capacity ||
      (Book::has_id_table &&
       static_cast<std::size_t>(w.liveTarget) > Book::max_live_orders)) {
    std::fprintf(stderr,
                 "%-28s books=%-4u mix=%d  needs more capacity than its "
                 "policy provides (liveTarget=%llu, node_capacity=%zu, "
                 "max_live_orders=%zu) -- raise them\n",
                 label, nb, mixIdx, (unsigned long long)w.liveTarget,
                 Book::node_capacity, Book::max_live_orders);
    std::exit(1);
  }
  Book b(w.nBooks);
  std::vector<Handle> h(w.nAdds);
  // The generator never gave a CANCEL message its order's book (the old
  // single-sided engine's cancel() didn't take one), so this program must
  // remember it itself, keyed by the same external id as `h`.
  std::vector<u32> extBook(w.nAdds);
  u64 cks = 0;
  auto fillcb = [&](OrderId id, std::uint32_t qty, std::uint32_t /*price*/,
                    std::uint32_t /*leaves*/) {
    cks += mix(static_cast<u64>(id)) * static_cast<u64>(qty);
  };
  auto restfill = [](OrderId, std::uint32_t, std::uint32_t, std::uint32_t) {};
  const size_t n = w.msgs.size();
  if (use_process) {
    std::vector<lob::request> reqs(n);
    for (size_t i = 0; i < n; ++i) {
      const Msg& m = w.msgs[i];
      lob::request q{};
      q.instrument = m.book;
      q.price = m.price;
      q.qty = m.qty;
      q.side = static_cast<std::uint8_t>(Side::sell);
      if (m.type == ADD) {
        q.type = static_cast<std::uint8_t>(lob::request_type::add);
        q.order_id = m.ext;
      } else if (m.type == CANCEL) {
        q.type = static_cast<std::uint8_t>(lob::request_type::cancel);
        q.handle = (*recorded)[i];
      } else {
        q.type = static_cast<std::uint8_t>(lob::request_type::add);
        q.side = static_cast<std::uint8_t>(Side::buy);
        q.price = Book::levels_per_book - 1;
        q.tif = static_cast<std::uint8_t>(Tif::immediate_or_cancel);
      }
      reqs[i] = q;
    }
    // A cancel names its order's book, which only the order's add knows.
    for (size_t i = 0; i < n; ++i) {
      const Msg& m = w.msgs[i];
      if (m.type == ADD) {
        extBook[m.ext] = m.book;
      } else if (m.type == CANCEL) {
        reqs[i].instrument = extBook[m.ext];
      }
    }
    static constexpr size_t cuts[] = {64, 1, 9, 33, 8, 0, 17};
    size_t pos = 0;
    size_t k = 0;
    while (pos < n) {
      const size_t len = std::min(cuts[k++ % std::size(cuts)], n - pos);
      b.process(std::span<const lob::request>(reqs.data() + pos, len), fillcb,
                [](size_t, const typename Book::result&) {});
      pos += len;
    }
    bool ok = cks == w.refCks && b.resting_lots() == w.refLots;
    std::printf("%-28s books=%-4u mix=%d  %s\n", label, nb, mixIdx,
                ok ? "OK" : "MISMATCH");
    return ok;
  }
  if (recorded != nullptr) {
    recorded->assign(n, 0);
  }
  for (size_t i = 0; i < n; ++i) {
    const Msg& m = w.msgs[i];
    if (m.type == CANCEL && recorded != nullptr) {
      (*recorded)[i] = h[m.ext].value();
    }
    if (m.type == ADD) {
      extBook[m.ext] = m.book;
      h[m.ext] = b.add(m.book, Side::sell, m.price, m.qty,
                       static_cast<OrderId>(m.ext), restfill, Tif::rest)
                     .resting;
    } else if (m.type == CANCEL)
      b.cancel(extBook[m.ext], h[m.ext]);
    else
      b.add(m.book, Side::buy, Book::levels_per_book - 1, m.qty, OrderId{0},
            fillcb, Tif::immediate_or_cancel);
  }
  bool ok = cks == w.refCks && b.resting_lots() == w.refLots;
  std::printf("%-28s books=%-4u mix=%d  %s\n", label, nb, mixIdx,
              ok ? "OK" : "MISMATCH");
  if (!ok) {
    std::fprintf(
        stderr, "  %-28s cks=%llu refCks=%llu lots=%llu refLots=%llu\n", label,
        (unsigned long long)cks, (unsigned long long)w.refCks,
        (unsigned long long)b.resting_lots(), (unsigned long long)w.refLots);
  }
  return ok;
}

}  // namespace

int main() {
  bool allOk = true;
  static const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  for (u32 nb : {1u, 100u}) {
    for (int mixIdx = 0; mixIdx < 4; ++mixIdx) {
      Workload w = generate(Cfg{nb, 10000, mixIdx, 0.5, 2000000, 2.0,
                                99 + (u64)nb * 7 + (u64)mixIdx});
      std::printf("-- books=%u mix=%d (%s) --\n", nb, mixIdx, mixName[mixIdx]);
      // Single calls record each cancel's handle; process() reuses them.
      std::vector<std::uint64_t> rec;
      const auto both = [&](auto tag, const char* name) {
        using Cfg_ = decltype(tag);
        const std::string n1 = std::string(name);
        bool ok = replay<Cfg_>(w, &rec, false, n1.c_str(), nb, mixIdx);
        const std::string n2 = n1 + " via process()";
        ok &= replay<Cfg_>(w, &rec, true, n2.c_str(), nb, mixIdx);
        return ok;
      };
      allOk &= both(Default{}, "default (rt16td)");
      allOk &= both(NoTailCache{}, "tail_cache=false");
      allOk &= both(MergeOff{}, "merge=false");
      allOk &= both(NoTable{}, "id_table=false,merge=false");
      allOk &= both(ImmediateMerge{}, "merge_delay=0");
      allOk &= both(WideBook{}, "levels_per_book=200");
    }
  }
  std::printf("%s\n", allOk ? "ALL OK" : "SOME MISMATCHED");
  return allOk ? 0 : 1;
}
