# Findings

Everything here was measured on one machine: a 2-vCPU Intel Xeon VM at 2.3 GHz with AVX-512
(BW, VBMI, VBMI2, VL) and BMI2, g++ 13.3, a 260 MB L3 (far larger than a normal per-core share),
and transparent huge pages not actually granted. No hardware counters were available.

**Noise on that VM**: CPU-bound work varied 1.05x to 1.18x between runs. Memory-bound work varied
1.4x to 2.5x. Hot single-book throughput repeats to a few percent. Cold-book gaps under about 30%
are not reliable, and cold-book latency medians moved by up to 2x between runs for identical code.

All timings are nanoseconds per message. Every variant matched the reference model on every
workload in every run.

## Workload

- 128 price levels per book, about 10,000 resting orders per book, books picked with a skewed
  distribution, prices skewed toward the top of book.
- About 5% matches; adds and cancels balance around a target live count; half of cancels hit
  recent orders; warm-up churn of twice the book before timing.
- Three size mixes: `1-lots`, `small` (geometric, up to 20), `large` (40 to 400).
- Two measurements: back-to-back throughput (best, median, worst of 5 interleaved runs) and
  serialised per-message latency (`lfence; rdtsc; lfence`).

## Summary

| Question | Answer | Confidence |
|---|---|---|
| Hot single book | Classic wins by 20 to 40% | High |
| Cold, throughput | Running totals level with classic | Medium |
| Cold, add latency | Level once the tail cache is in | Medium |
| Cold, match latency | Running totals 15 to 40% quicker at 500 books, three runs running | Medium |
| Cold, cancel latency | Cannot be ranked on this VM | Low |
| Memory | Node designs use under half of classic's | High |
| Bitmap variants | None beat running totals; two lose badly on large orders | High |

## Run by run

### Run 1 (`results/run1`, `bench/history/lob_bench1.cpp`)

Single book, classic vs the original 32-lot bitmap. Classic won at 1k to 200k resting orders by 3
to 9 ns. The bitmap won only at 2M one-lot orders (18.1 vs 29.5), which is not a realistic book.
On large orders the bitmap was about 2x slower.

Flaws in this run: the no-op baseline was optimised away, per-message latency was not serialised,
and only one of the promised node layouts was built.

### Run 2 (`results/run2`, `lob_bench2.cpp`)

Many books, 10k orders each, serialised latency, three bitmap layouts (`node32`, `node64h`,
`node64p`). Classic equal or better at 1 to 100 books. At 500 books of 1-lots the bitmap won
throughput (24.7 vs 29.7) and median cancel (48 vs 65) but lost median add (52 to 63 vs 22).
On large orders the bitmap was 1.5x to 2x slower. The three layouts were within noise of each
other: one cache line versus two could not be told apart.

### Run 3 (`results/run3`, `lob_bench3.cpp`)

Added running totals (`rt16`), unit-16 (`bm16`) and unit-256 (`bm256`) bitmaps.

Throughput, best of 5:

| Workload | classic | node32 | rt16 | bm16 | bm256 |
|---|---|---|---|---|---|
| 1 book, 1-lots | 9.5 | 11.3 | 11.7 | 13.9 | 12.5 |
| 1 book, large | 7.5 | 11.2 | 10.3 | 17.3 | 10.7 |
| 100 books, 1-lots | 26.0 | 17.2 | 20.3 | 23.3 | 23.6 |
| 100 books, large | 16.2 | 43.0 | 20.6 | 48.2 | 22.6 |
| 500 books, 1-lots | 39.2 | 34.3 | 42.1 | 48.9 | 42.1 |
| 500 books, large | 28.8 | 49.9 | 31.0 | 55.8 | 32.6 |

- Running totals fix the large-order problem.
- `bm16` does not: it used about four times as many nodes as `bm256` on large orders.
- `bm256` tracks `rt16` on throughput but is never faster.
- `bm16`/`bm256` median cancel was about twice `rt16`'s once the book was cold (about 90 vs 44 at
  100 books) while level on a hot book. Cause unknown; possibly the implementation.

### Run 4 (`results/run4`, `lob_bench4.cpp`)

128-byte versions of every node design, with identities in the node's second line. No measurable
change: 64-byte and 128-byte versions swapped places row to row. Adds stayed slow on every node
design (median 88 to 99 at 500 books of 1-lots, against 40 for classic).

This run also showed that the cold-book latency numbers from run 3 did not repeat (classic's
median cancel on small orders went from 72 to 161).

### Run 5 (`results/run5`, `lob_bench5.cpp`)

Tail cache (`rt16t`, `rt16xt`).

Median add latency:

| Workload | classic | rt16 | rt16t | rt16xt |
|---|---|---|---|---|
| 100 books, 1-lots | 34 | 43 | 33 | 32 |
| 100 books, small | 31 | 42 | 37 | 35 |
| 100 books, large | 33 | 43 | 38 | 35 |
| 500 books, 1-lots | 43 | 77 | 58 | 40 |
| 500 books, small | 47 | 149 | 43 | 41 |
| 500 books, large | 37 | 96 | 43 | 86 |

Adds drew level with classic in most rows (the 86 is an unexplained outlier). The cost: hot-book
throughput got about 13% worse (11.7 to 13.2 on 1-lots), because the cache has to be maintained
on cancels and matches.

Median match latency at 500 books, classic vs rt16, across runs 3, 4 and 5:

| Mix | Run 3 | Run 4 | Run 5 |
|---|---|---|---|
| 1-lots | 163 vs 119 | 173 vs 124 | 143 vs 128 |
| small | 98 vs 87 | 163 vs 97 | 153 vs 106 |
| large | 97 vs 71 | 119 vs 75 | 96 vs 69 |

## Why classic is hard to beat

A classic cancel touches the order, both neighbours and the level, but only the order is a read
the CPU has to wait for. The neighbour updates are writes, which are queued. So classic costs
about one stalled read per message, and so does every node design. A layout cannot beat one. It
can only make that read hit cache more often (smaller footprint) or start it earlier (prefetch).

The same reasoning explains the slow node adds: classic's add only writes to cold memory, while a
node add had to read the tail node first. The tail cache removes that read.

## Ruled out

- The bitmap family as a general design. The original bitmap survives only as a 1-lot niche.
- Beating classic on a hot single book.
- "Cold identity line" as the cause of slow adds. Moving identities into the node did nothing.
- One cache line versus two as a meaningful difference at these sizes.

## Still open

- Whether half the memory turns into fewer misses with a normal-sized L3. This VM's 260 MB L3
  would hide it.
- Cold-book cancel latency ranking.
- Why `bm16`/`bm256` cancels slow down when cold.
- The outlier add latency for `rt16xt` at 500 books, large orders.
- Whether tombstones beat tags plus compress under a realistic cancel mix (not built).

## Corrections made along the way

Kept so they are not repeated.

- Misread the unary encoding as run-length at first. Matt's example string was also one bit off.
- Used "word" for the node. Agreed vocabulary is in `CLAUDE.md`.
- Run 1's no-op was optimised out, latencies were unserialised, and a 2M-order book was tested.
- Claimed five variants were tested when only one was built.
- An early footprint claim ignored the cold identity array.
- Predicted node designs would win cold cancels by touching fewer lines. They did not; writes to
  cold lines are cheap and the count that matters is stalled reads.
- Said a classic cancel "touches four lines against one or two". True, but irrelevant for latency.
- Said after run 3 that classic was clearly ahead on cold latency. Run 4 showed those numbers do
  not repeat.
- Implied that inlining identities would remove a cache miss. It only makes the second line
  adjacent.
- Predicted density (orders per line) would matter. Runs could not separate 16-, 32- and 64-order
  nodes.

## Novelty (not legal advice)

The unary-queue encoding with a tag row was not found in order-book literature. The encoding
itself is known from succinct data structures (Elias-Fano high bits, Golomb-Rice), and
fixed-capacity contiguous nodes and bitmap price ladders exist. So it is a new combination as far
as a non-systematic search could tell, not a proven first. Proprietary engines are invisible.
Running totals are closer to known fixed-slot designs. The Flash One design is patented; avoid
cloning its specific node structure.
