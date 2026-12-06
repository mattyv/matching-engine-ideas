# rt16tdk+pfc: rt16td+pfc with the header engine's tickets (6 Dec 2026)

rt16tdk+pfc = rt16td+pfc plus rt16_engine's ticket bookkeeping (TK template flag in bench/lob_bench.cpp):
{location, client} loc entries, ticket in the node row, LIFO ticket free list, client lookup and
ticket release on each fill, release on cancel. All runs report OK against the reference.

Cores 1-3,13-15 isolated; matcher 2, producer 3, driver 5; AC, performance profile. 3 interleaved passes.
Full tables: summary.md (python3 results/tk_local/summarize.py). Run: results/tk_local/run.sh.

Aeron, mixed sizes, median of 3 (µs):

| | rt16td+pfc | rt16tdk+pfc | rt16blk |
|---|---|---|---|
| 10M single, p99 | 0.94 | 1.39 | 1.62 |
| 1M bursts of 1000, p50 | 20.2 | 21.8 | 25.0 |
| 10M bursts of 1000, p99 | 35.5 | 40.7 | 45.0 |

The tickets account for roughly half the rt16td+pfc -> rt16blk gap through Aeron (35-65% depending on row).
The other half is specific to rt16blk (header engine + process()).
In-process, rt16tdk+pfc is faster than rt16td+pfc in bursts (its ticket table holds only live orders);
through Aeron it is slower. Not yet explained.

## Where rt16blk's remaining cost goes (vs rt16tdk+pfc), Aeron, 1M/s bursts of 1000

Cycles and instructions per timed message (perf record -C 2, period 1M, no throttling, no multiplexing):
rt16tdk+pfc ~200 cycles / ~142 instructions; rt16blk ~230-250 cycles / ~212 instructions.
Memory fills are about equal, so the gap is extra instructions.

IBS op sampling (precise), ops per message:

| | rt16tdk+pfc | rt16blk |
|---|---|---|
| add path | 47 (add 37 + match 10) | 79 (add_impl 42 + rest_order 37) |
| cancel | 48 | 33 |
| on_block incl. inlined process() loop and harness | 52 | 80 |

The add path is real-engine work the bench book skips: every add checks the opposite side for a cross
(occupancy bitmap), and reports a full result. The bench book is one-sided (adds never cross).

Tried: forcing the process() apply lambda inline ([[gnu::always_inline]]). Saves ~10 instructions,
no latency gain, and 1M bursts of 100 got worse in every pass (p99 9.6 vs 8.9 µs). Reverted.
