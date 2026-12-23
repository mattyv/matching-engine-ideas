#!/usr/bin/env python3
"""Writes a stream of what only 32-bit totals take, in the converted-ES format (ESREQ001), for
rattle/engine_check/compare_cpp.sh WIDTH=32: order sizes above 65,535 lots, level (and so node) totals near 2^32, and
levels of many orders so that nodes fill at 8, part-fill and merge.

  gen_wide.py OUTPUT_PREFIX SEED      writes OUTPUT_PREFIX.req and OUTPUT_PREFIX.meta.json

It keeps a book of what rests (price-time priority, as the engines'), so that no level's total passes a u32, which is
the caller's precondition. A cancel or amend names its order by the replay index of the add that placed it.
"""
import collections
import random
import struct
import sys

RECORD = struct.Struct('<QIIIIIBBBBQ')  # handle, owner, reserved, instrument, price, qty, kind, side, tif, flags, ts
BUY, SELL = 0, 1
REST, IMMEDIATE = 0, 1
LEVEL_LIMIT = 0xFFFFFFFF
MIDDLE = 2048
BAND = 6

output_prefix, seed = sys.argv[1], int(sys.argv[2])
rng = random.Random(seed)
records = bytearray()
add_count = 0
request_count = 0
# per (side, price): replay index -> lots, in queue order
levels = collections.defaultdict(collections.OrderedDict)
totals = collections.defaultdict(int)
where = {}  # replay index of a resting order -> (side, price)


def emit(kind, handle=0, owner=0, price=0, qty=0, side=0, time_in_force=0):
    global request_count
    records.extend(RECORD.pack(handle, owner, 0, 0, price, qty, kind, side, time_in_force, 0, request_count + 1))
    request_count += 1


def crosses(side, limit, price):
    return price <= limit if side == BUY else price >= limit


def take(side, limit, qty):
    """Trades qty lots of an incoming order against the book; returns what is left."""
    other = SELL if side == BUY else BUY
    while qty:
        prices = [p for (s, p), queue in levels.items() if s == other and queue and crosses(side, limit, p)]
        if not prices:
            break
        price = min(prices) if side == BUY else max(prices)
        queue = levels[other, price]
        while qty and queue:
            index, resting = next(iter(queue.items()))
            taken = min(qty, resting)
            qty -= taken
            totals[other, price] -= taken
            if taken == resting:
                del queue[index]
                del where[index]
            else:
                queue[index] = resting - taken
    return qty


def place(index, side, price, qty):
    qty = take(side, price, qty)
    if qty:
        levels[side, price][index] = qty
        totals[side, price] += qty
        where[index] = (side, price)


def remove(index):
    side, price = where.pop(index)
    totals[side, price] -= levels[side, price].pop(index)


def size():
    roll = rng.random()
    if roll < 0.35:
        return 1 + rng.randrange(20)
    if roll < 0.60:
        return 65530 + rng.randrange(12)
    if roll < 0.90:
        return 1 + rng.randrange(20_000_000)
    if roll < 0.97:
        return 1 + rng.randrange(1 << 30)
    return 1 + rng.randrange(1 << 31, LEVEL_LIMIT)


def room(side, price):
    return LEVEL_LIMIT - totals[side, price]


def add(side, price, qty, time_in_force=REST):
    global add_count
    if time_in_force == REST:
        if room(side, price) == 0:
            time_in_force = IMMEDIATE
        else:
            qty = min(qty, room(side, price))
    index = add_count
    add_count += 1
    emit(0, owner=index, price=price, qty=qty, side=side, time_in_force=time_in_force)
    if time_in_force == REST:
        place(index, side, price, qty)
    else:
        take(side, price, qty)


def some_order():
    """A resting order most of the time, any earlier one (often gone) otherwise."""
    if where and rng.random() < 0.85:
        return rng.choice(list(where))
    return rng.randrange(max(1, add_count))


def cancel(index):
    emit(1, handle=index, side=rng.randrange(2), price=rng.randrange(4096))
    if index in where:
        remove(index)


def amend(index, price, qty):
    if index in where:
        side, current_price = where[index]
        current = levels[side, current_price][index]
        others = totals[side, price] - (current if price == current_price else 0)
        if LEVEL_LIMIT - others == 0:
            price, qty = current_price, current
        else:
            qty = min(qty, LEVEL_LIMIT - others)
    emit(2, handle=index, price=price, qty=qty, side=rng.randrange(2))
    if index not in where:
        return
    if price == current_price and qty <= current:
        totals[side, price] -= current - qty
        levels[side, price][index] = qty
        return
    remove(index)
    place(index, side, price, qty)


def price_for(side, crossing):
    distance = rng.randrange(BAND)
    if side == BUY:
        return MIDDLE + distance // 2 if crossing else MIDDLE - 1 - distance
    return MIDDLE - distance // 2 if crossing else MIDDLE + distance


if add_count == 0:
    add(SELL, MIDDLE, 1)
for step in range(600_000):
    growing = (step // 3000) % 2 == 0
    roll = rng.random()
    if roll < (0.6 if growing else 0.2):
        side = rng.randrange(2)
        immediate = IMMEDIATE if rng.random() < 0.12 else REST
        # small sizes fill the levels with many orders, large ones run the totals up to the limit
        qty = 1 + rng.randrange(9) if growing and (step // 12000) % 2 == 0 else size()
        add(side, price_for(side, rng.random() < 0.08), qty, immediate)
    elif roll < 0.82:
        cancel(some_order())
    else:
        index = some_order()
        if index in where and rng.random() < 0.5:
            side, price = where[index]
            current = levels[side, price][index]
            amend(index, price, 1 + rng.randrange(current) if rng.random() < 0.8 else size())
        else:
            amend(index, MIDDLE - BAND + rng.randrange(2 * BAND), size())
    if step % 5000 == 4999:
        # sweeps of several levels, the largest a u32 allows
        for side in (BUY, SELL):
            add(side, 4095 if side == BUY else 0, LEVEL_LIMIT if rng.random() < 0.3 else size(), IMMEDIATE)

with open(output_prefix + '.req', 'wb') as request_file:
    request_file.write(b'ESREQ001' + struct.pack('<QQQ', request_count, 40, 0))
    request_file.write(records)
with open(output_prefix + '.meta.json', 'w') as meta_file:
    meta_file.write('{"midnight_utc_ns": 0, "first_non_snapshot_request": 0, "replay_indices": %d}' % add_count)
print(request_count, 'requests', add_count, 'adds')
