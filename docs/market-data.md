# Market data out of the engine (draft, 11 Dec 2026)

**Status: draft for Matt to agree. Nothing is built yet.**

## Decisions so far

- **Audience: public market data.** No owner id leaves through this path. Private fills
  and drop copies are a separate, later stream.
- **Detail: level 3 (market by order).** Every change to every resting order, like CME
  MBO or Nasdaq ITCH. Consumers rebuild the book; levels (L2) and top of book (L1) are
  derived from it downstream.
- **Split: the engine emits raw event objects; something else makes bytes.** The engine
  calls a sink with small structs, in the same way it calls `fill` today. A publisher,
  on another core, turns them into the wire format, numbers the packets, conflates for
  L2/L1 feeds and serves snapshots. The engine knows nothing about encoding or transport.

## The events

Each event names a resting order by its **handle** (the exchange order id, `generation << 32 |
ticket`). The incoming order is named by its **request sequence**, because it has no handle while it trades: the engine
hands one out only if some of it comes to rest, and an order that fills completely never gets one. The fill callback
gives only the resting order's ticket, so whoever builds these events must read its generation before the ticket is reused. **Every event also carries instrument, side and price**, so a consumer can use
an event on its own without a lookup (as CME MBO does; Nasdaq ITCH's delete carries only
the order id). The publisher still keeps its own copy of the book for snapshots.

| Event | Fields | When |
|---|---|---|
| `order_added` | handle, instrument, side, price, qty | An order comes to rest: an add's remainder after matching, or an amend's re-add. Joins the back of the queue. |
| `order_reduced` | handle, instrument, side, price, qty left | An amend at the same price to a smaller size. Keeps its place. |
| `order_removed` | handle, instrument, side, price, qty removed | A cancel, or the first half of an amend that loses its place, **including an amend then rejected because rt had no node for it**. |
| `order_executed` | resting handle, instrument, resting side (the aggressor is the other side), price, qty, qty left, aggressor's request sequence | One per resting order filled, in fill order, at the resting order's price. `qty left` 0 means it is gone. |
| `request_end` | request sequence, received time, transact time | After the last event of every request that changed the book. A consumer applies events up to here as one step, so it never shows a book halfway through a sweep (CME's "last in event" flag). |

### Timestamps (nanoseconds)

Every request that changes the book carries two times, both in nanoseconds:

- **Received:** when the matcher took the request's block off its input queue. One read
  of the clock per block, shared by the block's requests.
- **Transact:** when the engine finished the request, i.e. the time of the match. One
  read per request. Every event of the request shares it, as CME's MBO events share the
  match event's time.

With the gateway's own stamp on the request, these give the standard breakdown: time to
reach the matcher, time queued, time matching.

How: the matcher reads the TSC (`rdtsc`, a few nanoseconds, not serialising) and stores
the raw count. The publisher turns counts into nanoseconds since the epoch, using a
calibrated TSC frequency and an offset from the system clock (later PTP-disciplined).
Keeping the conversion out of the matcher keeps it to one instruction per stamp.

**Precision versus resolution.** Times are recorded in nanosecond units, but on this
CPU the TSC is seen to step in about 10 ns increments (see CLAUDE.md, "Rules learned the
hard way"), so two events less than about 10 ns apart may carry the same time. A
different CPU may do better. Order within a request is given by event order, not by time.

An incoming order that trades and does not rest (fully filled, or an IOC remainder) never
gets an `order_added`: it appears only as the aggressor on executions.

### Worked example

Book: sell 1 lot @ 100 (handle A), sell 2 lots @ 100 (handle B). A buy of 4 @ 100 arrives
as request 812. Once its last lot rests it gets handle C.

```
order_executed  A  ES sell 100  qty 1  left 0  aggressor 812 (buy)
order_executed  B  ES sell 100  qty 2  left 0  aggressor 812 (buy)
order_added     C  ES buy 100  qty 1      (the remainder rests)
request_end     seq 812
```

An amend of C to 2 lots @ 99 (loses its place):

```
order_removed   C  ES buy 100  qty 1
order_added     C  ES buy 99   qty 2      (same handle, back of the queue)
request_end     seq 813
```

The publisher may fold `removed` + `added` with the same handle into one "modify" message
if the wire format has one. A stale request emits nothing, and neither does a rejected one,
with one exception: an rt amend that loses its place and then finds no node is rejected, but its order has already left
the book, so it must emit `order_removed`. (An amend rejected for a price outside the book leaves the order alone.)

## Transport: a second Aeron stream

The events leave the matcher on their own Aeron IPC stream, separate from the request input:

```
gateway/producer ──(Aeron IPC, requests)──▶ matcher (core 2) ──(Aeron IPC, events)──▶ publisher (core 1)
                                                                                        └─▶ wire feed, snapshots
```

- **Aeron, as on the inbound side.** One transport to run and reason about, and it brings
  recording and replay (Aeron Archive, for recovery and late joiners), loss detection,
  back-pressure as a return code, and extra readers without code changes. The sink is a
  template, so the transport can be swapped later (for example for a plain shared-memory
  ring) without touching the engine.
- **`ExclusivePublication`:** the matcher is the only writer, so no atomic
  read-modify-write; plain stores and one ordered write per commit.
- **One message per request, not per event.** Each Aeron message carries a 32-byte frame
  header, the size of one event, so per-event messages would double the bytes. The matcher
  claims once (`tryClaim`), writes the request's events, and commits at `request_end`. The
  publisher therefore never sees half a request.
- **Big requests:** a claim is limited to one MTU (about 1.4 KB by default, about 43
  events). A sweep larger than that (85 orders is about 2.75 KB) is split over several
  messages, with `request_end` only in the last; the publisher applies nothing until it
  sees it.
- **Readers:** the publisher on core 1, the "third reader" seat in the two-process layout
  (`~/.claude/CLAUDE.md`), a full-size core about 45 ns from core 2. The media driver stays
  on the compact cores as today.
- **Fixed 32-byte records**, the same size as a request: two per cache line, no framing
  inside a message to parse.
- **Not for private data:** fills with owner ids for the gateway's execution reports go
  on a separate stream later, so the public path can never carry them by mistake.

## Queue depth, inbound and outbound

Both queues are measured, so a slow publisher or a backlog at the matcher shows up
before it costs anything:

- **Inbound (requests):** at each block, how far the matcher's subscriber position is
  behind the producer's publication position, in requests. This is the backlog the
  matcher is working through; it is what turns a slow sweep into latency for the messages
  behind it.
- **Outbound (events):** at each commit, how far the publisher's subscriber position is
  behind the matcher's publication position, in events, and how many back-pressure spins
  occurred.
- Both are read from Aeron's position counters (a load each, no extra writes on the
  queue), and kept as a histogram plus a maximum, in the engine-side stats the harness
  already prints (`stats=1` style), not in the public stream.

## Cost and how it is measured

- The sink is a template parameter like `fill`. Passing a no-op sink must compile to the
  same code as today; this is checked by disassembly, as for `collect_stats`.
- With a real sink each event is a few stores into the claimed Aeron buffer, plus one claim and commit per request. The worst case
  is a big sweep: 85 orders swept means 85 `order_executed` events, about 2.7 KB written.
  That is rt16's best case, so it must be measured: ES replay, rt16 and classic, sink off
  and on, 5 passes.
- Correctness: a consumer that rebuilds the book from the events must agree with the
  engine's `level_total` after every request, in both engines, in the checks and the fuzz
  test. Totals alone miss two orders swapped in the queue, so compare the order of handles and their sizes too. On the ES replay, the stream can also be diffed against CME's own MBO.

## Open questions

1. **Back-pressure (deferred).** What the sink does when `tryClaim` reports back-pressure
   (spin, or fatal with the term sized for the worst burst) is left for later. For now it
   spins and counts the spins; the queue-depth counters below show how close it comes.
2. **Gateway stamp.** The 32-byte request has one spare 32-bit field (`reserved0`, kept
   for a location hint), not room for a 64-bit time. Options: a 32-bit nanosecond offset
   from a per-block base time carried in the block's header (about 4.3 s of range, like
   CME's `ts_in_delta`); widen the request to 64 bytes; or leave it to the gateway's own
   log.
3. **Clock cost.** One `rdtsc` per request is assumed cheap; measure it with the sink on
   (same runs as above).
4. **Price on a cancel: cost.** rt16's cancel goes from ticket to node and does not
   currently need the price. Before building, find where the cancel can get instrument,
   side and price without an extra cache miss (the level it already touches, or the
   ticket's entry), and measure it.
