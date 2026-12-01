# matching-engine-ideas

Matt's exploration of faster order-book queue layouts for an exchange matching engine on x86.
It started as a thought experiment (a price level's FIFO queue stored as a unary bitmap) and
became a benchmark study. This file is the brief for anyone picking the work up cold.

Read `docs/findings.md` before proposing anything: several plausible ideas have already been
tested and ruled out, and a few early claims were wrong and later corrected.

## Where things are

| Path | What |
|---|---|
| `bench/lob_bench.cpp` | The benchmark. All 14 variants, one file. |
| `bench/history/` | Earlier versions (1 to 5), kept so old results can be reproduced. |
| `results/run1` to `run5` | CSV and raw output of every run so far. |
| `scripts/run_perf.sh` | Runs each variant under `perf stat` (written, not yet run on real hardware). |
| `docs/design.md` | Every layout, with byte-level structs. |
| `docs/findings.md` | What each run showed, what is ruled out, what was corrected. |
| `docs/next-steps.md` | The plan from here. |
| `docs/references.md` | Papers and projects looked at. |

## Build and run

```
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench
./lob_bench 1 100 500 csv=out.csv        # book counts; default variants
./lob_bench 100 only=classic,rt16t       # chosen variants
./lob_bench 100 only=all                 # all 14
```

Options: `per=N` orders per book (default 10000), `timed=N` timed messages (default 2000000),
`csv=FILE`, `only=LIST|all`. The node variants need AVX-512 (BW, VL, VBMI2) and BMI2.
A full `1 100 500` run of the default set takes about five minutes.

## Vocabulary (agreed with Matt, use these words)

- **Node**: one 64-byte (or 128-byte) block holding a run of orders at one price level.
  Do not call this a "word"; that caused confusion.
- **Bitmap**: the real 64-bit (or 32-bit) machine word inside a node.
- **Slot**: an order's position inside a node (1st, 2nd, ...).
- **Row**: an array inside the node with one entry per order, in queue order.
- **Tag**: a small fixed number an order gets when it joins a node. Stored in a tag row.
  The handle is (node, tag), so orders can shuffle down without their handle changing.
- **Leftover**: the remainder of an order's size after whole units go in the bitmap.
- **Running totals**: a row holding the cumulative size up to and including each order.
- **Tombstone**: a cancelled slot left in place with zero size, rather than closing the gap.
- **Tail cache**: the tail node's state copied into the level entry so an add need not read the node.
- **Classic**: the baseline. Price ladder plus an intrusive doubly linked list of 32-byte orders.

## Variant names in the code

| Name | Design |
|---|---|
| `noop` | Harness floor |
| `classic` | Baseline linked list |
| `node32`, `node32x` | Matt's original unary bitmap, 32 lots per node (`x` = 128-byte node, identities inline) |
| `node64h`, `node64p` | 64-lot bitmap in two lines / in one line with 6-bit packed tags |
| `bm16`, `bm16x` | Bitmap counting in units of 16, 4-bit leftovers |
| `bm256`, `bm256x` | Bitmap counting in units of 256, byte leftovers |
| `rt16`, `rt16x` | Running totals (u16) plus tags |
| `rt16t`, `rt16xt` | Running totals plus the tail cache |

## Rules learned the hard way

- Every variant must match the reference model (fill checksum and total resting lots) on every
  workload before any timing is believed. The harness prints `OK` or `MISMATCH` per row.
- On a VM, memory-bound timings vary 1.4x to 2x between runs. Treat cold-book gaps under about
  30% as noise. Hot single-book throughput is repeatable to a few percent.
- Run variants interleaved and report min, median and max, not a single number.
- Latency must be measured serialised (`lfence; rdtsc; lfence`), and it tells a different story
  from back-to-back throughput. Report both.
- Keep books realistic: about 10,000 resting orders per book. A 2M-order single book is not real.
- A write to a cold cache line is cheap (the CPU queues it). A read of one stalls. Count stalled
  reads per message, not lines touched. Getting this wrong produced a bad prediction.
- Say plainly when something is untested or a guess.

## How Matt likes answers

Concise and punchy. He is a C++ / low-latency engineer with about 20 years in trading systems, so
engineering detail is welcome, but explain new encodings with a small worked example before
naming them. When he says "diagram time", draw it.

## State of play (1 Dec 2026)

Classic wins a hot single book by 20 to 40%. When the book is cold, running totals with the tail
cache are level with classic on throughput and on adds, use under half the memory, and looked 15
to 40% quicker on matches at 500 books in three runs. The bitmap variants are ruled out as a
general design. The sandbox VM cannot resolve the remaining cold-book questions; the next step is
a bare-metal x86 run with hardware counters. See `docs/next-steps.md`.
