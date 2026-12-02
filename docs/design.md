# Designs

All designs share the same outer structure, so only the per-level queue differs:

- **Price ladder**: one flat array of `Level { head, tail, total, pad }` (16 bytes) for all books,
  128 price levels per book, plus two 64-bit occupancy words per book. Best level = `tzcnt`.
- **Pool**: fixed-size nodes addressed by 32-bit index, most-recently-freed reuse.
- **Handle**: what a cancel arrives with. For classic it is the order index. For node designs it
  is `(node index, tag)`.
- **Identity**: in the benchmark each order carries one 4-byte external ID. It lives in a separate
  "cold" array indexed by `node * slots + tag`, or in the node's second cache line for the `x`
  variants. A real engine would carry 8 to 12 bytes (order ID plus owner).

Worked example used throughout: a queue of sizes **1, 5, 1, 2, 1, 10** (oldest first).

## Classic (baseline)

```
struct Order { u32 next, prev, qty, level, ext, pad[3]; };   // 32 bytes
```

Intrusive doubly linked list per level. Add links at the tail, cancel unlinks, match walks from
the head. About one stalled read per message; the neighbour updates are writes.

## 1. Unary bitmap (Matt's original idea) - `node32`, `node64h`, `node64p`

One bit per lot. A set bit ends an order. Bit position is therefore cumulative quantity.

```
sizes:   1  5      1  2   1  10
bitmap:  1  00001  1  01  1  0000000001     -> 10000110110000000001 (20 bits)
```

- **Order count**: `popcnt(bitmap)`.
- **Find order N**: `tzcnt(pdep(1 << N, bitmap))`.
- **Match**: shift the bitmap right by the filled quantity; partial fills are implicit.
- **Cancel**: cut the order's bits out: `low | (high << start)`. Only that node is rewritten.
- **Oversize order**: gets a node to itself with `offset = qty - 1` and bit 0 set.
- **Tags**: one byte per order in queue order. Search with `VPCMPEQB`, close the gap with
  `VPCOMPRESSB`.

```
node32:  { u32 bitmap, offset, next, prev, level, freeTags; u8 tags[32]; u8 pad[8]; }   // 64 B
```

`node64h` is a 64-bit bitmap over two lines (128 B). `node64p` packs 64 six-bit tags into one line
(needs VBMI). The three were indistinguishable within noise.

**Weakness**: capacity is counted in lots. A 100-lot order does not fit a 32- or 64-bit bitmap,
so on large orders every node holds one order and the design degenerates.

## 2. Bitmap in units, plus leftovers - `bm16`, `bm256`

Golomb-Rice coding with the remainders split into their own row. Pick a unit (16 or 256). Whole
units go in the bitmap as zeros followed by a set bit; the remainder goes in a leftover row.

```
unit 16, sizes:  3    40    1    70
bitmap:          1    001   1    00001       -> 1001100001 (10 bits)
leftovers:       3    8     1    6            (4 bits each)
rebuilt:         0*16+3  2*16+8  0*16+1  4*16+6
```

The Nth leftover belongs to the Nth set bit. Nothing is stored to pair them; both rows are kept
in step on add and cancel.

```
bm16:   { u64 bitmap; u32 next, prev, level, freeTags; u8 lo[16] (24 nibbles used); u8 tags[24]; }  // 64 B, 24 orders
bm256:  { u64 bitmap; u32 next, prev, level, freeTags; u8 lo[20];                   u8 tags[20]; }  // 64 B, 20 orders
```

- Bit position no longer equals quantity, so match is a loop from the head computing
  `(zeros << shift) | leftover` per order, and a partial fill rewrites the head order.
- Inlining the leftover after each set bit (textbook Rice) was rejected: set bits would stop
  meaning "end of order", so `popcnt` and `pdep` no longer work and finding order N is a walk.

**Weakness of unit 16**: a 250-lot order still uses 16 of the 64 bitmap bits, so about four large
orders fill a node. Unit 256 fixes that for sizes under 256.

**Idea not built**: digits instead of tallies. The bitmap marks where each order's digits end and
a large order uses more 4-bit digits (250 = two digits). Stays split, so the bit tricks still
work. Similar in spirit to Stream VByte.

## 3. Running totals - `rt16`

A row of u16 cumulative sizes. This came out of the "what if quantity were a series of bytes"
question.

```
sizes:   1  5  1  2  1   10
totals:  1  6  7  9  10  20
```

```
rt16:  { u32 next, prev, level; u16 freeTags; u8 cnt, pad; u16 cum[16]; u8 tags[16]; }   // 64 B, 16 orders
```

- **Add**: `cum[cnt] = cum[cnt-1] + qty`.
- **Match Q lots**: `k = popcnt(cmple_epu16(row, Q))` orders are filled. Then saturating-subtract
  Q from the whole row and shift down by k. Partial fills fall out of the subtract.
- **Cancel slot r**: masked subtract of the order's size from lanes above r, then compress out
  lane r in both the totals and tag rows.
- Capacity is counted in orders, so order size stops mattering up to 65,535 per node.

u8 totals were considered and dropped: the cap applies to the node's sum, so a node would hold
only 255 lots.

### Tail cache - `rt16t`

`Level.pad` holds the tail node's last total (high 16 bits) and free-tag mask (low 16 bits).
An add then only writes to the node. Cancels and matches on the tail node keep the cache current,
and dropping a tail node reloads it from the previous node.

### 128-byte variants - `*x`

Line 0 as above, line 1 holds 16 four-byte identities. Caps every design at 16 orders per node.

## 4. One-line tombstone node - `rt8`, `rt8t` (run 6)

Running totals again, but everything an operation needs is in one 64-byte line, and a cancel
leaves its slot in place instead of closing the gap.

```
struct Node {            // 64 bytes
  u32 next, prev, level; // 12
  u8  used, dead;        //  2   slots handed out, slots now empty
  u16 pad;               //  2
  u16 cum[8];            // 16   running totals
  u32 ids[8];            // 32   identities, same slot order
};
```

Worked example. Three orders of 5, 2 and 4 lots: `cum = 5 7 11`. Cancel the middle one by
subtracting 2 from its slot and every later slot: `cum = 5 5 9`. A slot whose total equals the one
before it is a tombstone, and a match walks straight over it. The handle is (node, slot), so there
is no tag row, no tag search and no compress. A node is freed when `dead == used`.

The cost is slot waste: a tombstone is never refilled, so a node takes at most 8 adds in its life.
Measured in run 6 at 500 books, a node holds about 3.4 live orders on average (2.1 on the single
book, which is more heavily churned) and the pool needs about 2.6
times as many nodes as `rt16`. At 64 bytes a node against `rt16`'s 128 (node plus identity line),
that is about 1.3 times `rt16`'s memory and 0.6 times classic's.

`rt8t` adds the tail cache: `Level.pad` holds the tail node's last total (high 16 bits) and `used`
(low 16 bits), so an add only writes to the node. The cancel keeps it current without a branch,
because "was that the tail node" is close to a coin toss and mispredicts.

## 5. Chunk-and-offset bitmap - `ck8`, `ck8m` (Matt, 2 Dec 2026; being built)

Matt's bitmap again, with the fix for large orders. The 64-bit bitmap is split into eight 8-bit
chunks, and each chunk has an offset. The first order in a chunk can be any size: its size goes
in the offset and it takes one bit. Orders after it in the same chunk are plain unary, one bit
per lot, a set bit ending each order. An order that does not fit in what is left of the chunk
starts the next chunk.

```
sizes 100, 1, 100, 3:
  chunk 0   offset 99   bits 1 1 0 0 0 0 0 0     the 100-lot order (bit 0), then the 1-lot (bit 1)
  chunk 1   offset 99   bits 1 0 0 1 0 0 0 0     the second 100-lot order, then the 3-lot (bits 1-3)

size of an order = offset + 1 if its bit is bit 0 of a chunk,
                   otherwise its bit position minus the previous set bit in the same chunk
```

```
ck8:  { u64 bits; u16 off[8]; u32 next, prev, level, freeTags; u8 tags[24]; }   // 64 B, 24 orders
```

- Bit 0 of every chunk in use is set, so the chunks in use are the low bytes of `bits` and their
  count comes from the highest set bit. No separate count is stored.
- **Add**: if the order's lots fit in the last chunk, set one more bit there. Otherwise write its
  size to the next chunk's offset and set that chunk's bit 0. If there is no next chunk, or 24
  orders are already present, start a new node.
- **Cancel**: find the order from its tag as `node32` does. A follower's bits are cut out of its
  own chunk. If the chunk's first order goes, the next order in the chunk becomes the first (its
  size moves into the offset and the chunk's bits shift down); if there is none, the chunk is
  removed and the chunks above it move down. Nothing outside the chunk shifts.
- **Match**: orders are consumed from the front. A partial fill of the front order only lowers
  the first chunk's offset.
- Offsets are 16-bit, so one order can be up to 65,536 lots.

`ck8m` adds merging, as `bm256m` and `rt16m` do: when a cancel leaves a node half empty or less,
it is poured into a neighbour if the two fit. The orders of both are laid into chunks afresh, so
bits freed in the middle of a node are reclaimed. Moved orders get new tags, so `ck8m` keeps the
ID-to-location table and its add returns the order id.

`bench/bitmap_sim.cpp` models occupancy only. On a fully churned book, hot bytes per live order
with merging: 4.0 on 1-lots, 4.2 on small, 4.4 on mixed, 11.0 on large for this layout (8 chunks
of 8 bits, 16-bit offsets), against 4.7 to 4.8 for `bm256` on all four. With 8-bit offsets and 32
tags it would be 3.1, 3.8, 4.4 and 15.0, at the price of a 256-lot cap per order. Speed is
unmeasured.

## Prefetch variants - `NAME+pfc`, `NAME+pf` (run 6)

These are the same books; the harness calls a prefetch hook for messages further down the queue.

- **`+pfc`** (light): one prefetch, 8 messages ahead, of a cancel's target line (the order for
  classic, the node for the node designs). No branch.
- **`+pf`** (two-stage): 8 ahead it prefetches the cancel target or the level line; 4 ahead it
  reads what arrived to prefetch the next line (tail node for an add, head for a match, level and
  neighbours for a cancel). Costs about 8 ns per message on a hot book, so it only suits latency.

Built for classic, `rt16` and `rt8` (`+pfc` also for `rt16t` and `rt8t`).

## Discussed, not built

- **Gapped zones** (Matt, 2 Dec 2026). A fix for churn that keeps handles valid without an
  ID table. Number each order by arrival at its level; that number is its handle. A zone is one
  64-byte line holding up to 16 live orders, packed in queue order, plus a few windows: each
  window is a bitmap over a short run of arrival numbers, with a gap count to the next window.

  ```
  arrivals 0..15 at a level, live ones: 2, 3, 9          arrivals 40..47, live: 41
  window A: start 0, bits ..1100 0000 0010 (2,3,9)       gap 24      window B: bits 0000 0010 (41)
  packed quantities: q2 q3 q9 q41
  find order 9: it is in window A, and two live bits sit below it, so it is the third entry.
  ```

  Cancelling clears a bit and closes the gap in the packed row. When two neighbouring zones fit in
  one (orders and windows both), they are merged, and nothing outside the level changes because
  arrival numbers still resolve by counting bits. Finding the zone for an arrival number needs a
  small per-level directory of zone start numbers.
  `bench/fill_sim.cpp` models occupancy only: on a fully churned book it holds 10.5 orders per
  zone with ten 8-number windows (65% full, about 6 bytes per order) against 4.0 for `rt16` today.
  Speed is unmeasured. If the engine needs an ID table anyway (an order ID that survives a price
  change), plain merging with a table rewrite reaches the same fill more simply.

- **Tombstone clean-up**: tombstones are now built (`rt8`, above) without any clean-up. A pass
  that moves live orders into fewer nodes would win back the wasted slots, but it changes handles,
  so their ID-map entries need rewriting.
- **Order ID as address** (node, slot, generation): removes the ID map, but a modify that loses
  priority would change the ID, which real exchanges do not do, and a short generation can wrap.
- **Home node inside the level line**: each level owns one node in its own cache line so thin
  levels never touch the pool.
- **Magic ring buffer** (two mappings of the same pages) for the price ladder, so SIMD scans work
  across the wrap. Not useful for per-level queues.
- **Neighbour-first node allocation**, **prefetching targets of queued messages**, **1 GB pages**.

## Diagrams

- `docs/diagrams/encodings.svg`: the same idea in the three encodings.
- Whiteboard of the original bitmap design: https://claude.ai/artifact/3oH39r5HztX2fWFHrk1eLc
  (private to Matt; it still labels nodes as "Word").
