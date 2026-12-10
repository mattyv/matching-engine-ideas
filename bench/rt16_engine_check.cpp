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
// tail cache + ticket table + deferred merging) twice -- once plainly, once
// driving it through process() in blocks of mixed sizes, which must not change
// the result -- and through four other configs: three that vary a tuning
// value -- merge_delay=1, merge_delay=64 and the shortest look-ahead -- and
// one, WideBook,
// with levels_per_book = 200 (not a multiple of 64, and more than the two
// occupancy words 128 needs), proving the header's occupancy bitmap
// genuinely works for any levels_per_book rather than only the default's
// 128. One "OK"/"MISMATCH" line is printed per (books, mix, config); the
// process exits non-zero if any mismatched.
//
// Handle convention: this program replays under the equivalent of the
// benchmark's table=all mode (the default -- table=live is a harness-only
// indirection through g_slotOf/tix() that the header does not implement).
// The handle each add() returns (generation << 32 | ticket) is what gets
// passed to cancel(); the external order id (Msg::ext) is only ever carried
// through as the owner reported on a fill, never used to index anything.
#define LOB_NO_MAIN
#include <cstdio>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <iterator>
#include <random>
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
struct MergeDelay1 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct MergeDelay64 : lob::rt16_default_policy {
  static constexpr std::uint32_t merge_delay = 64;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct TinyLookahead : lob::rt16_default_policy {
  static constexpr std::uint32_t lookahead_table = 2;
  static constexpr std::uint32_t lookahead_node = 1;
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

// The default config with the counters on. It must give the same fills and
// totals as the others, and its counters must agree with each other, with the
// reference model, and with what this program itself sees the engine return.
struct StatsOn : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
  static constexpr bool collect_stats = true;
};
// Small pools, so that a random stream runs out of nodes (first) or of tickets
// (second, where every ticket also retires after a few uses).
struct StatsFewNodes : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::size_t node_capacity = 24;
  static constexpr std::size_t max_live_orders = 400;
  static constexpr bool collect_stats = true;
};
struct StatsFewTickets : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::size_t node_capacity = 200;
  static constexpr std::size_t max_live_orders = 60;
  static constexpr std::uint32_t generation_bits = 8;
  static constexpr bool collect_stats = true;
};
// For the hand-built scenario: a tidy-up runs on the very next cancel.
struct StatsPinned : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr bool collect_stats = true;
};

// What this program saw the engine return, to hold the counters against.
struct Observed {
  std::uint64_t add_calls = 0;      // add() that may rest
  std::uint64_t ioc_calls = 0;      // add() immediate-or-cancel
  std::uint64_t cancel_calls = 0;
  std::uint64_t amend_calls = 0;
  std::uint64_t cancel_stale = 0;
  std::uint64_t amend_stale = 0;
  std::uint64_t amend_rejected = 0;  // amends whose re-add found no node
  std::uint64_t amend_traded = 0;    // amends whose re-add traded
  std::uint64_t rejected = 0;       // results with rejected set
  std::uint64_t traded = 0;         // add or amend results with filled > 0
  std::uint64_t add_resting = 0;    // adds that returned a resting handle
  std::uint64_t amend_resting = 0;  // amends that returned a resting handle
  std::array<std::uint64_t, 5> blocks_by_size{};  // process() calls
};

// The size classes of process() blocks, written out again here rather than
// shared with the engine.
inline std::size_t block_class(std::size_t block_size) {
  if (block_size == 1) return 0;
  if (block_size <= 4) return 1;
  if (block_size <= 8) return 2;
  if (block_size <= 32) return 3;
  return 4;
}

template <class Result, class Handle>
void observe_add(Observed& seen, const Result& result, bool immediate) {
  ++(immediate ? seen.ioc_calls : seen.add_calls);
  seen.rejected += static_cast<std::uint64_t>(result.rejected);
  seen.traded += static_cast<std::uint64_t>(result.filled != 0);
  if (!immediate) {
    seen.add_resting += static_cast<std::uint64_t>(result.resting != Handle{});
  }
}
template <class Result, class Handle>
void observe_amend(Observed& seen, const Result& result) {
  ++seen.amend_calls;
  if (result.stale) {
    ++seen.amend_stale;
    return;
  }
  seen.rejected += static_cast<std::uint64_t>(result.rejected);
  seen.traded += static_cast<std::uint64_t>(result.filled != 0);
  seen.amend_rejected += static_cast<std::uint64_t>(result.rejected);
  seen.amend_traded += static_cast<std::uint64_t>(result.filled != 0);
  seen.amend_resting += static_cast<std::uint64_t>(result.resting != Handle{});
}

// Adds up every counter whose name starts with `prefix`, using the engine's
// own list of counters. A prefix that matches nothing is a typo in this
// program, so it stops the run instead of quietly summing to zero.
template <class Counters>
std::uint64_t sum_with_prefix(const Counters& counters,
                              const std::string& prefix) {
  std::uint64_t total = 0;
  std::size_t matched = 0;
  counters.for_each_counter([&](const std::string& name, std::uint64_t value) {
    if (name.rfind(prefix, 0) == 0) {
      total += value;
      ++matched;
    }
  });
  if (matched == 0) {
    std::fprintf(stderr, "check bug: no counter starts with \"%s\"\n",
                 prefix.c_str());
    std::exit(2);
  }
  return total;
}

// Walks the books through the public level_total() only, a second way of
// finding what the census reports about levels: how many books hold orders,
// the most levels in one book, and the span from best to worst price (largest
// and summed).
struct BookWalk {
  std::uint64_t books_with_orders = 0;
  std::uint64_t max_levels = 0;
  std::uint64_t max_span = 0;
  std::uint64_t sum_span = 0;
};
template <class Book>
BookWalk walk_books(const Book& book, std::uint32_t instrument_count) {
  BookWalk walk;
  for (std::uint32_t instrument = 0; instrument < instrument_count; ++instrument) {
    for (const auto side : {Book::side::buy, Book::side::sell}) {
      std::uint64_t levels = 0;
      std::uint32_t lowest = Book::levels_per_book;
      std::uint32_t highest = 0;
      for (std::uint32_t price = 0; price < Book::levels_per_book; ++price) {
        if (book.level_total(instrument, side, price) != 0) {
          ++levels;
          lowest = std::min(lowest, price);
          highest = std::max(highest, price);
        }
      }
      if (levels == 0) continue;
      ++walk.books_with_orders;
      walk.max_levels = std::max(walk.max_levels, levels);
      walk.max_span = std::max<std::uint64_t>(walk.max_span, highest - lowest);
      walk.sum_span += highest - lowest;
    }
  }
  return walk;
}

// Checks the relations that must hold whatever the numbers are, every one an
// exact equality except where said. Returns false and says which one failed.
// (Plain checks, not assert: this program is built with NDEBUG.)
template <class Book>
bool counters_consistent(const Book& book, const Observed& seen,
                         bool counted_process_blocks,
                         std::uint32_t instrument_count, const char* label) {
  const lob::rt16_stats& stats = book.stats();
  const lob::rt16_census census = book.census();
  bool ok = true;
  const auto expect = [&](bool condition, const char* what) {
    if (!condition) {
      std::fprintf(stderr, "  %-28s stats check failed: %s\n", label, what);
      ok = false;
    }
  };
  // What the caller saw against what the engine counted.
  expect(stats.requests_add == seen.add_calls, "add requests != calls made");
  expect(stats.requests_ioc == seen.ioc_calls, "ioc requests != calls made");
  expect(stats.requests_cancel == seen.cancel_calls,
         "cancel requests != calls made");
  expect(stats.requests_amend == seen.amend_calls,
         "amend requests != calls made");
  expect(stats.requests_stale == seen.cancel_stale + seen.amend_stale,
         "stale != stale results seen");
  expect(stats.requests_rejected_no_ticket + stats.requests_rejected_no_node ==
             seen.rejected,
         "rejected != rejected results seen");
  expect(stats.matches == seen.traded, "matches != adds and amends that traded");
  if (counted_process_blocks) {
    expect(stats.blocks_by_size == seen.blocks_by_size,
           "block sizes != blocks seen");
  }
  // Amends: those that found a live order each did exactly one thing, and the
  // orders that rested split into exactly the placements.
  expect(stats.amend_unchanged + stats.amend_shrunk_in_place +
                 stats.amend_requeued + stats.amend_crossed +
                 stats.amend_rejected ==
             seen.amend_calls - seen.amend_stale,
         "amend outcomes != live amends");
  expect(stats.amend_crossed == seen.amend_traded,
         "amend crossed != amends that traded");
  expect(stats.amend_rejected == seen.amend_rejected,
         "amend rejected != amends rejected");
  const std::uint64_t placements =
      stats.add_joined_tail + stats.add_new_node_tail_full +
      stats.add_new_node_totals_overflow + stats.add_new_node_tail_wide +
      stats.add_new_level + stats.add_wide_order;
  expect(placements == seen.add_resting + seen.amend_resting -
                           stats.amend_unchanged - stats.amend_shrunk_in_place,
         "placements != orders that rested");
  // Tidy-ups.
  const std::uint64_t triggers = sum_with_prefix(stats, "merge_triggers_");
  expect(stats.merges_due == stats.folded_before + stats.folded_after +
                                 stats.skipped_refilled + stats.skipped_other +
                                 stats.failed,
         "queued nodes due != folded + skipped + failed");
  expect(stats.merges_due <= triggers &&
             triggers - stats.merges_due <= Book::merge_delay,
         "queued vs due out of step");
  expect(sum_with_prefix(stats, "due_folded_at_") ==
             stats.folded_before + stats.folded_after,
         "folds by position != folds");
  expect(sum_with_prefix(stats, "due_failed_at_") == stats.failed,
         "failures by position != failures");
  expect(sum_with_prefix(stats, "failed_before_") == stats.failed,
         "failed != reasons on the before side");
  expect(sum_with_prefix(stats, "failed_after_") == stats.failed,
         "failed != reasons on the after side");
  expect(stats.orders_moved_in_folds >= stats.folded_before + stats.folded_after,
         "fewer orders moved than folds");
  // Matches.
  expect(sum_with_prefix(stats, "match_nodes_read_") == stats.matches,
         "match node histogram != matches");
  expect(sum_with_prefix(stats, "match_levels_swept_") == stats.matches,
         "match level histogram != matches");
  expect(stats.orders_traded >= stats.matches, "fewer orders traded than matches");
  // Nodes and levels: what was handed out is what is live plus what was freed.
  expect(census.live_nodes == Book::node_capacity - book.free_nodes(),
         "census nodes != nodes in use");
  expect(stats.node_from_free_list + stats.node_from_fresh ==
             census.live_nodes + sum_with_prefix(stats, "nodes_freed_at_"),
         "nodes handed out != live + freed");
  expect(stats.node_from_fresh == book.node_high_water(),
         "fresh nodes != node high water");
  expect(stats.levels_created ==
             census.levels_with_orders + stats.levels_emptied_by_match +
                 stats.levels_emptied_by_cancel,
         "levels created != live + emptied");
  // The census against itself.
  std::uint64_t fill_nodes = 0;
  std::uint64_t fill_orders = 0;
  for (const auto& by_position : census.node_fill) {
    for (std::size_t held = 0; held < by_position.size(); ++held) {
      fill_nodes += by_position[held];
      fill_orders += by_position[held] * (held + 1);
    }
  }
  expect(fill_nodes + census.wide_nodes == census.live_nodes,
         "node fill histogram + wide != live nodes");
  expect(fill_orders + census.wide_nodes == census.live_orders,
         "node fill orders + wide != live orders");
  expect(sum_with_prefix(census, "nodes_per_level_") ==
             census.levels_with_orders,
         "nodes per level != levels with orders");
  expect(census.tickets_retired <= census.tickets_issued &&
             census.tickets_issued <= Book::max_live_orders,
         "ticket counts out of range");
  expect(census.max_orders_per_book * census.books_with_orders >=
             census.live_orders,
         "per-book maximum too small for the total");
  // The per-book levels and spans, against a second walk of the books.
  const BookWalk walk = walk_books(book, instrument_count);
  expect(census.books_with_orders == walk.books_with_orders,
         "census books != walk books");
  expect(census.max_levels_per_book == walk.max_levels,
         "census max levels per book != walk");
  expect(census.max_span_ticks == walk.max_span, "census max span != walk");
  expect(census.sum_span_ticks == walk.sum_span, "census summed span != walk");
  // A retired ticket is free again and on its last generation. Each ticket
  // handed out has used between 1 and 2^generation_bits - 1 generations, and
  // every order that rested used one, so the retired ones bound the total.
  const std::uint64_t generations_per_ticket =
      Book::generation_bits >= 32
          ? 0xFFFFFFFFULL
          : (std::uint64_t{1} << Book::generation_bits) - 1;
  expect(census.tickets_retired * generations_per_ticket <= seen.add_resting &&
             seen.add_resting <= census.tickets_issued * generations_per_ticket,
         "tickets used out of range for the tickets retired and issued");
  return ok;
}

// The census's per-book orders against the reference model's: how many books
// hold orders, the most orders in one, and which book that is (the first, when
// several tie). Benchmark book b is instrument b, sell side, so engine book
// 2 * b + 1.
inline bool books_match_reference(const lob::rt16_census& census,
                                  const Workload& workload) {
  std::uint64_t books_with_orders = 0;
  std::uint64_t most = 0;
  std::uint64_t busiest = 0;
  for (std::size_t book = 0; book < workload.refBookOrders.size(); ++book) {
    const std::uint64_t orders = workload.refBookOrders[book];
    books_with_orders += static_cast<std::uint64_t>(orders != 0);
    if (orders > most) {
      most = orders;
      busiest = 2 * book + 1;
    }
  }
  return census.books_with_orders == books_with_orders &&
         census.max_orders_per_book == most &&
         (books_with_orders == 0 || census.busiest_book == busiest);
}

// With the counters off, every counter is zero.
template <class Book>
bool counters_all_zero(const Book& book, const char* label) {
  bool ok = true;
  book.stats().for_each_counter(
      [&](const std::string& name, std::uint64_t value) {
        if (value != 0) {
          std::fprintf(stderr, "  %-28s counter %s is %llu with stats off\n",
                       label, name.c_str(), (unsigned long long)value);
          ok = false;
        }
      });
  return ok;
}

// Replays the whole workload (warm-up churn, then the timed messages) through
// one lob::rt16_engine<BookConfig>, reproducing the benchmark's checksum
// formula via the fill callback, and reports whether the final checksum and
// resting-lots total match the reference model.
// With `recorded` set and use_process false, calls add/cancel/amend one by one
// and stores in `recorded` the handle each cancel and amend uses. With
// use_process true, feeds the same messages through process() in blocks of
// varying size.
// When BookConfig collects stats, the counters are also held against what the
// calls returned and against the reference model. `expect_wide` says the
// workload has orders too big for a shared node.
template <class BookConfig>
bool replay(const Workload& workload, std::vector<std::uint64_t>* recorded,
            bool use_process, const char* label, u32 book_count, int mixIdx,
            bool expect_wide = false) {
  using Book = lob::rt16_engine<BookConfig>;
  using Handle = typename Book::handle;
  using Side = typename Book::side;
  using Tif = typename Book::time_in_force;
  using Result = typename Book::result;
  static_assert(Book::levels_per_book >= P,
                "rt16_engine_check: a BookConfig's levels_per_book must be at "
                "least as wide as the "
                "workload's own P, or generated prices will not fit");
  // node_capacity and max_live_orders are fixed on BookConfig now, not
  // constructor arguments -- check this workload against them rather than
  // sizing an argument.
  const std::size_t neededNodes =
      static_cast<std::size_t>(2 * workload.liveTarget + 65536);
  if (neededNodes > Book::node_capacity ||
      static_cast<std::size_t>(workload.liveTarget) > Book::max_live_orders) {
    std::fprintf(stderr,
                 "%-28s books=%-4u mix=%d  needs more capacity than its "
                 "policy provides (liveTarget=%llu, node_capacity=%zu, "
                 "max_live_orders=%zu) -- raise them\n",
                 label, book_count, mixIdx, (unsigned long long)workload.liveTarget,
                 Book::node_capacity, Book::max_live_orders);
    std::exit(1);
  }
  Book book(workload.nBooks);
  std::vector<Handle> handles(workload.nAdds);
  // The generator never gave a CANCEL message its order's book (the old
  // single-sided engine's cancel() didn't take one), so this program must
  // remember it itself, keyed by the same external id as `handles`.
  std::vector<u32> extBook(workload.nAdds);
  u64 cks = 0;
  Observed seen;
  auto fillcb = [&](std::uint32_t /*ticket*/, std::uint32_t owner,
                    std::uint32_t qty, std::uint32_t /*price*/,
                    std::uint32_t /*leaves*/) {
    cks += mix(static_cast<u64>(owner)) * static_cast<u64>(qty);
  };
  auto restfill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                     std::uint32_t, std::uint32_t) {};
  const size_t message_count = workload.msgs.size();
  if (use_process) {
    std::vector<lob::request> reqs(message_count);
    for (size_t index = 0; index < message_count; ++index) {
      const Msg& message = workload.msgs[index];
      lob::request built{};
      built.instrument = message.book;
      built.price = message.price;
      built.qty = message.qty;
      built.side = static_cast<std::uint8_t>(Side::sell);
      if (message.type == ADD) {
        built.type = static_cast<std::uint8_t>(lob::request_type::add);
        built.owner = message.ext;
      } else if (message.type == CANCEL) {
        built.type = static_cast<std::uint8_t>(lob::request_type::cancel);
        built.handle = (*recorded)[index];
      } else if (message.type == AMEND) {
        built.type = static_cast<std::uint8_t>(lob::request_type::amend);
        built.handle = (*recorded)[index];
      } else {
        built.type = static_cast<std::uint8_t>(lob::request_type::add);
        built.side = static_cast<std::uint8_t>(Side::buy);
        built.price = Book::levels_per_book - 1;
        built.tif = static_cast<std::uint8_t>(Tif::immediate_or_cancel);
      }
      reqs[index] = built;
    }
    // A cancel names its order's book, which only the order's add knows.
    for (size_t index = 0; index < message_count; ++index) {
      const Msg& message = workload.msgs[index];
      if (message.type == ADD) {
        extBook[message.ext] = message.book;
      } else if (message.type == CANCEL) {
        reqs[index].instrument = extBook[message.ext];
      }
    }
    // Block index at which each request's result is reported.
    size_t blockStart = 0;
    const auto done = [&](size_t index, const Result& result) {
      const size_t message = blockStart + index;
      switch (workload.msgs[message].type) {
        case ADD:
          observe_add<Result, Handle>(seen, result, false);
          break;
        case CANCEL:
          ++seen.cancel_calls;
          seen.cancel_stale += static_cast<std::uint64_t>(result.stale);
          break;
        case AMEND:
          observe_amend<Result, Handle>(seen, result);
          break;
        default:
          observe_add<Result, Handle>(seen, result, true);
          break;
      }
    };
    static constexpr size_t cuts[] = {64, 1, 9, 33, 8, 0, 17};
    size_t pos = 0;
    size_t cut_index = 0;
    while (pos < message_count) {
      const size_t len = std::min(cuts[cut_index++ % std::size(cuts)], message_count - pos);
      blockStart = pos;
      book.process(std::span<const lob::request>(reqs.data() + pos, len), fillcb,
                done);
      if (len != 0) ++seen.blocks_by_size[block_class(len)];
      pos += len;
    }
  } else {
    if (recorded != nullptr) {
      recorded->assign(message_count, 0);
    }
    for (size_t index = 0; index < message_count; ++index) {
      const Msg& message = workload.msgs[index];
      if (message.type == ADD) {
        extBook[message.ext] = message.book;
        const Result result = book.add(message.book, Side::sell, message.price, message.qty, message.ext,
                                    restfill, Tif::rest);
        observe_add<Result, Handle>(seen, result, false);
        handles[message.ext] = result.resting;
      } else if (message.type == CANCEL) {
        if (recorded != nullptr) {
          (*recorded)[index] = handles[message.ext].value();
        }
        ++seen.cancel_calls;
        seen.cancel_stale += static_cast<std::uint64_t>(!book.cancel(handles[message.ext]));
      } else if (message.type == AMEND) {
        if (recorded != nullptr) {
          (*recorded)[index] = handles[message.ext].value();
        }
        const Result result = book.amend(handles[message.ext], message.price, message.qty, fillcb);
        observe_amend<Result, Handle>(seen, result);
      } else {
        observe_add<Result, Handle>(
            seen,
            book.add(message.book, Side::buy, Book::levels_per_book - 1, message.qty, 0u,
                  fillcb, Tif::immediate_or_cancel),
            true);
      }
    }
  }
  bool ok = cks == workload.refCks && book.resting_lots() == workload.refLots;
  if constexpr (BookConfig::collect_stats) {
    ok &= counters_consistent(book, seen, use_process, workload.nBooks, label);
    // Against the reference model.
    const lob::rt16_stats& stats = book.stats();
    const lob::rt16_census census = book.census();
    if (stats.orders_traded != workload.refTraded ||
        census.live_orders != workload.refOrders ||
        (expect_wide && stats.add_wide_order == 0) ||
        !books_match_reference(census, workload) ||
        seen.rejected != 0 || seen.cancel_stale + seen.amend_stale != 0) {
      std::fprintf(stderr,
                   "  %-28s stats check failed against the reference model "
                   "(traded %llu vs %llu, orders %llu vs %llu, wide placed "
                   "%llu)\n",
                   label, (unsigned long long)stats.orders_traded,
                   (unsigned long long)workload.refTraded,
                   (unsigned long long)census.live_orders,
                   (unsigned long long)workload.refOrders,
                   (unsigned long long)stats.add_wide_order);
      ok = false;
    }
  } else {
    ok &= counters_all_zero(book, label);
  }
  std::printf("%-28s books=%-4u mix=%d  %s\n", label, book_count, mixIdx,
              ok ? "OK" : "MISMATCH");
  if (!ok) {
    std::fprintf(
        stderr, "  %-28s cks=%llu refCks=%llu lots=%llu refLots=%llu\n", label,
        (unsigned long long)cks, (unsigned long long)workload.refCks,
        (unsigned long long)book.resting_lots(), (unsigned long long)workload.refLots);
  }
  return ok;
}

// A random two-sided stream on tiny pools: adds (resting and immediate-or-
// cancel, some too big for a shared node), cancels and amends, many of them
// aimed at handles that are already dead or never existed. The counters are
// held against what each call returned, so this is where rejected and stale
// get non-zero values the counters can be checked against.
//
// With use_process the stream goes through process() in blocks of 1 to 70
// requests. A block is built from the handles known before it starts, so
// handles the block's own adds return are used from the next block on.
// add_percent and cancel_percent set the mix; the rest are amends. The ticket-
// starved config's 8-bit generations are used up in about 230,000 steps of
// this mix, so its stream is cut at 180,000: some tickets retire, not all.
template <class BookConfig>
bool stream_check(const char* label, std::uint64_t seed, bool use_process,
                  std::size_t step_count, std::uint32_t add_percent, std::uint32_t cancel_percent,
                  bool expect_no_node, bool expect_no_ticket,
                  bool expect_retired) {
  using Book = lob::rt16_engine<BookConfig>;
  using Handle = typename Book::handle;
  using Result = typename Book::result;
  using Side = typename Book::side;
  Book book(2);
  Observed seen;
  std::mt19937_64 random(seed);
  std::vector<Handle> remembered;  // handles ever returned, live or dead
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  const auto pick_quantity = [&]() -> std::uint32_t {
    return random() % 40 == 0 ? 70000U + static_cast<std::uint32_t>(random() % 1000)
                              : 1U + static_cast<std::uint32_t>(random() % 12);
  };
  const auto pick_handle = [&]() -> Handle {
    if (remembered.empty() || random() % 10 == 0) {
      return Handle{random()};  // forged: any 64-bit value is safe
    }
    return remembered[random() % remembered.size()];
  };
  const auto remember = [&](Handle resting) {
    if (resting == Handle{}) return;
    if (remembered.size() < 2000) {
      remembered.push_back(resting);
    } else {
      remembered[random() % remembered.size()] = resting;
    }
  };
  // One random request. kind: 0 add, 1 immediate-or-cancel add, 2 cancel,
  // 3 amend.
  struct Step {
    int kind;
    lob::request request;
  };
  const auto next_step = [&]() {
    Step step{};
    lob::request& request = step.request;
    const std::uint64_t choice = random() % 100;
    if (choice < add_percent) {
      step.kind = random() % 5 == 0 ? 1 : 0;
      request.type = static_cast<std::uint8_t>(lob::request_type::add);
      request.instrument = static_cast<std::uint32_t>(random() % 2);
      request.side = static_cast<std::uint8_t>((random() & 1) != 0 ? Side::buy
                                                                    : Side::sell);
      request.tif = static_cast<std::uint8_t>(
          step.kind == 1 ? Book::time_in_force::immediate_or_cancel
                         : Book::time_in_force::rest);
      request.owner = static_cast<std::uint32_t>(random());
    } else if (choice < add_percent + cancel_percent) {
      step.kind = 2;
      request.type = static_cast<std::uint8_t>(lob::request_type::cancel);
      request.handle = pick_handle().value();
    } else {
      step.kind = 3;
      request.type = static_cast<std::uint8_t>(lob::request_type::amend);
      request.handle = pick_handle().value();
    }
    request.price = static_cast<std::uint32_t>(random() % Book::levels_per_book);
    request.qty = pick_quantity();
    return step;
  };
  const auto observe = [&](const Step& step, const Result& result) {
    switch (step.kind) {
      case 0:
      case 1:
        observe_add<Result, Handle>(seen, result, step.kind == 1);
        remember(result.resting);
        break;
      case 2:
        ++seen.cancel_calls;
        seen.cancel_stale += static_cast<std::uint64_t>(result.stale);
        break;
      default:
        observe_amend<Result, Handle>(seen, result);
        break;
    }
  };
  if (use_process) {
    std::vector<Step> block;
    std::vector<lob::request> requests;
    for (std::size_t done_steps = 0; done_steps < step_count;) {
      const std::size_t length = 1 + random() % 70;
      block.clear();
      requests.clear();
      for (std::size_t index = 0; index < length; ++index) {
        block.push_back(next_step());
        requests.push_back(block.back().request);
      }
      book.process(std::span<const lob::request>(requests), no_fills,
                   [&](std::size_t index, const Result& result) {
                     observe(block[index], result);
                   });
      ++seen.blocks_by_size[block_class(length)];
      done_steps += length;
    }
  } else {
    for (std::size_t done_steps = 0; done_steps < step_count; ++done_steps) {
      const Step step = next_step();
      const lob::request& request = step.request;
      Result result{};
      if (step.kind <= 1) {
        result = book.add(request.instrument, static_cast<Side>(request.side),
                          request.price, request.qty, request.owner, no_fills,
                          static_cast<typename Book::time_in_force>(request.tif));
      } else if (step.kind == 2) {
        result.stale = !book.cancel(Handle{request.handle});
      } else {
        result = book.amend(Handle{request.handle}, request.price, request.qty,
                            no_fills);
      }
      observe(step, result);
    }
  }
  bool ok = counters_consistent(book, seen, use_process, 2, label);
  const lob::rt16_stats& stats = book.stats();
  const lob::rt16_census census = book.census();
  const auto expect = [&](bool condition, const char* what) {
    if (!condition) {
      std::fprintf(stderr, "  %-28s stream check failed: %s\n", label, what);
      ok = false;
    }
  };
  expect(seen.cancel_stale > 0 && seen.amend_stale > 0, "no stale seen");
  expect(!expect_no_node || stats.requests_rejected_no_node > 0,
         "no node rejections seen");
  expect(!expect_no_ticket || stats.requests_rejected_no_ticket > 0,
         "no ticket rejections seen");
  // The pools are sized so that only one kind of rejection can happen.
  expect(expect_no_node || stats.requests_rejected_no_node == 0,
         "node rejections in a config with nodes to spare");
  expect(expect_no_ticket || stats.requests_rejected_no_ticket == 0,
         "ticket rejections in a config with tickets to spare");
  expect(!expect_retired || census.tickets_retired > 0, "no ticket retired");
  // Some tickets retire but not all, so the whole stream runs on a live
  // engine.
  expect(!expect_retired || census.tickets_retired < census.tickets_issued,
         "every ticket retired: the end of the stream ran on a dead engine");
  expect(expect_retired || census.tickets_retired == 0,
         "ticket retired in a config that cannot retire any");
  expect(stats.matches > 0, "stream too tame: no match");
  expect(!expect_no_node ||
             (stats.merges_due > 0 && stats.add_wide_order > 0),
         "stream too tame: no tidy-up or wide order");
  // Most adds must get through, so that the stream stays busy.
  expect(seen.rejected * 2 < seen.add_calls + seen.ioc_calls + seen.amend_calls,
         "stream mostly rejected");
  std::printf("%-28s stream seed=%llu %s rejected %llu stale %llu retired %llu  %s\n",
              label, (unsigned long long)seed,
              use_process ? "via process()" : "direct",
              (unsigned long long)seen.rejected,
              (unsigned long long)(seen.cancel_stale + seen.amend_stale),
              (unsigned long long)census.tickets_retired, ok ? "OK" : "MISMATCH");
  return ok;
}

// A hand-built scenario whose counters are known in advance. One instrument
// and a tidy-up on the very next cancel (StatsPinned), so every step below
// has one answer.
//
//  Price 5 holds nodes A and B (16 orders each).
//    8 cancels in A leave it at half: queued as head.
//    The next cancel finds A due: nothing before it, B too full -> fails.
//    8 cancels in B leave it at half: queued as tail.
//    The next cancel finds B due: A has room -> folds into the node before.
//  Price 6 holds nodes C, D and E (16 orders each).
//    8 cancels in E: queued as tail. The next cancel finds E due: D is full,
//    nothing after -> fails.
//    8 cancels in D: queued as middle. The next cancel finds D due: C is
//    full, E has room -> folds into the node after.
//  Then a stale cancel, an immediate-or-cancel add, and one amend of each
//  kind (unchanged, shrunk, moved, moved and traded, stale), then three
//  process() blocks of 1, 3 and 40 requests.
bool pinned_scenario() {
  using Book = lob::rt16_engine<StatsPinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  Book book(1);
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  pinned scenario: %s is %llu, wanted %llu\n", what,
                   (unsigned long long)actual, (unsigned long long)wanted);
      ok = false;
    }
  };
  const auto add_sell = [&](std::uint32_t price, std::uint32_t qty) {
    return book.add(0, Side::sell, price, qty, 7, no_fills).resting;
  };
  std::vector<Handle> at_five;
  std::vector<Handle> at_six;
  for (int count = 0; count < 32; ++count) at_five.push_back(add_sell(5, 1));
  for (int count = 0; count < 48; ++count) at_six.push_back(add_sell(6, 1));
  const auto cancel_range = [&](const std::vector<Handle>& handles, int first,
                                int last) {
    for (int index = first; index <= last; ++index) {
      (void)book.cancel(handles[static_cast<std::size_t>(index)]);
    }
  };
  cancel_range(at_five, 0, 7);    // A at half: queued as head
  cancel_range(at_five, 16, 23);  // A due and fails; B at half: queued as tail
  cancel_range(at_five, 24, 24);  // B due and folds into A
  cancel_range(at_six, 32, 39);   // E at half: queued as tail
  cancel_range(at_six, 16, 23);   // E due and fails; D at half: queued as middle
  cancel_range(at_six, 0, 0);     // D due and folds into E
  expect(book.cancel(at_five[0]) ? 1 : 0, 0, "cancel of a dead handle result");
  (void)book.add(0, Side::sell, 0, 1, 7, no_fills,
                 Book::time_in_force::immediate_or_cancel);
  const Handle buy = book.add(0, Side::buy, 1, 1, 7, no_fills).resting;
  const Handle sell = add_sell(7, 5);
  (void)book.amend(sell, 7, 5, no_fills);  // unchanged
  (void)book.amend(sell, 7, 3, no_fills);  // shrunk in place
  (void)book.amend(sell, 3, 3, no_fills);  // moved to price 3
  // The buy moves to price 7 and trades one lot against the sell at price 3.
  const auto crossed = book.amend(buy, 7, 1, no_fills);
  expect(crossed.filled, 1, "lots traded by the crossing amend");
  (void)book.amend(buy, 1, 1, no_fills);  // its handle is dead now: stale
  std::array<lob::request, 40> requests{};
  for (lob::request& request : requests) {
    request.type = static_cast<std::uint8_t>(lob::request_type::add);
    request.side = static_cast<std::uint8_t>(Side::sell);
    request.tif = static_cast<std::uint8_t>(
        Book::time_in_force::immediate_or_cancel);
    request.qty = 1;
  }
  const auto ignore = [](std::size_t, const Book::result&) {};
  book.process(std::span<const lob::request>(requests.data(), 1), no_fills, ignore);
  book.process(std::span<const lob::request>(requests.data(), 3), no_fills, ignore);
  book.process(std::span<const lob::request>(requests.data(), 40), no_fills, ignore);

  const lob::rt16_stats& stats = book.stats();
  const lob::rt16_census census = book.census();
  const auto at = [](const lob::rt16_stats::by_position& counts,
                     lob::rt16_node_position position) {
    return counts[static_cast<std::size_t>(position)];
  };
  using Position = lob::rt16_node_position;
  expect(at(stats.merge_triggers, Position::head), 1, "head triggers");
  expect(at(stats.merge_triggers, Position::middle), 1, "middle triggers");
  expect(at(stats.merge_triggers, Position::tail), 2, "tail triggers");
  expect(at(stats.merge_triggers, Position::only), 0, "only triggers");
  expect(stats.merges_due, 4, "queued nodes due");
  expect(stats.folded_before, 1, "folded before");
  expect(stats.folded_after, 1, "folded after");
  expect(stats.failed, 2, "failed");
  expect(stats.skipped_refilled + stats.skipped_other, 0, "skipped");
  expect(at(stats.due_folded_at, Position::tail), 1, "tail folds");
  expect(at(stats.due_folded_at, Position::middle), 1, "middle folds");
  expect(at(stats.due_folded_at, Position::head), 0, "head folds");
  expect(at(stats.due_failed_at, Position::head), 1, "head failures");
  expect(at(stats.due_failed_at, Position::tail), 1, "tail failures");
  expect(at(stats.due_failed_at, Position::middle), 0, "middle failures");
  expect(stats.failed_before.no_neighbour, 1, "before: no neighbour");
  expect(stats.failed_before.too_full, 1, "before: too full");
  expect(stats.failed_after.no_neighbour, 1, "after: no neighbour");
  expect(stats.failed_after.too_full, 1, "after: too full");
  expect(stats.orders_moved_in_folds, 16, "orders moved");
  expect(at(stats.nodes_freed_at, Position::tail), 1, "tail nodes freed");
  expect(at(stats.nodes_freed_at, Position::middle), 1, "middle nodes freed");
  expect(at(stats.nodes_freed_at, Position::only), 2, "only nodes freed");
  expect(at(stats.nodes_freed_at, Position::head), 0, "head nodes freed");
  expect(stats.requests_add, 82, "add requests");
  expect(stats.requests_ioc, 45, "ioc requests");
  expect(stats.requests_cancel, 35, "cancel requests");
  expect(stats.requests_amend, 5, "amend requests");
  expect(stats.requests_stale, 2, "stale");
  expect(stats.amend_unchanged, 1, "amend unchanged");
  expect(stats.amend_shrunk_in_place, 1, "amend shrunk");
  expect(stats.amend_requeued, 1, "amend requeued");
  expect(stats.amend_crossed, 1, "amend crossed");
  expect(stats.add_joined_tail, 75, "joined tail");
  expect(stats.add_new_node_tail_full, 3, "new node, tail full");
  expect(stats.add_new_level, 5, "new level");
  expect(stats.add_new_node_totals_overflow + stats.add_new_node_tail_wide +
             stats.add_wide_order, 0, "other placements");
  expect(stats.node_from_fresh, 5, "nodes from fresh");
  expect(stats.node_from_free_list, 3, "nodes from the free list");
  expect(stats.matches, 1, "matches");
  expect(stats.orders_traded, 1, "orders traded");
  expect(stats.match_nodes_read[0], 1, "matches reading one node");
  expect(stats.match_levels_swept[0], 1, "matches sweeping one level");
  expect(stats.levels_created, 5, "levels created");
  expect(stats.levels_emptied_by_cancel, 2, "levels emptied by cancel");
  expect(stats.levels_emptied_by_match, 0, "levels emptied by match");
  expect(stats.blocks_by_size[0], 1, "blocks of 1");
  expect(stats.blocks_by_size[1], 1, "blocks of 2-4");
  expect(stats.blocks_by_size[4], 1, "blocks of 33+");
  expect(stats.blocks_by_size[2] + stats.blocks_by_size[3], 0, "other blocks");
  expect(stats.requests_rejected_no_node + stats.requests_rejected_no_ticket, 0,
         "rejected");
  expect(census.live_nodes, 4, "census nodes");
  expect(census.live_orders, 47, "census orders");
  expect(census.levels_with_orders, 3, "census levels");
  expect(census.books_with_orders, 1, "census books");
  expect(census.max_span_ticks, 3, "census span (price 3 to price 6)");
  expect(census.tickets_issued, 80, "census tickets issued");
  // And the relations that hold for every run.
  Observed seen;
  seen.add_calls = 82;
  seen.ioc_calls = 45;
  seen.cancel_calls = 35;
  seen.cancel_stale = 1;
  seen.amend_calls = 5;
  seen.amend_stale = 1;
  seen.traded = 1;
  seen.amend_traded = 1;
  seen.add_resting = 82;
  seen.amend_resting = 3;
  seen.blocks_by_size = {1, 1, 0, 0, 1};
  ok &= counters_consistent(book, seen, true, 1, "pinned scenario");
  std::printf("%-28s %s\n", "pinned scenario", ok ? "OK" : "MISMATCH");
  return ok;
}

// Two edge cases with known answers.
//
//  A wide order at the back of a level. After 70,001 lots (a node of its own)
//  an order of 1 needs a new node because the last node is wide. Cancel it and
//  the wide node is last again; add another 1 and it is the same case again.
//  A level whose last node holds 65,535 lots turns a further 1 away for a
//  different reason: the totals would overflow.
//
//  A full pool. Eight levels of two full nodes use all 16 nodes and all 256
//  tickets. Moving one order to another price needs a node, so the amend is
//  rejected, the order is gone and its handle is dead.
bool pinned_edge_cases() {
  using Book = lob::rt16_engine<StatsPinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  pinned edge cases: %s is %llu, wanted %llu\n", what,
                   (unsigned long long)actual, (unsigned long long)wanted);
      ok = false;
    }
  };
  {
    Book book(1);
    (void)book.add(0, Side::sell, 5, 70001, 7, no_fills);
    const Handle small = book.add(0, Side::sell, 5, 1, 7, no_fills).resting;
    (void)book.cancel(small);
    (void)book.add(0, Side::sell, 5, 1, 7, no_fills);
    (void)book.add(0, Side::sell, 6, 65535, 7, no_fills);
    (void)book.add(0, Side::sell, 6, 1, 7, no_fills);
    const lob::rt16_stats& stats = book.stats();
    expect(stats.add_wide_order, 1, "wide orders placed");
    expect(stats.add_new_node_tail_wide, 2, "new node because the tail is wide");
    expect(stats.add_new_node_tail_full, 0, "new node because the tail is full");
    expect(stats.add_new_node_totals_overflow, 1, "new node because of overflow");
    expect(stats.add_new_level, 1, "new levels (the wide order's does not count)");
    expect(stats.add_joined_tail, 0, "joined the tail");
    expect(stats.levels_created, 2, "levels created");
    expect(stats.nodes_freed_at[static_cast<std::size_t>(
               lob::rt16_node_position::tail)], 1, "tail nodes freed");
    // A sweep of everything: prices 5 (a wide order and 1 lot), 6 (65,535 and
    // 1 lots) and a lone wide order at price 7. Three levels, all emptied by
    // the match; the last goes through the wide-order path.
    (void)book.add(0, Side::sell, 7, 80000, 7, no_fills);
    const Book::result swept =
        book.add(0, Side::buy, 7, 70002 + 65536 + 80000, 7, no_fills,
                 Book::time_in_force::immediate_or_cancel);
    expect(swept.filled, 70002 + 65536 + 80000, "lots traded by the big sweep");
    expect(stats.matches, 1, "matches");
    expect(stats.orders_traded, 5, "orders traded");
    expect(stats.match_levels_swept[2], 1, "sweeps of three levels");
    expect(stats.match_nodes_read[4], 1, "sweeps reading five nodes");
    expect(stats.levels_emptied_by_match, 3, "levels emptied by the match");
    expect(stats.levels_emptied_by_cancel, 0, "levels emptied by a cancel");
    Observed seen;
    seen.add_calls = 6;
    seen.add_resting = 6;
    seen.ioc_calls = 1;
    seen.traded = 1;
    seen.cancel_calls = 1;
    ok &= counters_consistent(book, seen, false, 1, "pinned wide tail");
  }
  {
    Book book(1);
    std::vector<Handle> handles;
    for (std::uint32_t price = 0; price < 8; ++price) {
      for (int count = 0; count < 32; ++count) {
        handles.push_back(book.add(0, Side::sell, price, 1, 7, no_fills).resting);
      }
    }
    expect(book.free_nodes(), 0, "free nodes after filling the pool");
    // An order in the second node of price 1 moves to price 0, whose last
    // node is full.
    const Handle moving = handles[32 + 20];
    const Book::result moved = book.amend(moving, 0, 1, no_fills);
    expect(moved.rejected ? 1 : 0, 1, "amend rejected");
    expect(book.cancel(moving) ? 1 : 0, 0, "cancel of the rejected order's handle");
    const lob::rt16_stats& stats = book.stats();
    expect(stats.amend_rejected, 1, "amend rejected counter");
    expect(stats.amend_requeued + stats.amend_crossed, 0, "amend requeued or crossed");
    expect(stats.requests_rejected_no_node, 1, "rejected, no node");
    expect(stats.requests_rejected_no_ticket, 0, "rejected, no ticket");
    expect(stats.requests_stale, 1, "stale");
    Observed seen;
    seen.add_calls = 256;
    seen.add_resting = 256;
    seen.amend_calls = 1;
    seen.amend_rejected = 1;
    seen.rejected = 1;
    seen.cancel_calls = 1;
    seen.cancel_stale = 1;
    ok &= counters_consistent(book, seen, false, 1, "pinned full pool");
  }
  std::printf("%-28s %s\n", "pinned edge cases", ok ? "OK" : "MISMATCH");
  return ok;
}

// A small known book that pins what the other scenarios do not: a sweep over
// two levels that empties the first, one tidy-up skipped because its node
// filled up again and one because its node was freed, and the census of the
// final state, figure by figure. Two instruments; a tidy-up on the next cancel.
//
//  Instrument 0, sells: price 1 holds 17 orders (nodes of 16 and 1), price 2
//  holds 3, price 3 holds 16, price 4 holds 1, price 5 holds 2, price 6 holds
//  37 (16, 16, 5) and price 7 holds 17 (16, 1).
//   1. 8 cancels leave price 3's only node at half: queued (only).
//   2. An add at price 3 refills it above half.
//   3. A cancel of price 4's one order: the queued node is due and is
//      skipped (refilled); price 4 empties by that cancel. Then one more
//      cancel at price 3 and one more add put it through the same again.
//   4. 8 cancels leave price 1's first node at half: queued (head). The first
//      of them finds price 3's node due again: skipped (refilled), so that
//      kind is counted twice and "other" once.
//   5. A buy of 10 at price 2 sweeps price 1 (8 + 1 orders, emptying it) and
//      takes 1 order of price 2: two levels, three nodes, ten orders.
//   6. A cancel at price 5: the queued node was freed by the sweep, so it is
//      skipped (other).
//  Then one buy order at price 0 and one at price 1 (instrument 0), and one
//  sell at price 4 on instrument 1, give the census three books to tell apart.
bool pinned_sweep_and_census() {
  using Book = lob::rt16_engine<StatsPinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  Book book(2);
  Observed seen;
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  pinned sweep and census: %s is %llu, wanted %llu\n",
                   what, (unsigned long long)actual, (unsigned long long)wanted);
      ok = false;
    }
  };
  const auto add_order = [&](std::uint32_t instrument, Side side,
                             std::uint32_t price) {
    const Book::result result = book.add(instrument, side, price, 1, 7, no_fills);
    observe_add<Book::result, Handle>(seen, result, false);
    return result.resting;
  };
  const auto cancel_order = [&](Handle handle) {
    ++seen.cancel_calls;
    seen.cancel_stale += static_cast<std::uint64_t>(!book.cancel(handle));
  };
  std::array<std::vector<Handle>, 8> at_price;
  const std::array<int, 8> order_counts{0, 17, 3, 16, 1, 2, 37, 17};
  for (std::uint32_t price = 1; price < 8; ++price) {
    for (int count = 0; count < order_counts[price]; ++count) {
      at_price[price].push_back(add_order(0, Side::sell, price));
    }
  }
  for (int index = 0; index < 8; ++index) cancel_order(at_price[3][index]);
  (void)add_order(0, Side::sell, 3);
  cancel_order(at_price[4][0]);
  cancel_order(at_price[3][8]);
  (void)add_order(0, Side::sell, 3);
  for (int index = 0; index < 8; ++index) cancel_order(at_price[1][index]);
  const Book::result swept = book.add(0, Side::buy, 2, 10, 7, no_fills,
                                      Book::time_in_force::immediate_or_cancel);
  observe_add<Book::result, Handle>(seen, swept, true);
  expect(swept.filled, 10, "lots traded by the sweep");
  cancel_order(at_price[5][0]);
  (void)add_order(0, Side::buy, 0);
  (void)add_order(0, Side::buy, 1);
  (void)add_order(1, Side::sell, 4);

  const lob::rt16_stats& stats = book.stats();
  const lob::rt16_census census = book.census();
  using Position = lob::rt16_node_position;
  const auto at = [](const lob::rt16_stats::by_position& counts,
                     Position position) {
    return counts[static_cast<std::size_t>(position)];
  };
  expect(stats.merges_due, 3, "queued nodes due");
  expect(stats.skipped_refilled, 2, "skipped, refilled");
  expect(stats.skipped_other, 1, "skipped, other");
  expect(stats.folded_before + stats.folded_after + stats.failed, 0,
         "folded or failed");
  expect(at(stats.merge_triggers, Position::only), 2, "only triggers");
  expect(at(stats.merge_triggers, Position::head), 1, "head triggers");
  expect(at(stats.merge_triggers, Position::middle) +
             at(stats.merge_triggers, Position::tail), 0, "other triggers");
  expect(stats.matches, 1, "matches");
  expect(stats.orders_traded, 10, "orders traded");
  const std::array<std::uint64_t, 9> nodes_read{0, 0, 1, 0, 0, 0, 0, 0, 0};
  const std::array<std::uint64_t, 4> levels_swept{0, 1, 0, 0};
  expect(stats.match_nodes_read == nodes_read ? 1 : 0, 1, "nodes read histogram");
  expect(stats.match_levels_swept == levels_swept ? 1 : 0, 1,
         "levels swept histogram");
  expect(stats.levels_emptied_by_match, 1, "levels emptied by the match");
  expect(stats.levels_emptied_by_cancel, 1, "levels emptied by a cancel");
  expect(stats.levels_created, 10, "levels created");
  expect(at(stats.nodes_freed_at, Position::head), 1, "head nodes freed");
  expect(at(stats.nodes_freed_at, Position::only), 2, "only nodes freed");
  expect(at(stats.nodes_freed_at, Position::middle) +
             at(stats.nodes_freed_at, Position::tail), 0,
         "middle or tail nodes freed");
  // The census of the final state.
  std::array<std::array<std::uint64_t, 16>, lob::rt16_node_position_count>
      fill{};
  fill[static_cast<std::size_t>(Position::head)][15] = 2;    // prices 6 and 7
  fill[static_cast<std::size_t>(Position::middle)][15] = 1;  // price 6
  fill[static_cast<std::size_t>(Position::tail)][4] = 1;     // price 6: 5 orders
  fill[static_cast<std::size_t>(Position::tail)][0] = 1;     // price 7: 1 order
  fill[static_cast<std::size_t>(Position::only)][0] = 4;
  fill[static_cast<std::size_t>(Position::only)][1] = 1;     // price 2: 2 orders
  fill[static_cast<std::size_t>(Position::only)][8] = 1;     // price 3: 9 orders
  expect(census.node_fill == fill ? 1 : 0, 1, "node fill by position");
  const std::array<std::uint64_t, 9> nodes_per_level{6, 1, 1, 0, 0, 0, 0, 0, 0};
  expect(census.nodes_per_level == nodes_per_level ? 1 : 0, 1, "nodes per level");
  expect(census.live_nodes, 11, "census nodes");
  expect(census.live_orders, 69, "census orders");
  expect(census.levels_with_orders, 8, "census levels");
  expect(census.wide_nodes, 0, "census wide nodes");
  expect(census.books_with_orders, 3, "census books");
  expect(census.max_nodes_per_book, 8, "most nodes in a book");
  expect(census.max_orders_per_book, 66, "most orders in a book");
  expect(census.max_levels_per_book, 5, "most levels in a book");
  expect(census.max_span_ticks, 5, "largest span");
  expect(census.sum_span_ticks, 6, "summed span");
  expect(census.busiest_book, 1, "busiest book (instrument 0 sell)");
  ok &= counters_consistent(book, seen, false, 2, "pinned sweep and census");
  std::printf("%-28s %s\n", "pinned sweep and census", ok ? "OK" : "MISMATCH");
  return ok;
}

}  // namespace

int main() {
  bool allOk = true;
  static const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  for (u32 book_count : {1u, 100u}) {
    for (int mixIdx = 0; mixIdx < 4; ++mixIdx) {
      Workload workload =
          generate(Cfg{book_count, 10000, mixIdx, 0.5, 2000000, 2.0,
                       99 + (u64)book_count * 7 + (u64)mixIdx});
      std::printf("-- books=%u mix=%d (%s) --\n", book_count, mixIdx,
                  mixName[mixIdx]);
      // Single calls record each cancel's handle; process() reuses them.
      std::vector<std::uint64_t> recorded;
      const auto both = [&](auto tag, const char* name) {
        using Config = decltype(tag);
        const std::string direct_name = std::string(name);
        bool ok = replay<Config>(workload, &recorded, false, direct_name.c_str(),
                                 book_count, mixIdx);
        const std::string process_name = direct_name + " via process()";
        ok &= replay<Config>(workload, &recorded, true, process_name.c_str(),
                             book_count, mixIdx);
        return ok;
      };
      allOk &= both(Default{}, "default (rt16td)");
      allOk &= both(MergeDelay1{}, "merge_delay=1");
      allOk &= both(MergeDelay64{}, "merge_delay=64");
      allOk &= both(TinyLookahead{}, "lookahead 2/1");
      allOk &= both(WideBook{}, "levels_per_book=200");
      allOk &= both(StatsOn{}, "collect_stats=true");
    }
  }
  // Workloads with amends and with orders too big for a shared node. The
  // counters are held against the reference model and what the calls returned.
  for (u32 book_count : {1u, 100u}) {
    Workload workload = generate(Cfg{book_count, 10000, 3, 0.5, 2000000, 2.0,
                                     991 + (u64)book_count * 7, 0.2, 0.01});
    std::printf("-- books=%u amends and wide orders --\n", book_count);
    std::vector<std::uint64_t> recorded;
    allOk &= replay<Default>(workload, &recorded, false, "amend+wide", book_count, 3);
    allOk &= replay<Default>(workload, &recorded, true, "amend+wide via process()",
                             book_count, 3);
    allOk &= replay<StatsOn>(workload, &recorded, false, "amend+wide, stats on",
                             book_count, 3, true);
    allOk &= replay<StatsOn>(workload, &recorded, true,
                             "amend+wide, stats on via process()", book_count, 3,
                             true);
  }
  std::printf("-- random streams on tiny pools --\n");
  for (std::uint64_t seed : {1ULL, 2ULL, 3ULL}) {
    for (const bool use_process : {false, true}) {
      allOk &= stream_check<StatsFewNodes>("few nodes", seed, use_process, 300000, 45, 30,
                                           true, false, false);
      allOk &= stream_check<StatsFewTickets>("few tickets, 8-bit gens", seed,
                                             use_process, 180000, 30, 50, false,
                                             true, true);
    }
  }
  allOk &= pinned_scenario();
  allOk &= pinned_edge_cases();
  allOk &= pinned_sweep_and_census();
  std::printf("%s\n", allOk ? "ALL OK" : "SOME MISMATCHED");
  return allOk ? 0 : 1;
}
