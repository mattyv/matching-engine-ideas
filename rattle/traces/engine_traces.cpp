// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// Random request streams through lob::rt_engine, written as AnTT modules for the specification (../book) to replay.
//
// What it does. For each of 11 small engine configurations (2 instruments, 8 price levels, 2 to 8 live orders, 1, 2,
// 3 or 32 bits of generation, merge delay 1 or 8) it makes streams of 20 to 60 random requests: adds that rest or
// trade, immediate-or-cancel adds, cancels, every kind of amend, prices outside the book, stale and made-up handles,
// sizes from 1 to 4095 (and far larger for immediate-or-cancel). Each stream runs against a fresh engine, built with
// its contracts on, and every fill, result and ticket is written down. A third of the streams are also run again as
// one process() block on a second engine, and the program stops if any fill or result differs from the call-by-call run.
//
// What it writes. One AnTT module per few streams (TraceNN.antt, see specs/Check.antt for the vocabulary) and a
// coverage file that counts which cases were hit. Checking the modules is the job of bazel (see run.sh).
//
// Three things a reader needs. (1) The C++ engine cannot list what rests in it, so the end of each stream is probed:
// the lots at all 32 price levels are read, then four immediate-or-cancel requests with the largest size sweep both
// sides of both instruments, so their fills show every resting order in queue order. (2) A fill carries only the low
// 32 bits of a handle (the ticket), so the program keeps a table from ticket to full handle and writes full handles.
// (3) The ticket written with a request is the one the engine handed out: the new handle of an add that rests, None
// when the engine refused a resting add for want of a ticket, and None for every request that needs no ticket (a
// cancel, an amend, an immediate-or-cancel add, an add outside the book). A resting add that traded away completely
// used no ticket either, but the specification only allows None for it when the table is full, so it is written with
// a never-used handle (2^50 and up, never a real handle).
//
// What the streams can and cannot show. With 1, 2 or 3 generation bits tickets retire, and once a few handles have been
// issued the specification's Allowed lets the table refuse almost any crossing add, so those configurations do not test
// that the engine takes a crossing add it should take. Only the three 32-bit configurations do (a refusal there has
// no retired ticket to blame), so they get three times as many streams as the others.
//
// Usage: engine_traces SPECS_DIR COVERAGE_FILE STREAMS_PER_CONFIG STREAMS_PER_FILE SEED_BASE
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <memory_resource>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/rt/engine.hpp"

namespace {

using u32 = std::uint32_t;
using u64 = std::uint64_t;
using lob::request;
using lob::request_type;

constexpr u32 levels_per_book = 8;
constexpr u32 instrument_count = 2;
constexpr u32 side_buy = 0;
constexpr u32 side_sell = 1;
constexpr u32 largest_resting_size = 4095;  // the specification's max_qty

// The small engine: few price levels and live orders, so that books fill up, tickets run out and retire. The node
// pool is larger than the live orders, so a node is always there when an order needs one.
template <u32 GenerationBits, u32 MaxLive, u32 MergeDelay>
struct small_policy : lob::rt16_default_policy {
  static constexpr u32 levels_per_book = ::levels_per_book;
  static constexpr u32 merge_delay = MergeDelay;
  static constexpr u32 generation_bits = GenerationBits;
  static constexpr std::size_t node_capacity = 64;
  static constexpr std::size_t max_live_orders = MaxLive;
};

[[noreturn]] void stop(const char* what, const char* condition) {
  std::fprintf(stderr, "GENERATOR FAILURE: %s (%s)\n", what, condition);
  std::exit(2);
}
#define REQUIRE(condition, what)       \
  do {                                 \
    if (!(condition)) stop(what, #condition); \
  } while (false)

// ---------------------------------------------------------------------------------------------------------------
// What was observed.

struct fill_record {
  u32 ticket, owner, qty, price, leaves;
  u64 handle;  // the full handle, looked up from the ticket
};

struct result_record {
  u64 resting;
  u32 filled, remaining;
  bool rejected, stale;
  bool operator==(const result_record&) const = default;
};

// One request and everything the engine answered.
struct traced_request {
  request sent{};
  bool offers_ticket = false;  // false: the ticket is None
  u64 ticket = 0;
  std::vector<fill_record> fills;
  result_record result{};
  std::vector<u64> level_totals;  // empty, or the lots at every price level right after this request
};

// Counts of the cases hit, in total and per configuration.
struct coverage {
  std::map<std::string, u64> counts;
};
coverage total_coverage;
std::map<std::string, coverage> coverage_by_config;

// The next handle that no engine hands out (a real handle is below 2^40).
u64 next_unused_handle = u64{1} << 50;

// ---------------------------------------------------------------------------------------------------------------
// What a stream is made of.

enum request_kind {
  add_rest_passive,    // a resting add that cannot trade (buys below the middle, sells above it)
  add_rest_crossing,   // a resting add at a price that trades with the best opposite order
  add_ioc,
  cancel_live,
  cancel_stale,
  amend_same,
  amend_shrink,
  amend_grow,
  amend_price,
  amend_price_crossing,
  amend_stale,
  add_bad_price,
  amend_bad_price,
  add_rest_anywhere,
  request_kind_count
};

// Percent-like weights of each kind, for five styles: fill the book, cross it, churn it, mix, and sweep it.
constexpr int kind_weights[5][request_kind_count] = {
    {45, 5, 4, 4, 2, 2, 3, 3, 4, 3, 2, 2, 1, 20},
    {10, 25, 15, 6, 2, 3, 4, 4, 6, 12, 3, 2, 2, 6},
    {40, 5, 5, 25, 4, 2, 2, 2, 3, 2, 3, 2, 1, 4},
    {20, 10, 10, 12, 4, 5, 5, 5, 6, 6, 3, 3, 2, 9},
    {20, 4, 45, 3, 1, 1, 1, 1, 2, 4, 1, 1, 1, 3}};
constexpr int style_count = 5;
constexpr const char* style_names[style_count] = {"fill", "cross", "churn", "mixed", "sweep"};
constexpr int sweep_style = 4;

// A resting order as the generator knows it (from the engine's own answers).
struct live_order {
  u64 handle;
  u32 instrument, side, price, qty, owner;
};

template <class Policy>
class stream_maker {
 public:
  using engine_type = lob::rt_engine<Policy>;
  using engine_side = typename engine_type::side;
  static constexpr u32 max_live = static_cast<u32>(Policy::max_live_orders);
  static constexpr u32 generation_bits = Policy::generation_bits;

  stream_maker(std::string config_name, u64 seed)
      : random_(seed),
        engine_(std::make_unique<engine_type>(instrument_count, *std::pmr::new_delete_resource())),
        config_name_(std::move(config_name)) {}

  u32 below(u32 limit) { return static_cast<u32>(random_() % limit); }

  void count(const std::string& key) {
    if (counting_paused_) return;
    ++total_coverage.counts[key];
    ++coverage_by_config[config_name_].counts[key];
  }

  // Makes the next request of a stream in the given style.
  request choose(int style, int position) {
    int weight_sum = 0;
    for (int weight : kind_weights[style]) weight_sum += weight;
    int pick = static_cast<int>(below(static_cast<u32>(weight_sum)));
    int kind = 0;
    for (; kind < request_kind_count; ++kind) {
      if (pick < kind_weights[style][kind]) break;
      pick -= kind_weights[style][kind];
    }
    // The sweep style first stacks resting sells in the first book, then crosses them.
    if (style == sweep_style && position < 3 + static_cast<int>(max_live)) kind = add_rest_passive;
    const bool needs_live_order = kind == cancel_live || (kind >= amend_same && kind <= amend_price_crossing) ||
                                  kind == amend_bad_price;
    if (needs_live_order && live_.empty()) kind = add_rest_passive;

    u32 instrument = below(instrument_count);
    u32 side = below(2);
    if (style == sweep_style) {
      instrument = 0;
      side = below(4) == 0 ? side_buy : side_sell;
    }
    switch (kind) {
      case add_rest_passive: return make_add(instrument, side, passive_price(side), resting_size(), false);
      case add_rest_crossing: return make_add(instrument, side, crossing_price(instrument, side), resting_size(), false);
      case add_ioc: {
        const u32 price = below(2) == 0 ? crossing_price(instrument, side) : below(levels_per_book);
        return make_add(instrument, side, price, immediate_size(), true);
      }
      case cancel_live: {
        const live_order& order = pick_live();
        request cancel{};
        cancel.type = static_cast<std::uint8_t>(request_type::cancel);
        cancel.handle = order.handle;
        cancel.instrument = order.instrument;
        cancel.side = static_cast<std::uint8_t>(order.side);
        cancel.price = order.price;
        return cancel;
      }
      case cancel_stale: return make_stale(false);
      case amend_same: {
        const live_order& order = pick_live();
        return make_amend(order, order.price, order.qty);
      }
      case amend_shrink: {
        const live_order& order = pick_live();
        return make_amend(order, order.price, order.qty > 1 ? 1 + below(order.qty - 1) : order.qty);
      }
      case amend_grow: {
        const live_order& order = pick_live();
        if (order.qty >= largest_resting_size) return make_amend(order, order.price, order.qty);
        const u32 room = largest_resting_size - order.qty;
        const u32 step = below(2) == 0 ? std::min<u32>(room, 8) : room;
        return make_amend(order, order.price, order.qty + 1 + below(step));
      }
      case amend_price: {
        const live_order& order = pick_live();
        const u32 size = below(3) == 0 ? order.qty : resting_size();
        return make_amend(order, below(levels_per_book), size);
      }
      case amend_price_crossing: {
        const live_order& order = pick_live();
        return make_amend(order, crossing_price(order.instrument, order.side), resting_size());
      }
      case amend_stale: return make_stale(true);
      case add_bad_price: {
        const bool immediate = below(2) == 1;
        return make_add(instrument, side, price_outside_book(), immediate ? immediate_size() : resting_size(), immediate);
      }
      case amend_bad_price: {
        const live_order& order = pick_live();
        return make_amend(order, price_outside_book(), resting_size());
      }
      default: return make_add(instrument, side, below(levels_per_book), resting_size(), false);
    }
  }

  // Sends one request to the engine by a direct call and records what came back.
  traced_request apply(const request& sent) {
    traced_request traced;
    traced.sent = sent;
    live_before_ = static_cast<u32>(live_.size());
    const auto note_fill = [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
      traced.fills.push_back(fill_record{ticket, owner, qty, price, leaves, 0});
    };
    switch (static_cast<request_type>(sent.type)) {
      case request_type::add:
        traced.result = to_record(engine_->add(sent.instrument, static_cast<engine_side>(sent.side), sent.price,
                                               sent.qty, sent.owner, note_fill,
                                               static_cast<lob::time_in_force>(sent.tif)));
        break;
      case request_type::cancel:
        traced.result = result_record{0, 0, 0, false, !engine_->cancel(lob::handle{sent.handle})};
        break;
      case request_type::amend:
        traced.result = to_record(engine_->amend(lob::handle{sent.handle}, sent.price, sent.qty, note_fill));
        break;
    }
    take_note(traced);
    return traced;
  }

  static result_record to_record(const lob::result& result) {
    return result_record{result.resting.value(), result.filled, result.remaining, result.rejected, result.stale};
  }

  // The lots at every price level, as the engine reports them, checked against what the generator believes.
  std::vector<u64> read_level_totals() {
    std::vector<u64> totals;
    for (u32 instrument = 0; instrument < instrument_count; ++instrument)
      for (u32 side = 0; side < 2; ++side)
        for (u32 price = 0; price < levels_per_book; ++price) {
          const u64 reported = engine_->level_total(instrument, static_cast<engine_side>(side), price);
          u64 believed = 0;
          for (const live_order& order : live_)
            if (order.instrument == instrument && order.side == side && order.price == price) believed += order.qty;
          REQUIRE(reported == believed, "level total differs from the generator's book");
          totals.push_back(reported);
        }
    return totals;
  }

  request make_add(u32 instrument, u32 side, u32 price, u32 qty, bool immediate) {
    request add{};
    add.type = static_cast<std::uint8_t>(request_type::add);
    add.instrument = instrument;
    add.side = static_cast<std::uint8_t>(side);
    add.price = price;
    add.qty = qty;
    add.tif = immediate ? 1 : 0;
    add.owner = next_owner_++;
    return add;
  }

  engine_type& engine() { return *engine_; }
  const std::vector<live_order>& live() const { return live_; }
  void pause_counting(bool paused) { counting_paused_ = paused; }

 private:
  const live_order& pick_live() { return live_[below(static_cast<u32>(live_.size()))]; }

  request make_amend(const live_order& order, u32 price, u32 qty) {
    request amend{};
    amend.type = static_cast<std::uint8_t>(request_type::amend);
    amend.handle = order.handle;
    amend.instrument = order.instrument;
    amend.side = static_cast<std::uint8_t>(order.side);
    amend.price = price;
    amend.qty = qty;
    return amend;
  }

  // A cancel or amend that names no live order: a dead handle, a live one with the wrong generation, a handle never
  // issued, 0, all ones, or random bits.
  request make_stale(bool is_amend) {
    request stale{};
    stale.type = static_cast<std::uint8_t>(is_amend ? request_type::amend : request_type::cancel);
    stale.instrument = below(instrument_count);
    stale.side = static_cast<std::uint8_t>(below(2));
    stale.price = below(levels_per_book);
    if (is_amend && below(3) == 0) stale.price = price_outside_book();  // shows that "stale" is decided before the price
    stale.qty = 1 + below(largest_resting_size);
    const u32 how_pick = below(8);
    const char* how = "random";
    if ((how_pick < 3 || live_.empty()) && !dead_.empty()) {
      stale.handle = dead_[below(static_cast<u32>(dead_.size()))];
      how = "dead";
    } else if (how_pick == 3 && !live_.empty()) {
      const u64 handle = pick_live().handle;
      const bool plus = below(2) == 0;
      stale.handle = plus ? handle + (u64{1} << 32) : handle - (u64{1} << 32);
      how = plus ? "generation_plus" : "generation_minus";
    } else if (how_pick == 4) {
      stale.handle = below(2) == 0 ? 0 : ~u64{0};
      how = stale.handle == 0 ? "zero" : "all_ones";
    } else if (how_pick == 5) {
      stale.handle = (u64{1 + below(5)} << 32) | (max_live + below(4));
      how = "ticket_never_issued";
    } else if (how_pick == 6) {
      stale.handle = below(max_live);
      how = "generation_zero";
    } else {
      stale.handle = random_();
    }
    count(std::string(is_amend ? "amend" : "cancel") + "_stale_handle_" + how);
    if (is_amend && stale.price >= levels_per_book) {
      count("amend_stale_with_price_outside_book");
      if (std::string(how) == "dead") count("amend_dead_handle_with_price_outside_book");
    }
    return stale;
  }

  u32 passive_price(u32 side) { return side == side_buy ? below(4) : 4 + below(4); }

  // A price at which an order on `side` trades with the best opposite order of the instrument (any price if none).
  u32 crossing_price(u32 instrument, u32 side) {
    int best = -1;
    for (const live_order& order : live_) {
      if (order.instrument != instrument || order.side == side) continue;
      const int price = static_cast<int>(order.price);
      if (best < 0) best = price;
      else best = side == side_buy ? std::min(best, price) : std::max(best, price);
    }
    if (best < 0) return below(levels_per_book);
    return side == side_buy ? static_cast<u32>(best) + below(levels_per_book - static_cast<u32>(best))
                            : below(static_cast<u32>(best) + 1);
  }

  bool crosses(u32 instrument, u32 side, u32 price) const {
    for (const live_order& order : live_)
      if (order.instrument == instrument && order.side != side &&
          (side == side_buy ? order.price <= price : order.price >= price))
        return true;
    return false;
  }

  u32 resting_size() {
    const u32 pick = below(100);
    if (pick < 40) return 1 + below(3);
    if (pick < 65) return 4 + below(37);
    if (pick < 80) return 41 + below(960);
    if (pick < 92) return 1001 + below(3094);
    return 4094 + below(2);  // 4094 or 4095
  }

  u32 immediate_size() {
    const u32 pick = below(100);
    if (pick < 50) return resting_size();
    if (pick < 68) return 4096 + below(2000);
    if (pick < 78) return 65534 + below(4);
    if (pick < 90) return 100000 + below(900000);
    if (pick < 95) return 0x80000000u;
    return 0xFFFFFFFFu - below(2);
  }

  u32 price_outside_book() {
    static constexpr u32 prices[] = {8, 9, 100, 0x7FFFFFFFu, 0xFFFFFFFFu};
    return prices[below(5)];
  }

  live_order* find_live(u64 handle) {
    for (live_order& order : live_)
      if (order.handle == handle) return &order;
    return nullptr;
  }

  void bury(u64 handle) {
    live_.erase(std::remove_if(live_.begin(), live_.end(), [&](const live_order& order) { return order.handle == handle; }),
                live_.end());
    ticket_to_handle_.erase(static_cast<u32>(handle));
    dead_.push_back(handle);
  }

  // Looks the fills' handles up, brings the generator's book up to date with the fills and the result, decides the
  // ticket to write, and counts the cases.
  void take_note(traced_request& traced) {
    const request& sent = traced.sent;
    for (fill_record& fill : traced.fills) {
      const auto found = ticket_to_handle_.find(fill.ticket);
      REQUIRE(found != ticket_to_handle_.end(), "a fill names a ticket that is not live");
      fill.handle = found->second;
      const live_order* order = find_live(fill.handle);
      REQUIRE(order && order->owner == fill.owner && order->price == fill.price, "a fill differs from the generator's book");
    }
    const auto type = static_cast<request_type>(sent.type);
    const bool rests = sent.tif == 0;
    const bool inside_book = sent.price < levels_per_book;
    const bool crossing = type == request_type::add && inside_book && crosses(sent.instrument, sent.side, sent.price);
    // The amended order, as it was before this request touched anything.
    const live_order* amended_now = type == request_type::amend ? find_live(sent.handle) : nullptr;
    const bool amended_exists = amended_now != nullptr;
    const live_order amended_before = amended_exists ? *amended_now : live_order{};

    for (const fill_record& fill : traced.fills) {
      if (fill.leaves == 0) bury(fill.handle);
      else find_live(fill.handle)->qty = fill.leaves;
    }
    const std::size_t fill_count = traced.fills.size();
    traced.offers_ticket = false;
    traced.ticket = 0;
    switch (type) {
      case request_type::add:
        note_add(traced, rests, inside_book, crossing);
        break;
      case request_type::cancel:
        if (traced.result.stale) {
          count("cancel_stale");
        } else {
          count("cancel_live");
          bury(sent.handle);
        }
        break;
      case request_type::amend:
        note_amend(traced, amended_exists, amended_before, inside_book);
        break;
    }
    if (fill_count >= 1) count("request_with_fills");
    if (fill_count >= 2) count("request_with_2_plus_fills");
    if (fill_count >= 3) count("request_with_3_plus_fills");
    if (fill_count >= 5) count("request_with_5_plus_fills");
    if (fill_count >= 8) count("request_with_8_plus_fills");
    if (live_before_ >= max_live) count("request_with_table_full");
    u64 lots = 0;
    for (const live_order& order : live_) lots += order.qty;
    REQUIRE(lots == engine_->resting_lots(), "the generator's lots differ from the engine's resting lots");
  }

  void note_add(traced_request& traced, bool rests, bool inside_book, bool crossing) {
    const request& sent = traced.sent;
    const result_record& result = traced.result;
    count(rests ? "add_rest" : "add_ioc");
    count("add_instrument_" + std::to_string(sent.instrument));
    count(sent.side == side_buy ? "add_side_buy" : "add_side_sell");
    if (!inside_book) {
      REQUIRE(result.rejected && result.filled == 0 && result.resting == 0, "an add outside the book must be refused");
      count(rests ? "add_bad_price_rest" : "add_bad_price_ioc");
      if (rests && live_before_ >= max_live) count("add_bad_price_rest_with_full_table");
      return;
    }
    if (rests) {
      const u32 qty = sent.qty;
      count(qty == 1 ? "rest_qty_1" : qty < 10 ? "rest_qty_2_9" : qty < 100 ? "rest_qty_10_99"
            : qty < 1000 ? "rest_qty_100_999" : qty < 4095 ? "rest_qty_1000_4094" : "rest_qty_4095");
    } else {
      count(sent.qty > largest_resting_size ? "ioc_qty_above_4095" : "ioc_qty_up_to_4095");
      if (sent.qty >= 65536) count("ioc_qty_above_65535");
      if (sent.qty >= 0x80000000u) count("ioc_qty_at_least_2^31");
      count(result.filled == 0 ? "ioc_nothing_filled" : result.remaining == 0 ? "ioc_filled_whole" : "ioc_filled_part");
    }
    if (result.rejected) {
      REQUIRE(rests && traced.fills.empty(), "a refusal inside the book is a resting add without fills");
      count("add_rest_refused_no_ticket");
      count(live_before_ >= max_live ? "refused_no_ticket_table_full" : "refused_no_ticket_tickets_retired");
      count(crossing ? "refused_no_ticket_order_crosses" : "refused_no_ticket_order_does_not_cross");
      return;  // no ticket: None
    }
    if (rests && live_before_ >= max_live) {
      count("add_rest_with_full_table");
      if (crossing) count("add_rest_accepted_with_full_table_because_it_trades");
    }
    if (result.resting != 0) {
      traced.offers_ticket = true;
      traced.ticket = result.resting;
      count(traced.fills.empty() ? "add_rest_rests_without_trading" : "add_rest_cross_then_rests");
      live_order order{result.resting, sent.instrument, sent.side, sent.price, result.remaining, sent.owner};
      REQUIRE(find_live(order.handle) == nullptr, "a handle was handed out twice");
      for (u64 dead_handle : dead_) REQUIRE(dead_handle != order.handle, "a dead handle came back");
      live_.push_back(order);
      ticket_to_handle_[static_cast<u32>(order.handle)] = order.handle;
    } else if (rests) {
      // Traded away completely: no ticket used, but only Some is allowed by the specification here.
      traced.offers_ticket = true;
      traced.ticket = ++next_unused_handle;
      count("add_rest_cross_filled_whole");
    }
  }

  void note_amend(traced_request& traced, bool exists, const live_order& before, bool inside_book) {
    const request& sent = traced.sent;
    const result_record& result = traced.result;
    if (result.stale) {
      count("amend_stale");
      REQUIRE(!exists, "a stale amend of a live order");
      return;
    }
    REQUIRE(exists, "an amend of an order the generator does not know was not stale");
    if (!inside_book) {
      REQUIRE(result.rejected && result.resting == sent.handle && traced.fills.empty(), "an amend outside the book must keep the order");
      count("amend_bad_price_order_kept");
      return;
    }
    REQUIRE(!result.rejected, "an amend refused for want of a node (cannot happen: live orders <= nodes)");
    count("amend_instrument_" + std::to_string(before.instrument));
    const bool same_price = sent.price == before.price;
    if (same_price && sent.qty == before.qty) {
      count("amend_same");
      REQUIRE(traced.fills.empty(), "an amend to the same price and size traded");
    } else if (same_price && sent.qty < before.qty) {
      count("amend_shrink_in_place");
      REQUIRE(traced.fills.empty(), "a shrinking amend traded");
    } else if (same_price) {
      count("amend_grow_requeued");
    } else {
      count("amend_price_change");
    }
    if (!same_price || sent.qty > before.qty) {
      if (!traced.fills.empty()) {
        count("amend_readd_trades");
        count(result.resting != 0 ? "amend_readd_trades_then_rests" : "amend_readd_trades_and_fills_whole");
        if (!same_price) count("amend_price_change_that_trades");
      } else {
        count("amend_readd_rests_without_trading");
      }
    }
    if (result.resting != 0) {
      REQUIRE(result.resting == sent.handle, "an amend changed the handle");
      live_order* order = find_live(sent.handle);
      order->price = sent.price;
      order->qty = result.remaining;
    } else {
      bury(sent.handle);
    }
  }

  std::mt19937_64 random_;
  std::unique_ptr<engine_type> engine_;
  std::vector<live_order> live_;
  std::vector<u64> dead_;
  std::unordered_map<u32, u64> ticket_to_handle_;
  u32 next_owner_ = 1;
  std::string config_name_;
  bool counting_paused_ = false;  // the probe at the end of a stream is not counted
  u32 live_before_ = 0;           // live orders just before the request being applied
};

// ---------------------------------------------------------------------------------------------------------------
// Text of the AnTT modules.

std::string side_text(u32 side) { return side == side_buy ? "Buy" : "Sell"; }
std::string ticket_text(bool offered, u64 handle) { return offered ? "(Some " + std::to_string(handle) + ")" : "None"; }

std::string request_text(const request& sent) {
  switch (static_cast<request_type>(sent.type)) {
    case request_type::add:
      return "Add " + std::to_string(sent.instrument) + " " + side_text(sent.side) + " " + std::to_string(sent.price) + " " +
             std::to_string(sent.qty) + " " + std::to_string(sent.owner) + (sent.tif == 0 ? " Rest" : " Ioc");
    case request_type::cancel: return "Cancel " + std::to_string(sent.handle);
    default: return "Amend " + std::to_string(sent.handle) + " " + std::to_string(sent.price) + " " + std::to_string(sent.qty);
  }
}

std::string traced_text(const traced_request& traced) {
  std::string text = "  ev (" + request_text(traced.sent) + ") " + ticket_text(traced.offers_ticket, traced.ticket) + " [";
  for (std::size_t index = 0; index < traced.fills.size(); ++index) {
    const fill_record& fill = traced.fills[index];
    text += (index ? ", " : " ") + std::string("fl ") + std::to_string(fill.handle) + " " + std::to_string(fill.owner) + " " +
            std::to_string(fill.qty) + " " + std::to_string(fill.price) + " " + std::to_string(fill.leaves);
  }
  text += traced.fills.empty() ? "] (" : " ] (";
  text += "rs " + ticket_text(traced.result.resting != 0, traced.result.resting) + " " + std::to_string(traced.result.filled) +
          " " + std::to_string(traced.result.remaining) + (traced.result.rejected ? " true" : " false") +
          (traced.result.stale ? " true" : " false") + ") [";
  if (traced.level_totals.empty()) return text + "]";
  text += " ";
  for (std::size_t index = 0; index < traced.level_totals.size(); ++index)
    text += (index ? ", " : "") + std::to_string(traced.level_totals[index]);
  return text + " ]";
}

// Writes the streams into modules of a few streams each.
class module_writer {
 public:
  module_writer(std::string directory, int streams_per_file) : directory_(std::move(directory)), streams_per_file_(streams_per_file) {}

  void write_stream(int index, const std::string& header, u32 generation_bits, u32 max_live, const std::vector<traced_request>& stream) {
    if (file_ == nullptr || streams_in_file_ % streams_per_file_ == 0) open_next_file();
    ++streams_in_file_;
    requests_written_ += stream.size();
    std::fprintf(file_, "-- stream %d: %s\nabbrev pub t%d : List Expect\nt%d = [\n", index, header.c_str(), index, index);
    for (std::size_t position = 0; position < stream.size(); ++position)
      std::fprintf(file_, "%s%s\n", traced_text(stream[position]).c_str(), position + 1 < stream.size() ? "," : " ]");
    std::fprintf(file_,
                 "\n-- The specification answers every request as the C++ engine did.\n"
                 "pub t%d_agrees : agrees (small %u %u) empty_state t%d ≡ true\n"
                 "unfolding step trade best remove resize find_order\nt%d_agrees = refl\n\n"
                 "-- Every request is valid and every ticket is one the specification allows.\n"
                 "pub t%d_legal : Legal (small %u %u) empty_state (events_of t%d)\n"
                 "unfolding member step trade best remove resize find_order\n"
                 "t%d_legal = legal_sound (small %u %u) empty_state t%d refl\n\n",
                 index, generation_bits, max_live, index, index, index, generation_bits, max_live, index, index,
                 generation_bits, max_live, index);
  }

  // The list of modules, for the generated crate's specs/Lib.antt.
  void finish() {
    if (file_) std::fclose(file_);
    FILE* library = std::fopen((directory_ + "/Lib.antt").c_str(), "w");
    REQUIRE(library, "cannot write Lib.antt");
    for (const std::string& module_name : modules_) std::fprintf(library, "pub mod %s\n", module_name.c_str());
    std::fclose(library);
  }

  u64 requests_written() const { return requests_written_; }
  std::size_t module_count() const { return modules_.size(); }

 private:
  void open_next_file() {
    if (file_) std::fclose(file_);
    char name[32];
    std::snprintf(name, sizeof name, "Trace%02zu", modules_.size());
    modules_.push_back(name);
    file_ = std::fopen((directory_ + "/" + name + ".antt").c_str(), "w");
    REQUIRE(file_, "cannot open an output file");
    std::fputs(
        "-- Generated by traces/engine_traces.cpp from random streams of the C++ rt_engine. Do not edit.\n"
        "-- Each stream: the requests, the ticket the engine handed out, its fills and results, and (after the last\n"
        "-- random request) the lots at all 32 levels, then four sweeping requests that show every resting order.\n"
        "-- The two theorems per stream are checked by computation; see traces/specs/Check.antt.\n\n"
        "from Prim.Native.Nat use suc, zero\n"
        "from RattleGenerated.Prelude use\n"
        "    Bool, List, None, Option, Some, [], cond, eqb, false, inl, inr, leb, length, ltb, max, min, not, refl, true, ℕ, ⊤,\n"
        "    ◌&&◌, ◌*◌, ◌++◌, ◌+◌, ◌-◌, ◌/◌, ◌<◌, ◌^◌, ◌||◌, ◌∷◌, ◌≡◌, ◌≢◌, ◌≤◌, ◌⊎◌\n"
        "from Rattle.book.specs.Matching use best, remove, resize, trade\n"
        "from Rattle.book.specs.Rules use Legal, member\n"
        "from Rattle.book.specs.Step use find_order, step\n"
        "from Rattle.book.specs.Types use Add, Amend, Buy, Cancel, Ioc, Rest, Sell, empty_state\n"
        "from Rattle.traces.specs.Check use Expect, agrees, ev, events_of, fl, legal_sound, rs, small\n\n",
        file_);
  }

  std::string directory_;
  int streams_per_file_;
  int streams_in_file_ = 0;
  FILE* file_ = nullptr;
  std::vector<std::string> modules_;
  u64 requests_written_ = 0;
};

// Makes `stream_count` streams for one engine configuration.
template <class Policy>
void make_streams(module_writer& writer, int& next_stream_index, const std::string& config_name, int stream_count,
                  u64 base_seed, int shortest, int longest) {
  constexpr u32 max_live = static_cast<u32>(Policy::max_live_orders);
  constexpr u32 generation_bits = Policy::generation_bits;
  constexpr int probe_requests = 2 * instrument_count;
  for (int stream_number = 0; stream_number < stream_count; ++stream_number) {
    const u64 seed = base_seed + static_cast<u64>(stream_number);
    const int style = stream_number % style_count;
    const bool through_process = stream_number % 3 == 2;
    stream_maker<Policy> maker(config_name, seed * 0x9E3779B97F4A7C15ull + 12345);
    const int length = shortest + static_cast<int>(maker.below(static_cast<u32>(longest - shortest + 1)));
    std::vector<traced_request> stream;
    maker.count(through_process ? "stream_replayed_through_process" : "stream_direct_calls");
    maker.count(std::string("stream_style_") + style_names[style]);
    maker.count("streams");
    for (int position = 0; position < length; ++position) {
      stream.push_back(maker.apply(maker.choose(style, position)));
      maker.count("requests");
    }
    stream.back().level_totals = maker.read_level_totals();
    // The probe: for each instrument an immediate-or-cancel buy at the top price and sell at the bottom price, of the
    // largest size. Their fills come out in queue order and show every resting order.
    for (u32 instrument = 0; instrument < instrument_count; ++instrument)
      for (u32 side = 0; side < 2; ++side) {
        request probe = maker.make_add(instrument, side, side == side_buy ? levels_per_book - 1 : 0, 0xFFFFFFFFu, true);
        probe.owner = 0;
        maker.pause_counting(true);
        stream.push_back(maker.apply(probe));
        maker.pause_counting(false);
        maker.count("probe_requests");
      }
    REQUIRE(maker.live().empty() && maker.engine().resting_lots() == 0, "the probe left orders behind");
    if (through_process) {
      // The same requests as one process() block on a fresh engine: every fill and result must be identical.
      stream_maker<Policy> twin(config_name, 0);
      std::vector<request> block;
      for (const traced_request& traced : stream) block.push_back(traced.sent);
      std::vector<std::vector<std::array<u32, 5>>> fills_by_request(block.size());
      std::vector<result_record> results(block.size());
      std::size_t current = 0;
      twin.engine().process(
          block,
          [&](u32 ticket, u32 owner, u32 qty, u32 price, u32 leaves) {
            fills_by_request[current].push_back({ticket, owner, qty, price, leaves});
          },
          [&](std::size_t request_index, const lob::result& result) {
            results[request_index] = stream_maker<Policy>::to_record(result);
            current = request_index + 1;
          });
      for (std::size_t request_index = 0; request_index < stream.size(); ++request_index) {
        REQUIRE(results[request_index] == stream[request_index].result, "process() gave another result than the direct call");
        REQUIRE(fills_by_request[request_index].size() == stream[request_index].fills.size(), "process() gave other fills");
        for (std::size_t fill_index = 0; fill_index < fills_by_request[request_index].size(); ++fill_index) {
          const fill_record& fill = stream[request_index].fills[fill_index];
          REQUIRE((fills_by_request[request_index][fill_index] == std::array<u32, 5>{fill.ticket, fill.owner, fill.qty, fill.price, fill.leaves}),
                  "process() gave another fill");
        }
      }
      REQUIRE(twin.engine().resting_lots() == 0, "the process() twin is not empty after the probe");
    }
    char header[256];
    std::snprintf(header, sizeof header,
                  "generation bits %u, max live %u, merge delay %u, seed %llu, style %s, %s, %zu requests + %d probe",
                  generation_bits, max_live, Policy::merge_delay, static_cast<unsigned long long>(seed), style_names[style],
                  through_process ? "run through process()" : "direct calls", stream.size() - probe_requests, probe_requests);
    writer.write_stream(next_stream_index++, header, generation_bits, max_live, stream);
  }
}

// A whole number of at least `least`, written in digits only; anything else stops the program.
u64 whole_number(const char* text, u64 least, const char* name) {
  const std::string digits = text;
  const bool all_digits = !digits.empty() && digits.size() < 15 && digits.find_first_not_of("0123456789") == std::string::npos;
  if (!all_digits || std::strtoull(text, nullptr, 10) < least) {
    std::fprintf(stderr, "%s must be a whole number of at least %llu, not '%s'\n", name, static_cast<unsigned long long>(least), text);
    std::exit(1);
  }
  return std::strtoull(text, nullptr, 10);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 6) {
    std::fprintf(stderr, "usage: engine_traces SPECS_DIR COVERAGE_FILE STREAMS_PER_CONFIG STREAMS_PER_FILE SEED_BASE\n");
    return 1;
  }
  const std::string specs_directory = argv[1];
  const u64 streams_per_config_value = whole_number(argv[3], 1, "STREAMS_PER_CONFIG");
  const u64 streams_per_file_value = whole_number(argv[4], 1, "STREAMS_PER_FILE");
  const u64 seed_base = whole_number(argv[5], 0, "SEED_BASE");
  const int streams_per_config = static_cast<int>(streams_per_config_value);
  const int streams_per_config_32 = 3 * streams_per_config;  // the 32-bit configurations test what the others cannot
  module_writer writer(specs_directory, static_cast<int>(streams_per_file_value));
  int stream_index = 0;
  // small_policy<generation bits, max live orders, merge delay>
  make_streams<small_policy<32, 4, 8>>(writer, stream_index, "g32_L4_md8", streams_per_config_32, seed_base + 0, 20, 40);
  make_streams<small_policy<32, 8, 1>>(writer, stream_index, "g32_L8_md1", streams_per_config_32, seed_base + 100000, 20, 40);
  make_streams<small_policy<32, 8, 8>>(writer, stream_index, "g32_L8_md8", streams_per_config_32, seed_base + 200000, 20, 40);
  make_streams<small_policy<1, 4, 8>>(writer, stream_index, "g1_L4_md8", streams_per_config, seed_base + 300000, 20, 40);
  make_streams<small_policy<1, 8, 1>>(writer, stream_index, "g1_L8_md1", streams_per_config, seed_base + 400000, 20, 40);
  make_streams<small_policy<2, 4, 8>>(writer, stream_index, "g2_L4_md8", streams_per_config, seed_base + 500000, 20, 40);
  make_streams<small_policy<2, 8, 8>>(writer, stream_index, "g2_L8_md8", streams_per_config, seed_base + 600000, 20, 40);
  make_streams<small_policy<2, 2, 1>>(writer, stream_index, "g2_L2_md1", streams_per_config, seed_base + 700000, 20, 40);
  make_streams<small_policy<3, 4, 8>>(writer, stream_index, "g3_L4_md8", streams_per_config, seed_base + 800000, 40, 60);
  make_streams<small_policy<3, 8, 8>>(writer, stream_index, "g3_L8_md8", streams_per_config, seed_base + 900000, 40, 60);
  make_streams<small_policy<3, 2, 8>>(writer, stream_index, "g3_L2_md8", streams_per_config, seed_base + 1000000, 20, 40);
  writer.finish();

  FILE* coverage_file = std::fopen(argv[2], "w");
  REQUIRE(coverage_file, "cannot write the coverage file");
  std::fprintf(coverage_file, "streams %d, requests (with the probe) %llu, modules %zu\n\n== all configurations ==\n", stream_index,
               static_cast<unsigned long long>(writer.requests_written()), writer.module_count());
  for (const auto& [key, value] : total_coverage.counts)
    std::fprintf(coverage_file, "%-52s %llu\n", key.c_str(), static_cast<unsigned long long>(value));
  for (const auto& [config_name, config_coverage] : coverage_by_config) {
    std::fprintf(coverage_file, "\n== %s ==\n", config_name.c_str());
    for (const auto& [key, value] : config_coverage.counts)
      std::fprintf(coverage_file, "%-52s %llu\n", key.c_str(), static_cast<unsigned long long>(value));
  }
  std::fclose(coverage_file);
  // Every named case must have been hit. A small run (under 25 streams per configuration) only reports what it missed.
  static const char* const named_cases[] = {
      "add_rest", "add_ioc", "add_rest_rests_without_trading", "add_rest_cross_then_rests", "add_rest_cross_filled_whole",
      "add_rest_accepted_with_full_table_because_it_trades", "add_rest_refused_no_ticket", "refused_no_ticket_table_full",
      "refused_no_ticket_tickets_retired", "refused_no_ticket_order_crosses", "refused_no_ticket_order_does_not_cross",
      "add_bad_price_rest", "add_bad_price_ioc", "add_bad_price_rest_with_full_table", "ioc_nothing_filled", "ioc_filled_part",
      "ioc_filled_whole", "ioc_qty_above_4095", "ioc_qty_above_65535", "ioc_qty_at_least_2^31", "rest_qty_1", "rest_qty_2_9",
      "rest_qty_10_99", "rest_qty_100_999", "rest_qty_1000_4094", "rest_qty_4095", "cancel_live", "cancel_stale",
      "cancel_stale_handle_dead", "cancel_stale_handle_generation_plus", "cancel_stale_handle_generation_minus",
      "cancel_stale_handle_zero", "cancel_stale_handle_all_ones", "cancel_stale_handle_ticket_never_issued",
      "cancel_stale_handle_generation_zero", "cancel_stale_handle_random", "amend_stale", "amend_stale_handle_dead",
      "amend_stale_handle_generation_plus", "amend_stale_handle_generation_minus", "amend_stale_handle_zero",
      "amend_stale_handle_all_ones", "amend_stale_handle_ticket_never_issued", "amend_stale_handle_generation_zero",
      "amend_stale_handle_random", "amend_stale_with_price_outside_book", "amend_dead_handle_with_price_outside_book",
      "amend_same", "amend_shrink_in_place", "amend_grow_requeued", "amend_price_change", "amend_price_change_that_trades",
      "amend_readd_trades_then_rests", "amend_readd_trades_and_fills_whole", "amend_readd_rests_without_trading",
      "amend_bad_price_order_kept", "request_with_2_plus_fills", "request_with_3_plus_fills", "request_with_5_plus_fills",
      "request_with_8_plus_fills", "request_with_table_full", "stream_direct_calls", "stream_replayed_through_process",
      "stream_style_fill", "stream_style_cross", "stream_style_churn", "stream_style_mixed", "stream_style_sweep"};
  std::vector<std::string> missed;
  for (const char* name : named_cases)
    if (total_coverage.counts.find(name) == total_coverage.counts.end()) missed.push_back(name);
  for (const std::string& name : missed) std::fprintf(stderr, "case never hit: %s\n", name.c_str());
  if (!missed.empty() && streams_per_config >= 25) {
    std::fprintf(stderr, "GENERATOR FAILURE: %zu named cases were never hit\n", missed.size());
    return 3;
  }
  std::printf("wrote %d streams, %llu requests, %zu modules to %s\n", stream_index,
              static_cast<unsigned long long>(writer.requests_written()), writer.module_count(), specs_directory.c_str());
  return 0;
}
