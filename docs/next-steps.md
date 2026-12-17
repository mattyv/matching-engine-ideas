# Next steps

The engine moves forward header-only (6 Dec 2026). The next phase is not chosen yet (Matt).
Candidate tracks:

| Track | What | Why |
|---|---|---|
| Production path | Sequencer/gateway → engine → per-request output publication; journal and replication around the ring (see `docs/decisions.md`, 5 Dec entries). | The engine is ready to sit in a pipeline; the failover and output decisions are already made. |
| Engine features | Order types (FOK, post-only, stops, icebergs), self-trade prevention, market-data output. | Needed before real use; each must keep the contract and pass both checks. |
| Realistic workload | Two-sided timed flow, marketable limits, size and sweep mix calibrated from real data (LOBSTER, CME). | Today's timing rests on an assumed one-sided mix; the checks cover two-sided flow but nothing times it. |
| Tooling | clang-tidy-22 not installed (`sudo apt install clang-tidy-22`). Fuzz/Mull cover `rt/engine.hpp` only; `classic/engine.hpp` relies on the differential check. | Fuzz and Mull ported 6 Dec 2026: `make fuzz` all pass, 0 uncovered lines; `make mutate` 94%, 12 accepted survivors; on 15 Dec with Clang 22 and Mull 22: 91%, 39 survivors, all accounted for in `results/header_check/mull/accepted.md`. |

Smaller known items: add costs 1-2 ns more since the 128-byte id row (try prefetching only the
line the add writes); prefetch the next free node in `rest_order`; the Aeron p99.9 spike.

- **Before building recovery** (reproduced 17 Dec 2026): a snapshot that saves only the orders, in queue order, is not
  enough. (1) Generations restart, so an old cancel can hit another client's order. (2) Orders pack into nodes
  differently, so the restored rt engine can accept an order the original refused. Save the tickets' generations and free list and
  the nodes as they are (with pending merges), or replay from an empty book. Replay **every** request, including ones that
  changed nothing: an unchanged amend can run a merge that frees a node, and the next add then fits.
- **Before building a gateway**, read `docs/gateway.md`: the rules it must enforce (login and client order ids, maximum order quantity, live-order limit, throttle, what must not reach clients).

## Perf box (running since 16 Dec 2026)

- **Find the box's pauses of up to 0.6 ms** (`results/dell_local/README.md`, "Pauses"). They show in the paced ES replay and
  the in-process load test, with or without a book, and not in the Aeron runs. Cause unknown.
- **Stalls at 10M/s through Aeron: none on the box** in 360 runs (`results/dell_local/stalls`). What caused the laptop's is still
  not proved; memory running out is the suspect. Filling memory on purpose would settle it.
- **`rt16` against `classic` per message on ES: settled for now.** The build-to-build swing was mostly one mispredicted
  jump, now gone. classic is about 2.6 ns per message ahead at -O3 with LTO.
- Still to do: `rt32` through Aeron; add costs since the 128-byte id row.

## Later experiments

### `rt32`: running totals in 32 bits (added 15 Dec 2026; built and first timed 16 Dec 2026)

**Built.** `total_bits` in the policy (16 or 32), `rt32_default_policy`, and the alias
`rt32_engine<>`; `rt32blk` in `lob_bench`, `replay_bench` and `aeron_e2e` (correctness runs only). At 32
bits a node holds 8 orders (8 u32 totals, 8 u8 tags, still 64 bytes), its id row is 64 bytes, a
tidy-up is asked for at 4 orders, the tail cache is a u64 and the level entry is 32 bytes (the level
array doubles). There are no wide nodes. A whole price level must stay within 4,294,967,295 lots (the caller's
job), so a node's total cannot overflow while callers keep to that; the node is checked anyway, as a subtraction. The `rt16` release disassembly matches HEAD for AVX-512 and `x86-64-v3`. First timing
(`results/rt32_local`, in process): on ES `rt32` is slower than `rt16` in every pass; with 95% of orders
above 65,535 lots its matches take about half `rt16`'s time (99 against 187 ns, mixed sizes) and an eighth
of the memory, but `classic` still has the best throughput there. Still to do: Aeron, and real BTC data.

**Question:** does a node with 32-bit totals beat `rt16` when most orders are too large for 16 bits?

**Why:** `rt16` totals stop at 65,535 lots per node, and a larger order gets a node of its own. That
costs nothing on ES (largest order seen: 1,000 lots). In the Coinbase BTC-USD sample, sizes are in
units of 1e-8 BTC and 95% of orders are too large, so nearly every order would sit alone in a node and
a sweep would gain nothing from running totals.

**Start when:** a market with such sizes is wanted. First check whether the gateway could use a
coarser size unit instead, which needs no engine change.

| Layout | Orders per node | Expected cost |
|---|---|---|
| 64-byte node (build this first) | 8 | Twice the nodes on a long sweep. ES has 11-17 orders per level near the best price, so usually 2-3 nodes where `rt16` needs 1-2. |
| 128-byte node | 16 | Two cache lines per node, more memory. |

**How:** one engine, not a copy (Matt, 15 Dec). The width of a total becomes a policy setting, 16 bits
by default, so `rt16` stays the primary configuration. Orders per node, the largest order that can
share a node, and the tail cache's fields follow from it. The matching, ticket and price-ladder code is
shared. The node's vector operations need a 32-bit version of each, in AVX-512 and AVX2; eight 32-bit
totals fill the same 256-bit register as sixteen 16-bit ones.

**Must hold first:** `rt16` release code is unchanged by the templating (compare the disassembly, time
any difference), and the fuzz, node and differential checks run on both widths.

**Test:** `rt32` against `rt16` and `classic`, at least 3 interleaved passes, on the ES replay and on
a BTC-USD replay (only one minute of data so far, so more is needed). Report sweeps by size, time per
message and memory.

**Keep it if** it beats both on BTC-USD sweeps in every pass. Expect it to lose to `rt16` on ES, in
which case it is a compile-time choice per market, not a replacement. The gateway has to
keep each price level's total within 32 bits; a maximum order quantity alone does not.
