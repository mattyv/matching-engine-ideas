#!/usr/bin/env python3
"""Writes a stress stream in the converted-ES format (ESREQ001), for rattle/engine_check/compare_cpp.sh.

The real ES days never reach the engine's refusals; this stream does: no ticket, price outside the book, stale
handles, amends that lose their order, wide-ish sizes (65,535 lots) and sweeps of millions of lots. Both replay programs
(the Rattle one and the C++ twin) read it like a real day, so their hashes and merge counts must agree.

  gen_stress.py OUTPUT_PREFIX SEED      writes OUTPUT_PREFIX.req and OUTPUT_PREFIX.meta.json

A cancel or amend names its order by the replay index of the add that placed it, as in a converted day.
Valid prices are below the file's 4,096 levels; prices "outside the book" are at or above the replay twins'
4,100 (the file's ladder, staggered). The twins run with 4,100 levels, 2^20 tickets and 2^20 nodes (node refusals therefore need engine_check's
small configurations: with equal pool sizes the tickets run out first).
"""
import random
import struct
import sys

LEVELS = 4096  # the file's ladder: every valid price is below it
ENGINE_LEVELS = 4100  # the twins' levels_per_book: a price is refused from here up
RECORD = struct.Struct('<QIIIIIBBBBQ')  # handle, owner, reserved, instrument, price, qty, kind, side, tif, flags, ts

output_prefix, seed = sys.argv[1], int(sys.argv[2])
rng = random.Random(seed)
records = bytearray()
add_count = 0
request_count = 0


def emit(kind, handle=0, owner=0, price=0, qty=0, side=0, time_in_force=0):
    global request_count
    records.extend(RECORD.pack(handle, owner, 0, 0, price, qty, kind, side, time_in_force, 0, request_count + 1))
    request_count += 1


def add(side, price, qty, time_in_force=0):
    """An add; returns its replay index (what a later cancel or amend names it by)."""
    global add_count
    emit(0, owner=add_count, price=price, qty=qty, side=side, time_in_force=time_in_force)
    add_count += 1
    return add_count - 1


def cancel(replay_index):
    emit(1, handle=replay_index, side=rng.randrange(2), price=rng.randrange(LEVELS))


def amend(replay_index, price, qty):
    emit(2, handle=replay_index, price=price, qty=qty, side=rng.randrange(2))


def some_order():
    """A recent order most of the time (often still live), any order otherwise (often stale)."""
    if add_count == 0:
        return 0
    if rng.random() < 0.8:
        back = int(rng.expovariate(1 / 200000.0))
    else:
        back = rng.randrange(add_count)
    return max(0, add_count - 1 - back)


def price_outside_book():
    return rng.choice([ENGINE_LEVELS, ENGINE_LEVELS + 1, 5000, 0xFFFFFFFF, 0x80000000])


def random_operations(count, big_resting_share, middle):
    """A mix of adds (some crossing, some IOC), cancels and amends around the price `middle`."""
    for _ in range(count):
        roll = rng.random()
        if roll < 0.45:
            side = rng.randrange(2)
            immediate_or_cancel = 1 if rng.random() < 0.15 else 0
            distance = rng.randrange(40)
            crossing = rng.random() < 0.08
            if side == 0:
                price = middle + distance // 2 if crossing else middle - 1 - distance
            else:
                price = middle - distance // 2 if crossing else middle + distance
            if rng.random() < 0.02:
                price = price_outside_book()
            if immediate_or_cancel == 1:
                qty = 3_000_000 if rng.random() < 0.01 else 1 + rng.randrange(300)
            elif rng.random() < big_resting_share:
                qty = 65535
            elif rng.random() < 0.9:
                qty = 1 + rng.randrange(20)
            else:
                qty = 1 + rng.randrange(65535)
            add(side, price, qty, immediate_or_cancel)
        elif roll < 0.75:
            cancel(some_order())
        else:
            price = price_outside_book() if rng.random() < 0.05 else middle - 40 + rng.randrange(80)
            qty = 65535 if rng.random() < 0.02 else 1 + rng.randrange(30)
            amend(some_order(), price, qty)


# 32 small orders at one price, then a mass of maximum-size orders: one node each.
small_orders = [add(1, 2990, 1) for _ in range(32)]
for index in range(270_000):
    add(1, 3000 + index % 8, 65535)
# Amends and cancels of the first orders: in place, moved, refused for price, then cancelled.
amend(small_orders[5], 2991, 1)
cancel(small_orders[5])
amend(small_orders[6], 2990, 2)
cancel(small_orders[6])
amend(small_orders[7], 2990, 1)
amend(small_orders[8], 5000, 1)
cancel(small_orders[8])
random_operations(300_000, 0.5, 2950)
# Huge sweeps of both sides, then enough 1-lot orders to run the ticket table dry.
for _ in range(8):
    add(0, LEVELS - 1, 4_000_000_000, 1)
for _ in range(3):
    add(1, 0, 4_000_000_000, 1)
for index in range(1_060_000):
    add(1, 2100 + index % 64, 1)
add(0, 2100, 5)
add(0, 2100, 5, 1)
random_operations(1_500_000, 0.01, 2090)

with open(output_prefix + '.req', 'wb') as request_file:
    request_file.write(b'ESREQ001' + struct.pack('<QQQ', request_count, 40, 0))
    request_file.write(records)
with open(output_prefix + '.meta.json', 'w') as meta_file:
    meta_file.write('{"midnight_utc_ns": 0, "first_non_snapshot_request": 0, "replay_indices": %d}' % add_count)
print(request_count, 'requests', add_count, 'adds')
