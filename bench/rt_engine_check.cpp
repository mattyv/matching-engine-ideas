// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// rt_engine_check.cpp - proves include/lob/rt/engine.hpp matches
// lob_bench.cpp's reference model.
//
// Build and run: make check or make quick (GCC 16.2, named in toolchain.mk), make
// check-clang (Clang 22); the binary is build/rt_engine_check.
//
// Reuses lob_bench.cpp's generate()/Workload/Message/mix() (via LOB_NO_MAIN, as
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
// generated workload through lob::rt_engine<> (default config == "rt16td":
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
// passed to cancel(). The engine carries the external order ID (Message::orderId)
// as the owner reported on a fill.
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

#include "lob/rt/engine.hpp"
#include "rt_stats_check.hpp"
#include "lob_bench.cpp"

using namespace rt_check;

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
// needs exactly two). The workload's prices are all below kLevelsPerBook (128), so they fit
// within this wider level space unchanged.
struct WideBook : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};

// The default config with the counters on. It must give the same fills and
// totals as the others, and its counters must agree with each other, with the
// reference model, and with what this program itself sees the engine return.
// A staggered width (132 levels), as a wide book would have.
struct Staggered : Default {
  static constexpr std::uint32_t levels_per_book = lob::staggered_levels(128);
};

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

// 16-bit totals with wide orders switched off (allow_wide_orders = false): no
// wide-node code is compiled in, so every order that rests must be at most
// 65,535 lots, and only an immediate-or-cancel order may be bigger.
struct NoWideDefault : lob::rt16_default_policy {
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
  static constexpr bool allow_wide_orders = false;
};
struct NoWideStatsOn : NoWideDefault {
  static constexpr bool collect_stats = true;
};
struct NoWidePinned : lob::rt16_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr bool collect_stats = true;
  static constexpr bool allow_wide_orders = false;
};

// The 32-bit-total engine (rt32: 8 orders to a node, no wide nodes), in the
// same shapes as the 16-bit ones above. It must give the same fills and totals
// as the reference model, including for orders above 65,535 lots, which at 32
// bits share nodes like any other.
struct Rt32Default : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct Rt32MergeDelay1 : lob::rt32_default_policy {
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct Rt32WideBook : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = 200;
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
};
struct Rt32Staggered : Rt32Default {
  static constexpr std::uint32_t levels_per_book =
      lob::staggered_levels(128, 32);
};

struct Rt32StatsOn : lob::rt32_default_policy {
  static constexpr std::size_t node_capacity = kCheckNodeCapacity;
  static constexpr std::size_t max_live_orders = kCheckMaxLiveOrders;
  static constexpr bool collect_stats = true;
};
struct Rt32StatsFewNodes : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::size_t node_capacity = 48;
  static constexpr std::size_t max_live_orders = 400;
  static constexpr bool collect_stats = true;
};
struct Rt32StatsFewTickets : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::size_t node_capacity = 400;
  static constexpr std::size_t max_live_orders = 60;
  static constexpr std::uint32_t generation_bits = 8;
  static constexpr bool collect_stats = true;
};
// For the hand-built 32-bit scenarios: a tidy-up runs on the very next cancel,
// and a few levels and nodes are all that is needed.
struct Rt32Pinned : lob::rt32_default_policy {
  static constexpr std::uint32_t levels_per_book = 8;
  static constexpr std::uint32_t merge_delay = 1;
  static constexpr std::size_t node_capacity = 16;
  static constexpr std::size_t max_live_orders = 256;
  static constexpr bool collect_stats = true;
};

// The census's per-book orders against the reference model's: how many books
// hold orders, the most orders in one, and which book that is (the first, when
// several tie). Benchmark book b is instrument b, sell side, so engine book
// 2 * b + 1.
inline bool books_match_reference(const lob::rt_census& census,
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
// one lob::rt_engine<BookConfig>, reproducing the benchmark's checksum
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
  using Book = lob::rt_engine<BookConfig>;
  using Handle = typename Book::handle;
  using Side = typename Book::side;
  using Tif = typename Book::time_in_force;
  using Result = typename Book::result;
  static_assert(Book::levels_per_book >= kLevelsPerBook,
                "rt_engine_check: a BookConfig's levels_per_book must be at "
                "least as wide as the "
                "workload's own kLevelsPerBook, or generated prices will not fit");
  // node_capacity and max_live_orders are fixed on BookConfig now, not
  // constructor arguments -- check this workload against them rather than
  // sizing an argument.
  const std::size_t neededNodes =
      recording_node_capacity(workload.liveTarget);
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
  Book book(workload.bookCount);
  std::vector<Handle> handles(workload.totalAdds);
  // The generator never gave a CANCEL message its order's book (the old
  // single-sided engine's cancel() didn't take one), so this program must
  // remember it itself, keyed by the same external id as `handles`.
  std::vector<u32> extBook(workload.totalAdds);
  u64 cks = 0;
  Observed seen;
  auto fillcb = [&](std::uint32_t /*ticket*/, std::uint32_t owner,
                    std::uint32_t qty, std::uint32_t /*price*/,
                    std::uint32_t /*leaves*/) {
    cks += mix(static_cast<u64>(owner)) * static_cast<u64>(qty);
  };
  auto restfill = [](std::uint32_t, std::uint32_t, std::uint32_t,
                     std::uint32_t, std::uint32_t) {};
  const size_t message_count = workload.messages.size();
  if (use_process) {
    std::vector<lob::request> reqs(message_count);
    for (size_t index = 0; index < message_count; ++index) {
      const Message& message = workload.messages[index];
      lob::request built{};
      built.instrument = message.book;
      built.price = message.price;
      built.qty = message.qty;
      built.side = static_cast<std::uint8_t>(Side::sell);
      if (message.type == ADD) {
        built.type = static_cast<std::uint8_t>(lob::request_type::add);
        built.owner = message.orderId;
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
      const Message& message = workload.messages[index];
      if (message.type == ADD) {
        extBook[message.orderId] = message.book;
      } else if (message.type == CANCEL) {
        reqs[index].instrument = extBook[message.orderId];
      }
    }
    // Block index at which each request's result is reported.
    size_t blockStart = 0;
    const auto done = [&](size_t index, const Result& result) {
      const size_t message = blockStart + index;
      switch (workload.messages[message].type) {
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
      const Message& message = workload.messages[index];
      if (message.type == ADD) {
        extBook[message.orderId] = message.book;
        const Result result = book.add(message.book, Side::sell, message.price, message.qty, message.orderId,
                                    restfill, Tif::rest);
        observe_add<Result, Handle>(seen, result, false);
        handles[message.orderId] = result.resting;
      } else if (message.type == CANCEL) {
        if (recorded != nullptr) {
          (*recorded)[index] = handles[message.orderId].value();
        }
        ++seen.cancel_calls;
        seen.cancel_stale += static_cast<std::uint64_t>(!book.cancel(handles[message.orderId]));
      } else if (message.type == AMEND) {
        if (recorded != nullptr) {
          (*recorded)[index] = handles[message.orderId].value();
        }
        const Result result = book.amend(handles[message.orderId], message.price, message.qty, fillcb);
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
  bool ok = cks == workload.referenceChecksum && book.resting_lots() == workload.refLots;
  if constexpr (BookConfig::collect_stats) {
    ok &= counters_consistent(book, seen, use_process, workload.bookCount, label);
    if constexpr (BookConfig::total_bits == 32 || !BookConfig::allow_wide_orders) {
      // No wide nodes at 32 bits, or with allow_wide_orders off: nothing is
      // placed as wide, and (these workloads' orders being small) no add is
      // turned away for a total that would overflow.
      const lob::rt_stats& narrow_stats = book.stats();
      const lob::rt_census narrow_census = book.census();
      if (narrow_stats.add_wide_order != 0 || narrow_census.wide_nodes != 0 ||
          narrow_stats.add_new_node_tail_wide != 0 ||
          narrow_stats.add_new_node_totals_overflow != 0 ||
          narrow_stats.failed_before.overflow + narrow_stats.failed_before.wide +
                  narrow_stats.failed_after.overflow +
                  narrow_stats.failed_after.wide !=
              0) {
        std::fprintf(stderr, "  %-28s an engine without wide nodes reported them (or overflows)\n", label);
        ok = false;
      }
      for (const auto& position_counts : narrow_census.node_fill) {
        for (std::size_t held = Book::slots_per_node;
             held < position_counts.size(); ++held) {
          if (position_counts[held] != 0) {
            std::fprintf(stderr, "  %-28s census: a node holds more than %zu orders\n",
                         label, Book::slots_per_node);
            ok = false;
          }
        }
      }
    }
    // Against the reference model.
    const lob::rt_stats& stats = book.stats();
    const lob::rt_census census = book.census();
    if (stats.orders_traded != workload.refTraded ||
        census.live_orders != workload.refOrders ||
        (BookConfig::total_bits == 16 && expect_wide && stats.add_wide_order == 0) ||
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
        (unsigned long long)cks, (unsigned long long)workload.referenceChecksum,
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
  using Book = lob::rt_engine<BookConfig>;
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
  const lob::rt_stats& stats = book.stats();
  const lob::rt_census census = book.census();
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
             (stats.merges_due > 0 &&
              (BookConfig::total_bits == 32 || stats.add_wide_order > 0)),
         "stream too tame: no tidy-up or wide order");
  expect(BookConfig::total_bits == 16 ||
             (stats.add_wide_order == 0 && census.wide_nodes == 0),
         "wide order placed by a 32-bit engine");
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
  using Book = lob::rt_engine<StatsPinned>;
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

  const lob::rt_stats& stats = book.stats();
  const lob::rt_census census = book.census();
  const auto at = [](const lob::rt_stats::by_position& counts,
                     lob::rt_node_position position) {
    return counts[static_cast<std::size_t>(position)];
  };
  using Position = lob::rt_node_position;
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
  using Book = lob::rt_engine<StatsPinned>;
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
    const lob::rt_stats& stats = book.stats();
    expect(stats.add_wide_order, 1, "wide orders placed");
    expect(stats.add_new_node_tail_wide, 2, "new node because the tail is wide");
    expect(stats.add_new_node_tail_full, 0, "new node because the tail is full");
    expect(stats.add_new_node_totals_overflow, 1, "new node because of overflow");
    expect(stats.add_new_level, 1, "new levels (the wide order's does not count)");
    expect(stats.add_joined_tail, 0, "joined the tail");
    expect(stats.levels_created, 2, "levels created");
    expect(stats.nodes_freed_at[static_cast<std::size_t>(
               lob::rt_node_position::tail)], 1, "tail nodes freed");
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
    const lob::rt_stats& stats = book.stats();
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

// Prices outside the book are refused and counted as their own cause.
// StatsPinned has 8 levels, so 8 is the first bad price. An add and an
// immediate-or-cancel add are counted as requests and as rejected, an amend
// to a bad price is counted too and leaves the order resting with its handle
// live, and nothing else moves: no fills, no placements, no amend outcome.
bool bad_price_counted() {
  using Book = lob::rt_engine<StatsPinned>;
  using Side = Book::side;
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  Book book(1);
  const Book::result first_add = book.add(0, Side::sell, 5, 4, 7, no_fills);
  const Book::handle resting = first_add.resting;
  const Book::result bad_add = book.add(0, Side::buy, 8, 1, 7, no_fills);
  const Book::result bad_ioc =
      book.add(0, Side::sell, 0xFFFFFFFFu, 1, 7, no_fills,
               Book::time_in_force::immediate_or_cancel);
  const Book::result bad_amend = book.amend(resting, 9, 4, no_fills);
  bool ok = bad_add.rejected && bad_ioc.rejected && bad_amend.rejected &&
            !bad_amend.stale;
  const lob::rt_stats& stats = book.stats();
  ok &= stats.requests_rejected_bad_price == 3 &&
        stats.requests_rejected_no_node == 0 &&
        stats.requests_rejected_no_ticket == 0 && stats.requests_add == 2 &&
        stats.requests_ioc == 1 && stats.requests_amend == 1 &&
        stats.amend_rejected == 0 && stats.amend_requeued == 0;
  // Tallied by the same functions every other check uses, so a bad-price amend
  // is held to what counters_consistent expects of it.
  Observed seen;
  observe_add<Book::result, Book::handle>(seen, first_add, false);
  observe_add<Book::result, Book::handle>(seen, bad_add, false);
  observe_add<Book::result, Book::handle>(seen, bad_ioc, true);
  observe_amend<Book::result, Book::handle>(seen, bad_amend, true);
  ok &= counters_consistent(book, seen, false, 1, "bad price counters");
  ok &= book.cancel(resting) && book.resting_lots() == 0;  // handle was live
  std::printf("%-28s %s\n", "bad price counted", ok ? "OK" : "MISMATCH");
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
  using Book = lob::rt_engine<StatsPinned>;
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

  const lob::rt_stats& stats = book.stats();
  const lob::rt_census census = book.census();
  using Position = lob::rt_node_position;
  const auto at = [](const lob::rt_stats::by_position& counts,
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
  std::array<std::array<std::uint64_t, 16>, lob::rt_node_position_count>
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


// The 32-bit engine at the top of the u32 range, where a signed compare or a
// 16-bit total would go wrong. One price level is filled with the given order
// sizes (its total may reach 0xFFFFFFFF, the most a level may hold), then swept
// by immediate-or-cancel buys; after each sweep the fills (quantity, what is
// left, ticket) and the level's total are held against a plain model. The
// totals pass 2^31 here, and a node's total is never more than its level's.
bool rt32_extremes() {
  using Book = lob::rt32_engine<Rt32Pinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  struct Resting {
    Handle handle;
    std::uint32_t qty;
  };
  struct Fill {
    std::uint32_t ticket, qty, leaves;
  };
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* scenario, const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  rt32 extremes (%s): %s is %llu, wanted %llu\n",
                   scenario, what, (unsigned long long)actual,
                   (unsigned long long)wanted);
      ok = false;
    }
  };
  const auto run = [&](const char* scenario,
                       const std::vector<std::uint32_t>& sizes,
                       const std::vector<std::uint32_t>& sweeps,
                       bool amend_and_cancel) {
    Book book(1);
    std::vector<Resting> model;  // price 3, oldest first
    std::vector<Fill> seen;
    const auto record = [&](std::uint32_t ticket, std::uint32_t, std::uint32_t qty,
                            std::uint32_t, std::uint32_t leaves) {
      seen.push_back(Fill{ticket, qty, leaves});
    };
    const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                             std::uint32_t, std::uint32_t) {};
    const auto model_total = [&] {
      std::uint64_t sum = 0;
      for (const Resting& order : model) sum += order.qty;
      return sum;
    };
    const auto check_totals = [&](const char* when) {
      expect(book.level_total(0, Side::sell, 3), model_total(), scenario, when);
      expect(book.resting_lots(), model_total(), scenario, when);
      expect(book.census().wide_nodes, 0, scenario, "wide nodes");
      expect(book.census().live_orders, model.size(), scenario, "live orders");
    };
    for (const std::uint32_t qty : sizes) {
      const Handle handle = book.add(0, Side::sell, 3, qty, 7, no_fills).resting;
      model.push_back(Resting{handle, qty});
    }
    check_totals("level total after the adds");
    expect(book.census().live_nodes, (sizes.size() + 7) / 8, scenario, "nodes");
    const auto sweep = [&](std::uint32_t qty) {
      seen.clear();
      const auto outcome = book.add(0, Side::buy, 3, qty, 9, record,
                                    Book::time_in_force::immediate_or_cancel);
      std::vector<Fill> wanted;
      std::uint64_t left = qty;
      while (left != 0 && !model.empty()) {
        Resting& oldest = model.front();
        const std::uint32_t taken =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(left, oldest.qty));
        wanted.push_back(Fill{static_cast<std::uint32_t>(oldest.handle.value()),
                              taken, oldest.qty - taken});
        left -= taken;
        oldest.qty -= taken;
        if (oldest.qty == 0) model.erase(model.begin());
      }
      expect(outcome.filled, qty - left, scenario, "lots filled");
      expect(seen.size(), wanted.size(), scenario, "number of fills");
      for (std::size_t index = 0; index < std::min(seen.size(), wanted.size()); ++index) {
        expect(seen[index].qty, wanted[index].qty, scenario, "fill quantity");
        expect(seen[index].leaves, wanted[index].leaves, scenario, "fill leaves");
        expect(seen[index].ticket, wanted[index].ticket, scenario, "fill ticket");
      }
      check_totals("level total after a sweep");
    };
    if (amend_and_cancel) {
      // Shrink one order in place, move one to the back with a bigger size,
      // and cancel one, with totals past 2^31 in the node.
      const auto shrunk = book.amend(model[1].handle, 3, model[1].qty / 2, no_fills);
      expect(shrunk.resting == model[1].handle ? 1 : 0, 1, scenario, "shrink keeps the handle");
      model[1].qty /= 2;
      check_totals("level total after a shrink");
      // Chosen so the level's total ends at exactly 0xFFFFFFFF, the most a
      // level may hold (the amend's precondition).
      const std::uint32_t bigger = 0x2FFFFFFFU;
      const auto moved = book.amend(model[2].handle, 3, bigger, no_fills);
      expect(moved.resting == model[2].handle ? 1 : 0, 1, scenario, "re-add keeps the handle");
      const Resting requeued{model[2].handle, bigger};
      model.erase(model.begin() + 2);
      model.push_back(requeued);
      check_totals("level total after a re-add");
      expect(book.cancel(model[0].handle) ? 1 : 0, 1, scenario, "cancel");
      model.erase(model.begin());
      check_totals("level total after a cancel");
    }
    for (const std::uint32_t qty : sweeps) sweep(qty);
  };
  const std::uint32_t eighth_of_the_u32_range = 0x1FFFFFFFU;
  std::vector<std::uint32_t> eight_big(8, eighth_of_the_u32_range);
  run("two orders summing to 0xFFFFFFFF", {0x80000000U, 0x7FFFFFFFU},
      {0x7FFFFFFFU, 0x80000000U}, false);
  run("one order of 0xFFFFFFFF", {0xFFFFFFFFU}, {0xFFFFFFFEU, 1U}, false);
  run("sweep stops at exactly the first order", {0x90000000U, 0x6FFFFFFFU},
      {0x90000000U, 0x6FFFFFFFU}, false);
  run("sweep one lot past the first order", {0x90000000U, 0x6FFFFFFFU},
      {0x90000001U, 0x6FFFFFFEU}, false);
  std::vector<std::uint32_t> nine_big = eight_big;
  nine_big.push_back(7);  // the 9th order opens a second node: total 0xFFFFFFFF
  run("eight big orders and a ninth", nine_big, {0x90000000U, 0x40000000U, 0xFFFFFFFFU},
      false);
  run("amend and cancel past 2^31", nine_big, {0x10000000U, 0xFFFFFFFFU}, true);
  std::printf("%-28s %s\n", "rt32 extremes", ok ? "OK" : "MISMATCH");
  return ok;
}

#ifdef NDEBUG  // see the call in main()
// A 32-bit node's running total must not wrap. A caller's level may not hold
// more than 0xFFFFFFFF lots (a debug-build contract, so this check, built with
// NDEBUG like the rest, is the only place that breaks it, on purpose): two
// orders of 3,000,000,000 lots in one node would wrap a u32 total, so the engine
// must open a new node for the second, and a tidy-up that would fold such a
// pair into one node must refuse and say why (counted as an "overflow" refusal).
// Nothing here reads a level's total, which is past 2^32 and so means nothing.
bool rt32_overflow_checks() {
  using Book = lob::rt32_engine<Rt32Pinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  struct Fill {
    std::uint32_t ticket, qty, leaves;
  };
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* scenario, const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  rt32 overflow (%s): %s is %llu, wanted %llu\n",
                   scenario, what, (unsigned long long)actual,
                   (unsigned long long)wanted);
      ok = false;
    }
  };
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  const std::uint32_t three_billion = 3000000000U;
  const auto add_sell = [&](Book& book, std::uint32_t qty) {
    return book.add(0, Side::sell, 3, qty, 7, no_fills).resting;
  };
  const auto ticket_of = [](Handle handle) {
    return static_cast<std::uint32_t>(handle.value());
  };
  // Buys `qty` (immediate-or-cancel) at price 3 and compares every fill with the
  // wanted list: ticket, lots taken and lots the resting order has left. A node
  // whose total had wrapped would show here, as a wrong size or a wrong order.
  const auto sweep_and_compare = [&](Book& book, std::uint32_t qty,
                                     const std::vector<Fill>& wanted,
                                     const char* scenario) {
    std::vector<Fill> seen;
    const auto outcome = book.add(
        0, Side::buy, 3, qty, 9,
        [&](std::uint32_t ticket, std::uint32_t, std::uint32_t taken,
            std::uint32_t, std::uint32_t leaves) {
          seen.push_back(Fill{ticket, taken, leaves});
        },
        Book::time_in_force::immediate_or_cancel);
    std::uint64_t wanted_lots = 0;
    for (const Fill& fill : wanted) wanted_lots += fill.qty;
    expect(outcome.filled, wanted_lots, scenario, "lots filled");
    expect(seen.size(), wanted.size(), scenario, "number of fills");
    for (std::size_t index = 0; index < std::min(seen.size(), wanted.size()); ++index) {
      expect(seen[index].ticket, wanted[index].ticket, scenario, "fill ticket");
      expect(seen[index].qty, wanted[index].qty, scenario, "fill quantity");
      expect(seen[index].leaves, wanted[index].leaves, scenario, "fill leaves");
    }
  };
  {
    const char* scenario = "second big order opens a new node";
    Book book(1);
    const Handle first = add_sell(book, three_billion);
    const Handle second = add_sell(book, three_billion);
    expect(book.census().live_nodes, 2, scenario, "nodes");
    expect(book.stats().add_new_node_totals_overflow, 1, scenario,
           "new node because of overflow");
    expect(book.stats().add_joined_tail, 0, scenario, "joined the tail");
    sweep_and_compare(book, three_billion, {{ticket_of(first), three_billion, 0}},
                      scenario);
    sweep_and_compare(book, three_billion, {{ticket_of(second), three_billion, 0}},
                      scenario);
    expect(book.census().live_nodes, 0, scenario, "nodes after the sweeps");
  }
  {
    // Node A holds one big order. Node B holds another and then five small
    // ones. The cancel that takes B to four orders asks for a tidy-up; it
    // would fold B into A (slots are no problem: five of eight) and must be
    // refused because the totals would pass 2^32.
    const char* scenario = "fold into the node before is refused";
    Book book(1);
    const Handle big_a = add_sell(book, three_billion);
    const Handle big_b = add_sell(book, three_billion);
    std::vector<Handle> small;
    for (int count = 0; count < 4; ++count) small.push_back(add_sell(book, 1));
    small.push_back(add_sell(book, 1));  // five small orders in B: six of its eight slots
    (void)book.cancel(small[0]);
    (void)book.cancel(small[1]);  // B is down to four orders: queued
    (void)book.cancel(small[2]);  // the tidy-up of B runs first
    expect(book.stats().merges_due, 1, scenario, "tidy-ups due");
    expect(book.stats().failed_before.overflow, 1, scenario, "before: overflow");
    expect(book.stats().failed_before.too_full, 0, scenario, "before: too full");
    expect(book.stats().folded_before + book.stats().folded_after, 0, scenario,
           "folds");
    expect(book.census().live_nodes, 2, scenario, "nodes");
    // A: the big order. B: the big order, then what is left of the small ones.
    sweep_and_compare(book, three_billion, {{ticket_of(big_a), three_billion, 0}},
                      scenario);
    sweep_and_compare(book, three_billion + 2,
                      {{ticket_of(big_b), three_billion, 0},
                       {ticket_of(small[3]), 1, 0},
                       {ticket_of(small[4]), 1, 0}},
                      scenario);
    expect(book.resting_lots(), 0, scenario, "lots left");
  }
  {
    // The same, folding forward: node A (a big order and seven small ones,
    // full) is followed by node B (one big order).
    const char* scenario = "fold into the node after is refused";
    Book book(1);
    const Handle big_a = add_sell(book, three_billion);
    std::vector<Handle> small;
    for (int count = 0; count < 7; ++count) small.push_back(add_sell(book, 1));
    const Handle big_b = add_sell(book, three_billion);
    expect(book.census().live_nodes, 2, scenario, "nodes before the cancels");
    (void)book.cancel(small[0]);
    (void)book.cancel(small[1]);
    (void)book.cancel(small[2]);
    (void)book.cancel(small[3]);  // A has four orders: queued as the head
    (void)book.cancel(small[4]);  // the tidy-up of A runs first
    expect(book.stats().merges_due, 1, scenario, "tidy-ups due");
    expect(book.stats().failed_after.overflow, 1, scenario, "after: overflow");
    expect(book.stats().failed_after.too_full, 0, scenario, "after: too full");
    expect(book.stats().failed_before.no_neighbour, 1, scenario,
           "before: no neighbour");
    expect(book.stats().folded_before + book.stats().folded_after, 0, scenario,
           "folds");
    expect(book.census().live_nodes, 2, scenario, "nodes");
    // A is now the big order and two small ones (small[5], small[6]); B the big one.
    sweep_and_compare(book, three_billion + 2,
                      {{ticket_of(big_a), three_billion, 0},
                       {ticket_of(small[5]), 1, 0},
                       {ticket_of(small[6]), 1, 0}},
                      scenario);
    sweep_and_compare(book, three_billion, {{ticket_of(big_b), three_billion, 0}},
                      scenario);
    expect(book.resting_lots(), 0, scenario, "lots left");
  }
  std::printf("%-28s %s\n", "rt32 node overflow", ok ? "OK" : "MISMATCH");
  return ok;
}
#endif  // NDEBUG

// 16-bit totals with allow_wide_orders off. Orders that rest are at most 65,535
// lots (the largest a total holds); an immediate-or-cancel order is any size and
// must trade correctly against them, with whatever it cannot fill dropped.
// Price 3 holds, as four nodes (each order that would pass a node's 65,535 opens
// the next): A 65,535, B 1, C 65,535, D 2. An immediate-or-cancel buy of 140,000
// takes all four (131,073 lots) and drops the rest. Then two orders of 65,535
// and a buy of 100,000: the first fills whole, the second 34,465 (leaves
// 31,070). Then an order of 10 amended up to 65,535 (it moves to the back) and
// a buy of exactly 65,535 takes it whole. No counter ever mentions a wide node.
bool no_wide_orders() {
  using Book = lob::rt_engine<NoWidePinned>;
  using Handle = Book::handle;
  using Side = Book::side;
  struct Fill {
    std::uint32_t ticket, qty, leaves;
  };
  bool ok = true;
  const auto expect = [&](std::uint64_t actual, std::uint64_t wanted,
                          const char* scenario, const char* what) {
    if (actual != wanted) {
      std::fprintf(stderr, "  no wide orders (%s): %s is %llu, wanted %llu\n",
                   scenario, what, (unsigned long long)actual,
                   (unsigned long long)wanted);
      ok = false;
    }
  };
  const auto no_fills = [](std::uint32_t, std::uint32_t, std::uint32_t,
                           std::uint32_t, std::uint32_t) {};
  Book book(1);
  std::vector<Fill> seen;
  const auto record = [&](std::uint32_t ticket, std::uint32_t, std::uint32_t qty,
                          std::uint32_t, std::uint32_t leaves) {
    seen.push_back(Fill{ticket, qty, leaves});
  };
  const auto add_sell = [&](std::uint32_t qty) {
    return book.add(0, Side::sell, 3, qty, 7, no_fills).resting;
  };
  const auto buy = [&](std::uint32_t qty) {
    seen.clear();
    return book.add(0, Side::buy, 3, qty, 9, record,
                    Book::time_in_force::immediate_or_cancel);
  };
  const auto ticket_of = [](Handle handle) {
    return static_cast<std::uint32_t>(handle.value());
  };
  {
    const char* scenario = "four nodes, a bigger IOC";
    const Handle a = add_sell(65535), b = add_sell(1), c = add_sell(65535), d = add_sell(2);
    expect(book.census().live_nodes, 4, scenario, "nodes");
    expect(book.stats().add_new_node_totals_overflow, 3, scenario, "overflow openings");
    expect(book.level_total(0, Side::sell, 3), 131073, scenario, "level total");
    const auto outcome = buy(140000);
    expect(outcome.filled, 131073, scenario, "lots filled");
    expect(seen.size(), 4, scenario, "fills");
    const Handle handles[] = {a, b, c, d};
    const std::uint32_t sizes[] = {65535, 1, 65535, 2};
    for (std::size_t index = 0; index < std::min<std::size_t>(seen.size(), 4); ++index) {
      expect(seen[index].ticket, ticket_of(handles[index]), scenario, "fill ticket");
      expect(seen[index].qty, sizes[index], scenario, "fill quantity");
      expect(seen[index].leaves, 0, scenario, "fill leaves");
    }
    expect(book.resting_lots(), 0, scenario, "resting lots");
    expect(book.census().live_nodes, 0, scenario, "nodes after");
  }
  {
    const char* scenario = "a partial fill past 65,535";
    const Handle first = add_sell(65535), second = add_sell(65535);
    const auto outcome = buy(100000);
    expect(outcome.filled, 100000, scenario, "lots filled");
    expect(seen.size(), 2, scenario, "fills");
    if (seen.size() == 2) {
      expect(seen[0].ticket, ticket_of(first), scenario, "first ticket");
      expect(seen[0].qty, 65535, scenario, "first quantity");
      expect(seen[0].leaves, 0, scenario, "first leaves");
      expect(seen[1].ticket, ticket_of(second), scenario, "second ticket");
      expect(seen[1].qty, 34465, scenario, "second quantity");
      expect(seen[1].leaves, 31070, scenario, "second leaves");
    }
    expect(book.level_total(0, Side::sell, 3), 31070, scenario, "level total after");
    expect(buy(31070).filled, 31070, scenario, "rest of the second");
    expect(book.resting_lots(), 0, scenario, "resting lots");
  }
  {
    const char* scenario = "amend up to 65,535";
    const Handle small = add_sell(10);
    const Handle moved = book.amend(small, 3, 65535, no_fills).resting;
    expect(moved == small ? 1 : 0, 1, scenario, "handle kept");
    expect(book.level_total(0, Side::sell, 3), 65535, scenario, "level total");
    expect(buy(65535).filled, 65535, scenario, "lots filled");
    expect(seen.size(), 1, scenario, "fills");
    if (!seen.empty()) {
      expect(seen[0].qty, 65535, scenario, "fill quantity");
      expect(seen[0].leaves, 0, scenario, "fill leaves");
    }
  }
  expect(book.stats().add_wide_order, 0, "counters", "wide orders placed");
  expect(book.stats().add_new_node_tail_wide, 0, "counters", "tail wide");
  expect(book.stats().failed_before.wide + book.stats().failed_after.wide, 0,
         "counters", "wide refusals");
  expect(book.census().wide_nodes, 0, "counters", "wide nodes");
  std::printf("%-28s %s\n", "no wide orders", ok ? "OK" : "MISMATCH");
  return ok;
}

}  // namespace

int main(int argc, char** argv) {
  // "rt32-overflow" runs only rt32_overflow_checks (scripts/test_header.sh runs it
  // under the sanitizers, built with NDEBUG, which no other build of it does).
  if (argc > 1 && std::strcmp(argv[1], "rt32-overflow") == 0) {
#ifdef NDEBUG
    const bool only_ok = rt32_overflow_checks();
    std::printf("%s\n", only_ok ? "ALL OK" : "SOME MISMATCHED");
    return only_ok ? 0 : 1;
#else
    std::fprintf(stderr, "rt32-overflow needs a build with NDEBUG\n");
    return 2;
#endif
  }
  bool allOk = true;
  static const char* mixName[4] = {"1-lots", "small", "large", "mixed"};
  for (u32 book_count : {1u, 100u}) {
    for (int mixIdx = 0; mixIdx < 4; ++mixIdx) {
      Workload workload =
          generate(WorkloadConfig{book_count, 10000, static_cast<size_mix>(mixIdx), 0.5, 2000000, 2.0,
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
      allOk &= both(Staggered{}, "levels_per_book=132");
      allOk &= both(StatsOn{}, "collect_stats=true");
      // The same workloads on 32-bit totals (8 orders to a node).
      allOk &= both(Rt32Default{}, "rt32 default");
      allOk &= both(Rt32MergeDelay1{}, "rt32 merge_delay=1");
      allOk &= both(Rt32WideBook{}, "rt32 levels_per_book=200");
      allOk &= both(Rt32Staggered{}, "rt32 levels_per_book=130");
      allOk &= both(Rt32StatsOn{}, "rt32 collect_stats=true");
    }
  }
  // Workloads with amends and with orders too big for a shared node. The
  // counters are held against the reference model and what the calls returned.
  for (u32 book_count : {1u, 100u}) {
    Workload workload = generate(WorkloadConfig{book_count, 10000, mixed, 0.5, 2000000, 2.0,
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
    // 16-bit totals with wide orders off: the same stream, but only the
    // immediate-or-cancel orders are above 65,535 lots (nothing that rests is).
    {
      Workload resting_small = generate(WorkloadConfig{book_count, 10000, mixed, 0.5, 2000000, 2.0,
                                            991 + (u64)book_count * 7, 0.2, 0.01, false});
      allOk &= replay<NoWideDefault>(resting_small, &recorded, false, "no wide orders",
                                     book_count, 3);
      allOk &= replay<NoWideDefault>(resting_small, &recorded, true,
                                     "no wide orders via process()", book_count, 3);
      allOk &= replay<NoWideStatsOn>(resting_small, &recorded, false,
                                     "no wide orders, stats on", book_count, 3);
      allOk &= replay<NoWideStatsOn>(resting_small, &recorded, true,
                                     "no wide orders, stats on via process()",
                                     book_count, 3);
    }
    // 32-bit totals: the same orders above 65,535 lots share nodes, none wide.
    allOk &= replay<Rt32Default>(workload, &recorded, false, "rt32 amend+wide",
                                 book_count, 3);
    allOk &= replay<Rt32Default>(workload, &recorded, true,
                                 "rt32 amend+wide via process()", book_count, 3);
    allOk &= replay<Rt32StatsOn>(workload, &recorded, false,
                                 "rt32 amend+wide, stats on", book_count, 3);
    allOk &= replay<Rt32StatsOn>(workload, &recorded, true,
                                 "rt32 amend+wide, stats on via process()",
                                 book_count, 3);
  }
  std::printf("-- random streams on tiny pools --\n");
  for (std::uint64_t seed : {1ULL, 2ULL, 3ULL}) {
    for (const bool use_process : {false, true}) {
      allOk &= stream_check<StatsFewNodes>("few nodes", seed, use_process, 300000, 45, 30,
                                           true, false, false);
      allOk &= stream_check<StatsFewTickets>("few tickets, 8-bit gens", seed,
                                             use_process, 180000, 30, 50, false,
                                             true, true);
      allOk &= stream_check<Rt32StatsFewNodes>("rt32 few nodes", seed, use_process,
                                               300000, 45, 30, true, false, false);
      allOk &= stream_check<Rt32StatsFewTickets>("rt32 few tickets, 8-bit gens", seed,
                                                 use_process, 180000, 30, 50, false,
                                                 true, true);
    }
  }
  allOk &= pinned_scenario();
  allOk &= pinned_edge_cases();
  allOk &= bad_price_counted();
  allOk &= pinned_sweep_and_census();
  allOk &= rt32_extremes();
  allOk &= no_wide_orders();
#ifdef NDEBUG
  allOk &= rt32_overflow_checks();
#else
  // It breaks the level-total precondition on purpose, which a build with
  // contracts on (the sanitizer run) would rightly stop.
  std::printf("%-28s %s\n", "rt32 node overflow", "skipped (needs NDEBUG)");
#endif
  std::printf("%s\n", allOk ? "ALL OK" : "SOME MISMATCHED");
  return allOk ? 0 : 1;
}
