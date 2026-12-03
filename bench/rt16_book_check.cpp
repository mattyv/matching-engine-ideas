// rt16_book_check.cpp - proves include/lob/rt16_book.hpp matches lob_bench.cpp's reference model.
//
// Build: g++ -O2 -march=native -std=c++23 -Iinclude bench/rt16_book_check.cpp -o rt16_book_check
// Run:   ./rt16_book_check
//
// Reuses lob_bench.cpp's generate()/Workload/Msg/mix() (via LOB_NO_MAIN, as lob_gbench.cpp does)
// so the same reference checksum and lots total that the benchmark's own correctness check uses
// are the ones compared against here. The header has no checksum logic of its own -- this program
// supplies the fill callback and does the accumulation.
//
// For each (book count, size mix) this replays the generated workload through lob::rt16_book<>
// (default config == "rt16td": tail cache + ID table + Q-triggered, deferred merging) twice --
// once plainly, once issuing prefetch_cancel()/prefetch_cancel_stage2() 8/4 messages ahead, which
// must not change the result -- and through six other configs: four that each flip one knob off
// (or, for merge_delay, to immediate merging) -- tail_cache=false, merge=false,
// id_table=false with merge=false, and merge_delay=0 -- one with a merge trigger above 8
// (merge_triggers {12, 8, 4, 2}), which only merges correctly once the deferred-merge check in
// cancel() computes its "still sparse enough to merge" threshold from the config instead of
// assuming 8 is the largest trigger -- and one, WideBook, with levels_per_book = 200 (not a
// multiple of 64, and more than the two occupancy words 128 needs), proving the header's
// occupancy bitmap genuinely works for any levels_per_book rather than only the default's 128.
// One "OK"/"MISMATCH" line is printed per (books, mix, config); the process exits non-zero if any
// mismatched.
//
// Handle convention: this program replays under the equivalent of the benchmark's table=all mode
// (the default -- table=live is a harness-only indirection through g_slotOf/tix() that the header
// deliberately does not implement; see rt16_book.hpp's "HANDLE VALIDITY" note). Concretely that
// means: the ID table is sized and indexed directly by the external order id (Msg::ext), exactly
// as add()'s handle equals that order id when the config's id_table knob is on.
#define LOB_NO_MAIN
#include "lob_bench.cpp"

#include "lob/rt16_book.hpp"

#include <cstdio>
#include <vector>

namespace {

struct NoTailCache : lob::rt16_default_config {
  static constexpr bool tail_cache = false;
};
struct MergeOff : lob::rt16_default_config {
  static constexpr bool merge = false;
};
struct NoTable : lob::rt16_default_config {
  static constexpr bool id_table = false;
  static constexpr bool merge = false;
};
struct ImmediateMerge : lob::rt16_default_config {
  static constexpr std::uint32_t merge_delay = 0;
};
// Exercises the deferred-merge check computing its threshold from the config's largest trigger
// (12 here) instead of a hard-coded 8; merging must still never change fills or resting lots.
struct WiderTriggers : lob::rt16_default_config {
  static constexpr std::array<std::uint8_t, 4> merge_triggers{12, 8, 4, 2};
};
// Exercises the per-book occupancy bitmap at a levels_per_book that is neither 64 nor a multiple
// of it (200, needing four 64-bit words where the default 128 needs exactly two). The workload's
// prices are all below P (128), so they fit within this wider level space unchanged.
struct WideBook : lob::rt16_default_config {
  static constexpr std::uint32_t levels_per_book = 200;
};

// Replays the whole workload (warm-up churn, then the timed messages) through one
// lob::rt16_book<BookConfig>, reproducing the benchmark's checksum formula via the fill callback,
// and reports whether the final checksum and resting-lots total match the reference model.
template <class BookConfig>
bool replay(const Workload& w, bool use_prefetch, const char* label, u32 nb, int mixIdx) {
  using Book = lob::rt16_book<BookConfig>;
  using Handle = typename Book::handle;
  static_assert(Book::levels_per_book >= P,
                "rt16_book_check: a BookConfig's levels_per_book must be at least as wide as the "
                "workload's own P, or generated prices will not fit");
  auto node_capacity = static_cast<std::size_t>(2 * w.liveTarget + 65536);
  Book b = [&] {
    if constexpr (Book::has_id_table) return Book(w.nBooks, node_capacity, static_cast<std::size_t>(w.nAdds));
    else return Book(w.nBooks, node_capacity);
  }();
  std::vector<Handle> h(w.nAdds);
  u64 cks = 0;
  auto fillcb = [&](typename BookConfig::order_id id, std::uint32_t qty) {
    cks += mix(static_cast<u64>(id)) * static_cast<u64>(qty);
  };
  const size_t n = w.msgs.size();
  for (size_t i = 0; i < n; ++i) {
    const Msg& m = w.msgs[i];
    if (use_prefetch) {
      if (i + 8 < n) {
        const Msg& fm = w.msgs[i + 8];
        b.prefetch_cancel(fm.type == CANCEL ? h[fm.ext] : Handle{});
      }
      if (i + 4 < n) {
        const Msg& fm = w.msgs[i + 4];
        b.prefetch_cancel_stage2(fm.type == CANCEL ? h[fm.ext] : Handle{});
      }
    }
    if (m.type == ADD)
      h[m.ext] = b.add(m.book * Book::levels_per_book + m.price, m.qty, static_cast<typename BookConfig::order_id>(m.ext));
    else if (m.type == CANCEL) b.cancel(h[m.ext]);
    else b.match(m.book, m.qty, fillcb);
  }
  bool ok = cks == w.refCks && b.resting_lots() == w.refLots;
  std::printf("%-28s books=%-4u mix=%d  %s\n", label, nb, mixIdx, ok ? "OK" : "MISMATCH");
  if (!ok) {
    std::fprintf(stderr, "  %-28s cks=%llu refCks=%llu lots=%llu refLots=%llu\n", label,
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
      Workload w = generate(Cfg{nb, 10000, mixIdx, 0.5, 2000000, 2.0, 99 + (u64)nb * 7 + (u64)mixIdx});
      std::printf("-- books=%u mix=%d (%s) --\n", nb, mixIdx, mixName[mixIdx]);
      allOk &= replay<lob::rt16_default_config>(w, false, "default (rt16td)", nb, mixIdx);
      allOk &= replay<lob::rt16_default_config>(w, true, "default +pfc/pfc2", nb, mixIdx);
      allOk &= replay<NoTailCache>(w, false, "tail_cache=false", nb, mixIdx);
      allOk &= replay<MergeOff>(w, false, "merge=false", nb, mixIdx);
      allOk &= replay<NoTable>(w, false, "id_table=false,merge=false", nb, mixIdx);
      allOk &= replay<ImmediateMerge>(w, false, "merge_delay=0", nb, mixIdx);
      allOk &= replay<WiderTriggers>(w, false, "merge_triggers wide", nb, mixIdx);
      allOk &= replay<WideBook>(w, false, "levels_per_book=200", nb, mixIdx);
    }
  }
  std::printf("%s\n", allOk ? "ALL OK" : "SOME MISMATCHED");
  return allOk ? 0 : 1;
}
