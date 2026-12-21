#!/usr/bin/env python3
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
"""Turn one day of Databento GLBX.MDP3 `mbo` data (one instrument, e.g. ES) into
a replay file of engine requests plus the fills the venue reported.

    .venv/bin/python scripts/es_to_requests.py DBN_FILE OUT_PREFIX [--levels 4096]

Writes OUT_PREFIX.req, OUT_PREFIX.fills and OUT_PREFIX.meta.json. They are read
by bench/replay_bench.cpp. Keep them out of the repo (they are hundreds of MB).

What the venue sends, and what we turn it into
----------------------------------------------
The feed is order by order: A (a new resting order), C (cancel), M (modify),
T (a trade, with the aggressor's order id) and F (one per resting order that
the trade hit, straight after its T). A fully filled resting order also gets a
C afterwards that is only bookkeeping.

  A  -> one `add` request, rest.
  C  -> one `cancel`, unless the order is already fully filled (then skipped).
  M  -> one `amend` with the new price and size. CME keeps the queue place when
        the size goes down at the same price and loses it otherwise; so do
        both engines' amend(), so the meanings agree.
  T+F -> ONE `add` for the aggressor. A trade run T,F,F,T,F... by the same
        order id is one aggressor sweeping several prices. If the same order id
        shows up as an A just after (the remainder that rests), that A is
        folded in: the add is a rest add of (filled + remainder) at the A's
        price. Otherwise it is an immediate-or-cancel add of the filled
        quantity at the worst trade price (a marketable limit). The filled
        quantity is the sum of the F sizes, so what the engine is asked to
        trade is exactly what the venue's fills show.
  T with side N (implied: liquidity from spreads) -> skipped. Its F records
        still happened, so each hit resting order is reduced by an `amend`
        (same price, smaller size: keeps its place) or, if it reaches 0, a
        `cancel`. That keeps the book aligned with the venue's.

Rules that came from checking the output against the venue's own fills (each
one removed a few percent of false mismatches; all are counted in meta.json):

  Same-instant cancels. A real cancel (the order still had size left) stamped
        with the same ts_event as a trade or crossing add just before it is
        written BEFORE that trade or add. Example: a sell order whose owner
        also sends the aggressing buy is cancelled by the venue (self-match
        prevention) in the same instant, but the feed prints the C after the
        trade; replayed in feed order the engine would trade with it. A cancel
        of an order that only came into being inside that instant is written
        after it instead.
  Iceberg reload. An M on an order that its fills already used up is the next
        slice of a reserve (iceberg) order. A new slice joins the back of the
        queue, so it is written as a new rest add, not an amend.
  Hidden quantity. An F bigger than the size we hold for the order means hidden
        reserve traded too. The engine has no hidden size, so only the shown
        part is replayed (the aggressor is sized to match) and the rest is
        counted as `hidden_lots_not_replayed`.
  Aggressor that was already resting. Sometimes the T's order id is an order we
        hold (a modify that crossed the book; its own F record is among the
        fills). The old entry is cancelled, the sweep is replayed as a new
        aggressor add, and any size left over rests at the worst trade price.
  Echo amends. Right after filling part of an order the venue sends an M that
        restates its price and the size left. Same instant, same price, same
        size as we hold: nothing changed, so it is dropped
        (`modifies_echo_dropped`). A modify that really changes something is
        kept.

Worked example. Venue: T(sell aggressor, id 9, price 100, size 3) with F(id 5,
1), F(id 6, 1), F(id 7, 1), then later A(id 9, price 100, size 2). Output: one
add, sell, price 100, qty 5, rest, owner = replay index of id 9; and in the
fills file: that request -> (index of 5, 1), (index of 6, 1), (index of 7, 1).
The engine must report those fills, in that order, and rest 2.

Ladder. Prices become ticks relative to a base (meta.json `base_ticks`) so every
price used is in [0, levels). The band is centred on the day's traded range;
orders outside it are dropped and counted (their later C/M/F are skipped).

Files
-----
.req    32-byte header: char magic[8]="ESREQ001", u64 count, u64 record_size
        (=40), u64 reserved. Then `count` records of 40 bytes, little endian:
          bytes 0..31  a lob::request exactly (handle u64, owner u32,
                       reserved0 u32, instrument u32, price u32, qty u32,
                       type u8, side u8, tif u8, flags u8)
          bytes 32..39 u64 ts_event (venue time, ns since the Unix epoch)
        Add: owner = replay index of the order (the engine reports it in
        fills), handle = 0. Cancel: handle = replay index of the order, side =
        its side (a look-ahead hint). Amend: handle = replay index, price and
        qty new. type 0 add, 1 cancel, 2 amend; side 0 buy, 1 sell; tif 0 rest,
        1 immediate-or-cancel. instrument is always 0.
.fills  16-byte header: char magic[8]="ESFIL001", u64 aggressor_count. Then a
        flat stream of u32 words: per aggressor [request_position, pair_count,
        flags, (resting_replay_index, qty) x pair_count]. flags bit 0: tainted,
        i.e. some fill hit an order we do not hold (dropped by the ladder or
        unknown), so the engine cannot reproduce it and the check skips it.
        Requests with no entry here are expected to trade nothing.
.meta.json  counts and the book at the end of the day (`end_levels`).
.ids    only with --ids: one u64 per replay index, the venue's order id for it.
        A debugging aid (look an order up in the raw feed); the harness does not
        read it.
"""
import argparse
import json
import sys
import time
from array import array

import numpy as np

TICK_UNITS = 250_000_000  # 0.25 points in 1e-9 units
ACTION_ADD, ACTION_CANCEL, ACTION_MODIFY, ACTION_TRADE, ACTION_FILL, ACTION_CLEAR = 65, 67, 77, 84, 70, 82
SIDE_BID, SIDE_ASK, SIDE_NONE = 66, 65, 78  # 'B', 'A', 'N'
SNAPSHOT_FLAG = 32
CHUNK = 1_000_000
TYPE_ADD, TYPE_CANCEL, TYPE_AMEND = 0, 1, 2
SIDE_BUY, SIDE_SELL = 0, 1  # the engine's side codes
TIF_REST, TIF_IOC = 0, 1  # time in force: rest the remainder, or immediate-or-cancel
NS_PER_DAY = 86_400_000_000_000

# One live order, as a list (a class would slow the per-record loop), indexed by:
# its replay index (DROPPED if the ladder dropped it), side code, price index,
# size still unfilled, and the timestamp of its latest fill.
ORDER_INDEX, ORDER_SIDE, ORDER_PRICE, ORDER_REMAINING, ORDER_LAST_FILL = range(5)
DROPPED = -1

# The .req and .fills file layout (the header; the records follow it).
REQUEST_MAGIC = b"ESREQ001"
FILLS_MAGIC = b"ESFIL001"
FILL_FLAG_TAINTED = 1  # in an aggressor's fills entry: some fill hit an order we do not hold

record_dtype = np.dtype(
    [
        ("handle", "<u8"),
        ("owner", "<u4"),
        ("reserved0", "<u4"),
        ("instrument", "<u4"),
        ("price", "<u4"),
        ("qty", "<u4"),
        ("type", "u1"),
        ("side", "u1"),
        ("tif", "u1"),
        ("flags", "u1"),
        ("ts_event", "<u8"),
    ]
)
assert record_dtype.itemsize == 40


def is_dropped(state):
    """Whether the live venue order has no replay index because it was outside the ladder."""
    return state[ORDER_INDEX] == DROPPED


def is_used_up(state):
    """Whether the order has no remaining lots."""
    return state[ORDER_REMAINING] == 0


def engine_side(side_byte):
    """Translate a Databento side byte on a sided record into the engine's side code."""
    return SIDE_BUY if side_byte == SIDE_BID else SIDE_SELL


def append_fills_entry(fill_words, slot, fills, tainted):
    """The only code that knows one aggressor's entry in the .fills file: its request
    slot, the number of fills, the flags, then (resting index, size) per fill."""
    fill_words.append(slot)
    fill_words.append(len(fills))
    fill_words.append(FILL_FLAG_TAINTED if tainted else 0)
    for resting_index, qty in fills:
        fill_words.append(resting_index)
        fill_words.append(qty)


def write_request_file(path, table):
    """Write the .req header and the encoded request table."""
    with open(path, "wb") as stream:
        stream.write(REQUEST_MAGIC + np.array([len(table), record_dtype.itemsize, 0], dtype="<u8").tobytes())
        table.tofile(stream)


def write_fills_file(path, aggressor_count, fill_words):
    """Write the .fills header and the packed aggressor entries."""
    with open(path, "wb") as stream:
        stream.write(FILLS_MAGIC + np.array([aggressor_count], dtype="<u8").tobytes())
        np.frombuffer(fill_words, dtype=np.uint32).tofile(stream)


def find_remainders(actions, order_ids, count):
    """For every record index of a T, the index of the first later A with the
    same order id (the remainder of an aggressor that rests), else -1.
    Example: T(id 9) at record 100, A(id 9) at record 103 -> entry[100] = 103."""
    add_positions = np.nonzero(actions == ACTION_ADD)[0]
    trade_positions = np.nonzero(actions == ACTION_TRADE)[0]
    # Replace each order id by its rank among all ids, so the key below fits
    # in 64 bits whatever the ids' spread: key = rank * 2^26 + record index.
    shift = 26
    assert count < (1 << shift), "record count too wide for the packed key"
    shift_np = np.uint64(shift)
    ranks_all = np.unique(order_ids[np.concatenate([add_positions, trade_positions])], return_inverse=True)[1].astype(np.uint64)
    add_ranks = ranks_all[: len(add_positions)]
    trade_ranks = ranks_all[len(add_positions):]
    add_keys = (add_ranks << shift_np) | add_positions.astype(np.uint64)
    order = np.argsort(add_keys)
    add_keys = add_keys[order]
    sorted_positions = add_positions[order]
    trade_keys = (trade_ranks << shift_np) | trade_positions.astype(np.uint64)
    found = np.searchsorted(add_keys, trade_keys)
    found_clipped = np.minimum(found, len(add_keys) - 1)
    same_order = (add_keys[found_clipped] >> shift_np) == (trade_keys >> shift_np)
    same_order &= found < len(add_keys)
    remainder_of = np.full(count, -1, dtype=np.int64)
    remainder_of[trade_positions[same_order]] = sorted_positions[found_clipped[same_order]]
    return remainder_of


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dbn_file")
    parser.add_argument("out_prefix")
    parser.add_argument("--levels", type=int, default=4096, help="price levels per book (default 4096)")
    parser.add_argument("--ids", action="store_true", help="also write OUT_PREFIX.ids: the venue order id of each replay index (u64), for debugging")
    parser.add_argument("--limit", type=int, default=0, help="only convert the first N records (testing)")
    args = parser.parse_args()
    started = time.time()

    import databento

    store = databento.DBNStore.from_file(args.dbn_file)
    records = store.to_ndarray()
    if args.limit:
        records = records[: args.limit]
    count = len(records)
    print(f"read {count} records in {time.time() - started:.1f}s", flush=True)

    actions = records["action"].view(np.uint8)
    sides = records["side"].view(np.uint8)
    order_ids = records["order_id"]
    prices = records["price"]
    sizes = records["size"]
    timestamps = records["ts_event"]
    flags = records["flags"]
    midnight_ns = int(records["ts_recv"][0]) // NS_PER_DAY * NS_PER_DAY

    # The ladder band: centred on the day's traded range, in ticks.
    trade_mask = (actions == ACTION_TRADE) & (sides != SIDE_NONE)
    traded_ticks = prices[trade_mask] // TICK_UNITS
    assert (prices[trade_mask] % TICK_UNITS == 0).all(), "trade price off the tick grid"
    centre = (int(traded_ticks.min()) + int(traded_ticks.max())) // 2
    levels = args.levels
    base_ticks = max(0, centre - levels // 2)
    print(f"traded range {traded_ticks.min()}..{traded_ticks.max()} ticks, base {base_ticks}", flush=True)

    remainder_of = find_remainders(actions, order_ids, count)
    folded = np.zeros(count, dtype=bool)  # A records absorbed into an aggressor
    print(f"remainder lookup done at {time.time() - started:.1f}s", flush=True)

    # Output columns, one entry per emitted request.
    out_type = array("B")
    out_side = array("B")
    out_tif = array("B")
    out_price = array("I")
    out_qty = array("I")
    out_ref = array("I")  # add: its own replay index; cancel/amend: the target's
    out_ts = array("Q")
    out_from_snapshot = array("B")
    fill_words = array("I")
    aggressor_entries = [0]  # number of aggressors with a fills entry
    index_order_id = array("Q")  # replay index -> venue order id (written with --ids)

    counters = {
        "records": count,
        "records_clear": 0,
        "snapshot_adds": 0,
        "adds": 0,
        "adds_dropped_by_ladder": 0,
        "cancels": 0,
        "cancels_skipped_bookkeeping": 0,
        "cancels_hoisted_before_aggressor": 0,
        "cancels_unknown_order": 0,
        "cancels_of_dropped_order": 0,
        "modifies": 0,
        "modifies_echo_dropped": 0,
        "modifies_unchanged_kept": 0,  # same price and size as held, but not at a fill's instant: kept
        "modifies_unknown_order": 0,
        "modifies_of_dropped_order": 0,
        "modifies_moved_out_of_band": 0,
        "modifies_moved_into_band": 0,
        "modifies_of_fully_filled_order": 0,
        "aggressors": 0,
        "aggressors_resting_remainder": 0,
        "aggressors_with_no_fills_skipped": 0,
        "aggressors_tainted": 0,
        "aggressors_order_already_live": 0,
        "aggressors_already_live_with_remainder": 0,
        "aggressor_self_fill_records": 0,
        "aggressors_remainder_off_band": 0,
        "aggressor_trade_size_exceeds_fills": 0,
        "aggressor_trade_size_below_fills": 0,
        "aggressor_limit_worse_than_worst_trade": 0,
        "fills_expected": 0,
        "fills_on_unknown_order": 0,
        "fills_on_dropped_order": 0,
        "fills_exceed_remaining": 0,
        "hidden_lots_not_replayed": 0,
        "implied_trades_skipped": 0,
        "implied_fill_records": 0,
        "implied_resting_orders_reduced": 0,
        "implied_resting_orders_removed": 0,
        "implied_fills_unknown_or_dropped": 0,
        "orphan_fill_records": 0,
        "price_not_on_tick_grid": 0,
    }

    # Live state per venue order id (a list indexed by the ORDER_* constants). A fully filled order
    # stays here with remaining 0 until its bookkeeping cancel arrives.
    orders = {}
    state_next = {"index": 0, "live": 0, "max_live": 0}
    group = None  # the open aggressor or implied trade being collected from T/F records

    def ladder_price(price_units):
        """Convert feed price units to an index relative to the ladder's base."""
        return price_units // TICK_UNITS - base_ticks

    def in_band(price_index):
        """Whether the price index fits on the replay ladder."""
        return 0 <= price_index < levels

    def new_replay_index(order_id):
        """Reserve a replay index and record its venue order id."""
        index = state_next["index"]
        index_order_id.append(order_id)
        state_next["index"] += 1
        return index

    def emit(request_type, side, tif, price, qty, ref, timestamp, snapshot):
        out_type.append(request_type)
        out_side.append(side)
        out_tif.append(tif)
        out_price.append(price)
        out_qty.append(qty)
        out_ref.append(ref)
        out_ts.append(timestamp)
        out_from_snapshot.append(snapshot)

    def emit_cancel(side, index, timestamp, snapshot):
        """Emit a cancel for an order's replay index."""
        emit(TYPE_CANCEL, side, TIF_REST, 0, 0, index, timestamp, snapshot)

    def live_up():
        state_next["live"] += 1
        if state_next["live"] > state_next["max_live"]:
            state_next["max_live"] = state_next["live"]

    # Aggressors (and adds) that share one venue timestamp wait here until that
    # instant is over, so that cancels stamped with the same instant can be
    # written ahead of them (the "same-instant cancels" rule in the docstring).
    block = None

    def park(entry):
        nonlocal block
        if block is None:
            block = {"timestamp": entry["timestamp"], "groups": [], "hoisted": [], "after": [], "first_index": None}
        block["groups"].append(entry)
        if entry.get("add") is not None and block["first_index"] is None:
            block["first_index"] = entry["add"][4]

    def finish_group():
        """The T/F records of one aggressor have ended: work out its add and its
        expected fills, and park it in `block` (flush_block writes it)."""
        nonlocal group, block
        current = group
        group = None
        if current is None or current["implied"]:
            return
        fills = current["fills"]
        filled = sum(qty for resting_index, qty in fills)
        remainder_record = current["remainder_record"]
        side_code = current["side_code"]
        if filled == 0 and remainder_record < 0:
            counters["aggressors_with_no_fills_skipped"] += 1
            if current["prior_cancel"] is not None:
                park({"add": None, **current})
            return
        remainder_size = 0
        resting = False
        limit_price = current["worst_price"]
        if remainder_record >= 0:
            remainder_size = int(sizes[remainder_record])
            remainder_ticks = ladder_price(int(prices[remainder_record]))
            if in_band(remainder_ticks) and remainder_size > 0:
                resting = True
                limit_price = remainder_ticks
                folded[remainder_record] = True
            else:
                counters["aggressors_remainder_off_band"] += 1
        worst = current["worst_price"]
        prior_remaining = current["prior_remaining"]
        if not resting and prior_remaining > filled:
            # An order that was already resting and then traded as the
            # aggressor (see the T handler) and still has size left: the rest
            # of it stays in the book, at the worst trade price.
            resting = True
            limit_price = worst
            remainder_size = prior_remaining - filled
            counters["aggressors_already_live_with_remainder"] += 1
        if resting:
            tif = TIF_REST
            quantity = filled + remainder_size
            counters["aggressors_resting_remainder"] += 1
            if (side_code == SIDE_BUY and limit_price < worst) or (side_code == SIDE_SELL and limit_price > worst):
                counters["aggressor_limit_worse_than_worst_trade"] += 1
        else:
            tif = TIF_IOC
            quantity = filled
        if current["trade_size"] > filled:
            counters["aggressor_trade_size_exceeds_fills"] += 1
        elif current["trade_size"] < filled:
            counters["aggressor_trade_size_below_fills"] += 1
        index = new_replay_index(current["order_id"])
        if resting:
            orders[current["order_id"]] = [index, side_code, limit_price, remainder_size, 0]
            live_up()
        park({**current, "add": (side_code, tif, limit_price, quantity, index), "filled": filled})

    def flush_block():
        """Write the parked aggressors. Order: the cancels hoisted from the same
        instant first, then each aggressor (the cancel of the old order it
        replaces, if any, then its add), then the cancels of orders that only
        came into being inside the block."""
        nonlocal block
        current_block = block
        block = None
        if current_block is None:
            return
        for side_code, old_index, hoisted_timestamp, hoisted_snapshot in current_block["hoisted"]:
            emit_cancel(side_code, old_index, hoisted_timestamp, hoisted_snapshot)
        for current in current_block["groups"]:
            plain = current.get("plain")
            if plain is not None:
                emit(TYPE_ADD, *plain)
                continue
            timestamp = current["timestamp"]
            snapshot = current["snapshot"]
            if current["prior_cancel"] is not None:
                side_code, old_index = current["prior_cancel"]
                emit_cancel(side_code, old_index, timestamp, snapshot)
            if current["add"] is None:
                continue
            side_code, tif, limit_price, quantity, index = current["add"]
            slot = len(out_type)
            emit(TYPE_ADD, side_code, tif, limit_price, quantity, index, timestamp, snapshot)
            counters["aggressors"] += 1
            if current["tainted"]:
                counters["aggressors_tainted"] += 1
            fills = current["fills"]
            if current["filled"] > 0:
                append_fills_entry(fill_words, slot, fills, current["tainted"])
                counters["fills_expected"] += len(fills)
                aggressor_entries[0] += 1
        for side_code, old_index, after_timestamp, after_snapshot in current_block["after"]:
            emit_cancel(side_code, old_index, after_timestamp, after_snapshot)

    started_loop = time.time()
    for chunk_start in range(0, count, CHUNK):
        chunk_end = min(count, chunk_start + CHUNK)
        chunk_actions = actions[chunk_start:chunk_end].tolist()
        chunk_sides = sides[chunk_start:chunk_end].tolist()
        chunk_ids = order_ids[chunk_start:chunk_end].tolist()
        chunk_prices = prices[chunk_start:chunk_end].tolist()
        chunk_sizes = sizes[chunk_start:chunk_end].tolist()
        chunk_times = timestamps[chunk_start:chunk_end].tolist()
        chunk_flags = flags[chunk_start:chunk_end].tolist()
        for offset in range(chunk_end - chunk_start):
            action = chunk_actions[offset]
            if group is not None and action != ACTION_TRADE and action != ACTION_FILL:
                finish_group()
            record_index = chunk_start + offset
            order_id = chunk_ids[offset]
            timestamp = chunk_times[offset]
            # The A that carries an aggressor's resting remainder sits in the
            # middle of the instant's records; it is folded into the aggressor,
            # so it must not end the instant.
            folded_add = action == ACTION_ADD and folded[record_index]
            if block is not None and not folded_add and (
                timestamp != block["timestamp"]
                or (action != ACTION_CANCEL and action != ACTION_TRADE and action != ACTION_FILL)
            ):
                flush_block()
            snapshot = 1 if chunk_flags[offset] & SNAPSHOT_FLAG else 0
            if action == ACTION_ADD:
                if folded_add:
                    continue
                price_units = chunk_prices[offset]
                size = chunk_sizes[offset]
                side_code = engine_side(chunk_sides[offset])
                if price_units % TICK_UNITS:
                    counters["price_not_on_tick_grid"] += 1
                price_index = ladder_price(price_units)
                if not in_band(price_index):
                    counters["adds_dropped_by_ladder"] += 1
                    orders[order_id] = [DROPPED, side_code, price_index, size, 0]
                    continue
                counters["adds"] += 1
                counters["snapshot_adds"] += snapshot
                next_is_same_instant_cancel = (
                    offset + 1 < len(chunk_actions)
                    and chunk_actions[offset + 1] == ACTION_CANCEL
                    and chunk_times[offset + 1] == timestamp
                )
                replay_index = new_replay_index(order_id)
                if block is not None or next_is_same_instant_cancel:
                    # A cancel stamped with this add's instant may have to be
                    # written before it (see the C handler): park the add.
                    park({"timestamp": timestamp, "plain": (side_code, TIF_REST, price_index, size, replay_index, timestamp, snapshot),
                          "add": (side_code, TIF_REST, price_index, size, replay_index)})
                else:
                    emit(TYPE_ADD, side_code, TIF_REST, price_index, size, replay_index, timestamp, snapshot)
                orders[order_id] = [replay_index, side_code, price_index, size, 0]
                live_up()
            elif action == ACTION_CANCEL:
                state = orders.pop(order_id, None)
                if state is None:
                    counters["cancels_unknown_order"] += 1
                elif is_dropped(state):
                    counters["cancels_of_dropped_order"] += 1
                elif is_used_up(state):
                    counters["cancels_skipped_bookkeeping"] += 1
                else:
                    counters["cancels"] += 1
                    state_next["live"] -= 1
                    if block is not None:
                        # A real cancel stamped with the same instant as the
                        # trade just before it (typically self-match
                        # prevention: the venue cancels the resting order
                        # instead of trading with it). It happened before the
                        # sweep reached that order, so it is written first.
                        entry = (state[ORDER_SIDE], state[ORDER_INDEX], timestamp, snapshot)
                        if block["first_index"] is not None and state[ORDER_INDEX] >= block["first_index"]:
                            block["after"].append(entry)
                        else:
                            counters["cancels_hoisted_before_aggressor"] += 1
                            block["hoisted"].append(entry)
                    else:
                        emit_cancel(state[ORDER_SIDE], state[ORDER_INDEX], timestamp, snapshot)
            elif action == ACTION_MODIFY:
                state = orders.get(order_id)
                if state is None:
                    counters["modifies_unknown_order"] += 1
                    continue
                price_units = chunk_prices[offset]
                size = chunk_sizes[offset]
                if price_units % TICK_UNITS:
                    counters["price_not_on_tick_grid"] += 1
                price_index = ladder_price(price_units)
                if (not is_dropped(state) and state[ORDER_REMAINING] > 0 and price_index == state[ORDER_PRICE]
                        and size == state[ORDER_REMAINING] and state[ORDER_LAST_FILL] == timestamp):
                    # The venue restates an order's size right after filling
                    # part of it (same instant, same price, size equal to what
                    # is left). Nothing changed, so there is nothing to replay.
                    counters["modifies_echo_dropped"] += 1
                    continue
                counters["modifies"] += 1
                if not is_dropped(state) and price_index == state[ORDER_PRICE] and size == state[ORDER_REMAINING]:
                    counters["modifies_unchanged_kept"] += 1
                if is_dropped(state):
                    counters["modifies_of_dropped_order"] += 1
                    if in_band(price_index):
                        # It moved into the band: it now enters as a new resting order.
                        counters["modifies_moved_into_band"] += 1
                        replay_index = new_replay_index(order_id)
                        emit(TYPE_ADD, state[ORDER_SIDE], TIF_REST, price_index, size, replay_index, timestamp, snapshot)
                        state[ORDER_INDEX] = replay_index
                        live_up()
                elif not in_band(price_index):
                    counters["modifies_moved_out_of_band"] += 1
                    emit_cancel(state[ORDER_SIDE], state[ORDER_INDEX], timestamp, snapshot)
                    state_next["live"] -= 1
                    state[ORDER_INDEX] = DROPPED
                elif is_used_up(state):
                    # A modify of an order that its fills used up: an iceberg
                    # (reserve) order showing its next slice. The slice joins
                    # the back of the queue, so it is a new resting order.
                    counters["modifies_of_fully_filled_order"] += 1
                    replay_index = new_replay_index(order_id)
                    emit(TYPE_ADD, state[ORDER_SIDE], TIF_REST, price_index, size, replay_index, timestamp, snapshot)
                    state[ORDER_INDEX] = replay_index
                    live_up()
                else:
                    emit(TYPE_AMEND, state[ORDER_SIDE], TIF_REST, price_index, size, state[ORDER_INDEX], timestamp, snapshot)
                state[ORDER_PRICE] = price_index
                state[ORDER_REMAINING] = size
            elif action == ACTION_TRADE:
                side_byte = chunk_sides[offset]
                if side_byte == SIDE_NONE:
                    counters["implied_trades_skipped"] += 1
                    finish_group()
                    flush_block()
                    group = {"implied": True}
                    continue
                price_index = ladder_price(chunk_prices[offset])
                size = chunk_sizes[offset]
                side_code = engine_side(side_byte)
                if group is not None and not group["implied"] and group["order_id"] == order_id:
                    group["trade_size"] += size
                    if side_code == SIDE_BUY:
                        group["worst_price"] = max(group["worst_price"], price_index)
                    else:
                        group["worst_price"] = min(group["worst_price"], price_index)
                    continue
                finish_group()
                old = orders.pop(order_id, None)
                prior_remaining = 0
                prior_cancel = None
                if old is not None:
                    # The aggressor's id is already a live order: the venue
                    # trades a resting order at a new price (its own F record
                    # shows up too, and its old entry is cancelled afterwards).
                    # Remove the old entry so the aggressor add starts clean.
                    counters["aggressors_order_already_live"] += 1
                    if not is_dropped(old) and old[ORDER_REMAINING] > 0:
                        prior_remaining = old[ORDER_REMAINING]
                        prior_cancel = (old[ORDER_SIDE], old[ORDER_INDEX])
                        state_next["live"] -= 1
                group = {
                    "implied": False,
                    "order_id": order_id,
                    "timestamp": timestamp,
                    "snapshot": snapshot,
                    "side_code": side_code,
                    "worst_price": price_index,
                    "trade_size": size,
                    "fills": [],
                    "tainted": False,
                    "remainder_record": int(remainder_of[record_index]),
                    "prior_remaining": prior_remaining,
                    "prior_cancel": prior_cancel,
                }
            elif action == ACTION_FILL:
                size = chunk_sizes[offset]
                state = orders.get(order_id)
                if group is None:
                    counters["orphan_fill_records"] += 1
                if group is None or group["implied"]:
                    # Not an aggressor we replay: reduce the resting order so
                    # our book stays aligned with the venue's.
                    counters["implied_fill_records"] += 1
                    flush_block()
                    if state is None or is_dropped(state):
                        counters["implied_fills_unknown_or_dropped"] += 1
                        continue
                    left = state[ORDER_REMAINING] - size
                    state[ORDER_LAST_FILL] = timestamp
                    if left <= 0:
                        emit_cancel(state[ORDER_SIDE], state[ORDER_INDEX], timestamp, snapshot)
                        counters["implied_resting_orders_removed"] += 1
                        state_next["live"] -= 1
                        state[ORDER_REMAINING] = 0
                    else:
                        emit(TYPE_AMEND, state[ORDER_SIDE], TIF_REST, state[ORDER_PRICE], left, state[ORDER_INDEX], timestamp, snapshot)
                        counters["implied_resting_orders_reduced"] += 1
                        state[ORDER_REMAINING] = left
                    continue
                if order_id == group["order_id"]:
                    counters["aggressor_self_fill_records"] += 1
                    continue
                if state is None:
                    counters["fills_on_unknown_order"] += 1
                    group["tainted"] = True
                    continue
                if is_dropped(state):
                    counters["fills_on_dropped_order"] += 1
                    group["tainted"] = True
                    state[ORDER_REMAINING] = max(0, state[ORDER_REMAINING] - size)
                    continue
                if size > state[ORDER_REMAINING]:
                    # Larger than the size we show for the order: an iceberg
                    # (reserve) order, whose hidden part traded too. The engine
                    # has no hidden size, so only the shown part is replayed
                    # (and the aggressor is sized to match); the rest is counted.
                    counters["fills_exceed_remaining"] += 1
                    counters["hidden_lots_not_replayed"] += size - state[ORDER_REMAINING]
                    size = state[ORDER_REMAINING]
                state[ORDER_LAST_FILL] = timestamp
                if size > 0:
                    group["fills"].append((state[ORDER_INDEX], size))
                    state[ORDER_REMAINING] -= size
                    if is_used_up(state):
                        state_next["live"] -= 1
            elif action == ACTION_CLEAR:
                counters["records_clear"] += 1
        if (chunk_start // CHUNK) % 5 == 0:
            print(f"  {chunk_end}/{count} records, {len(out_type)} requests, {time.time() - started_loop:.0f}s", flush=True)
    finish_group()
    flush_block()

    requests_before = len(out_type)
    print(f"loop done: {requests_before} requests in {time.time() - started_loop:.0f}s", flush=True)

    # Resting book at the end of the day, for the harness to compare against.
    totals = {}
    for state in orders.values():
        if not is_dropped(state) and state[ORDER_REMAINING] > 0:
            key = (state[ORDER_SIDE], state[ORDER_PRICE])
            totals[key] = totals.get(key, 0) + state[ORDER_REMAINING]
    end_levels = sorted([side, price, total] for (side, price), total in totals.items())

    def kept(column, dtype):
        return np.frombuffer(column, dtype=dtype)

    request_type = kept(out_type, np.uint8)
    requests = len(request_type)
    reference = kept(out_ref, np.uint32)
    is_add = request_type == TYPE_ADD
    table = np.zeros(requests, dtype=record_dtype)
    table["type"] = request_type
    table["side"] = kept(out_side, np.uint8)
    table["tif"] = kept(out_tif, np.uint8)
    table["price"] = kept(out_price, np.uint32)
    table["qty"] = kept(out_qty, np.uint32)
    table["owner"] = np.where(is_add, reference, 0)
    table["handle"] = np.where(is_add, 0, reference).astype(np.uint64)
    table["ts_event"] = kept(out_ts, np.uint64)
    write_request_file(args.out_prefix + ".req", table)
    if args.ids:
        np.frombuffer(index_order_id, dtype=np.uint64).tofile(args.out_prefix + ".ids")
    aggressor_count = aggressor_entries[0]
    write_fills_file(args.out_prefix + ".fills", aggressor_count, fill_words)

    timestamps_out = table["ts_event"]
    snapshot_flags = kept(out_from_snapshot, np.uint8)
    meta = {
        "source": args.dbn_file,
        "records": count,
        "requests": requests,
        "requests_by_type": {
            "add": int(is_add.sum()),
            "cancel": int((request_type == TYPE_CANCEL).sum()),
            "amend": int((request_type == TYPE_AMEND).sum()),
        },
        "aggressor_count": aggressor_count,
        "replay_indices": state_next["index"],
        "levels_per_book": levels,
        "tick_units": TICK_UNITS,
        "base_ticks": base_ticks,
        "base_price": base_ticks * TICK_UNITS / 1e9,
        "midnight_utc_ns": midnight_ns,
        "first_ts_event": int(timestamps_out[0]),
        "last_ts_event": int(timestamps_out.max()),
        "warmup_snapshot_requests": int(snapshot_flags.sum()),
        "first_non_snapshot_request": int(np.argmax(snapshot_flags == 0)),
        "max_live_orders": state_next["max_live"],
        "counters": counters,
        "end_levels": end_levels,
    }
    with open(args.out_prefix + ".meta.json", "w") as stream:
        json.dump(meta, stream, indent=1)
    print(json.dumps({key: value for key, value in meta.items() if key != "end_levels"}, indent=1))
    print(f"total {time.time() - started:.0f}s")


if __name__ == "__main__":
    sys.exit(main())
