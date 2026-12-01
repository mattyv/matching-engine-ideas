# Findings

Runs 1 to 5 were measured on one machine: a 2-vCPU Intel Xeon VM at 2.3 GHz with AVX-512
(BW, VBMI, VBMI2, VL) and BMI2, g++ 13.3, a 260 MB L3 (far larger than a normal per-core share),
and transparent huge pages not actually granted. No hardware counters were available.

Run 6 was measured on rented bare metal: an AMD Threadripper PRO 7965WX (Zen 4) with a 32 MB L3
per six-core group, huge pages on, and hardware counters. Where the two disagree, run 6 is the
one to believe; the disagreements are listed under Run 6.

**Noise on the VM**: CPU-bound work varied 1.05x to 1.18x between runs. Memory-bound work varied
1.4x to 2.5x. Hot single-book throughput repeats to a few percent. Cold-book gaps under about 30%
are not reliable, and cold-book latency medians moved by up to 2x between runs for identical code.

**Noise on bare metal**: median throughput repeats to 1.5% typically and 10% at worst across four
passes of one binary. Rebuilding the binary with more variants in it moved classic's 500-book
figure by 12% with no change to classic's source, so compare variants within one build.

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
| Hot single book | Classic wins by 30 to 70% (run 6; the VM said 20 to 40%) | High |
| Cold, throughput | Running totals 20 to 40% faster from 200 to 500 books; the VM said level | High |
| Who wins when | Whichever design's hot bytes fit in the L3. See the book-count sweep in run 6 | Medium |
| Cold, add latency | Classic quickest; `rt8t` ties it, `rt16t` is about 3 ns behind | High |
| Cold, match latency | Running totals 14 to 32% quicker at 500 books | High |
| Cold, cancel latency | Running totals about 30% quicker; level once the target is prefetched | High |
| Prefetching the cancel target | Nearly free hot; 25 to 30% less time per message cold, for every design | Medium |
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

### Run 6 (`results/run6`, `bench/lob_bench.cpp`) - bare metal

Rented from Cherry Servers for 92 minutes on 1 Dec 2026.

- **Machine**: AMD Ryzen Threadripper PRO 7965WX, 24 cores, Zen 4. L1d 32 KB, L2 1 MB per core,
  L3 32 MB shared by each group of six cores. Ubuntu 24.04.5, kernel 6.8.0-149, g++ 13.3 with
  `-O2 -march=native` (resolves to `znver4`).
- **Prep** (`scripts/prep_bare_metal.sh`): governor `performance` (driver `amd-pstate-epp`),
  transparent huge pages `always`, pinned to core 23 with its SMT sibling offline, `irqbalance`
  stopped, a background RAID resync throttled. The core was not isolated with `isolcpus`.
- **This is an AMD chip.** The VM was Intel. PDEP and the compress instructions cost differently
  on the two, so the comparison with runs 1 to 5 changes vendor as well as cache size. The run did
  not isolate those instructions.
- **Correctness**: all 14 original variants matched on every workload (126 of 126 rows), and so
  did all 24 after the additions below (216 of 216).

Passes: two as planned (`pass1`, `pass2`, each a full run plus counters), two more with per-type
mean latency (`pass3`, `pass4`), one with huge pages off (`thp_never`), then the experiments
(`exp`, `c16`, `sweep`).

**Throughput**, mean of the four passes' medians:

| Workload | classic | node32 | rt16 | rt16t | bm256 |
|---|---|---|---|---|---|
| 1 book, 1-lots | 6.3 | 7.7 | 8.3 | 9.5 | 8.7 |
| 1 book, small | 5.7 | 8.7 | 8.0 | 9.2 | 8.3 |
| 1 book, large | 5.2 | 7.4 | 7.6 | 8.9 | 8.1 |
| 100 books, 1-lots | 12.9 | 10.0 | 10.4 | 12.8 | 11.2 |
| 100 books, small | 12.5 | 12.2 | 10.0 | 12.5 | 10.5 |
| 100 books, large | 11.8 | 29.2 | 9.3 | 11.8 | 9.9 |
| 500 books, 1-lots | 27.1 | 14.2 | 18.2 | 20.6 | 19.5 |
| 500 books, small | 25.9 | 21.1 | 17.7 | 20.5 | 19.0 |
| 500 books, large | 24.7 | 35.6 | 16.9 | 19.8 | 18.4 |

- Hot single book: classic wins by 31 to 45% over `rt16` and 49 to 70% over `rt16t`.
- 500 books: `rt16` is 31 to 33% faster than classic, `rt16t` 20 to 24%.
- 100 books: `rt16` about 20% faster; `rt16t` level with classic.
- `node32` is the fastest design on 1-lots at 500 books and the slowest on large orders.

**Latency at 500 books**, mean ns per message, net of the `noop` row (add 20.7, cancel 20.4,
match 24.5), passes 3 and 4:

| 500 books | classic | rt16 | rt16t | bm256 |
|---|---|---|---|---|
| 1-lots, add | 13.9 | 23.1 | 17.4 | 22.3 |
| 1-lots, cancel | 59.1 | 40.4 | 43.1 | 46.8 |
| 1-lots, match | 99.9 | 70.6 | 70.7 | 73.4 |
| small, add | 14.1 | 23.4 | 18.8 | 23.4 |
| small, cancel | 58.9 | 39.7 | 43.0 | 46.4 |
| small, match | 74.0 | 63.4 | 63.1 | 61.3 |
| large, add | 14.3 | 24.4 | 18.9 | 25.4 |
| large, cancel | 58.7 | 39.2 | 42.2 | 48.6 |
| large, match | 69.7 | 49.4 | 47.3 | 51.5 |

Classic has the quickest add by 3 to 10 ns. It loses cancels by 27 to 33% and matches by 14 to 32%
against `rt16` and `rt16t`.

**Hardware counters**, per message, after subtracting the `noop` run, mean of two passes. Counted
over the whole process and all three size mixes, so `node32` is inflated by its large-order case:

| Per message | classic | node32 | rt16 | rt16t | bm256 |
|---|---|---|---|---|---|
| 100 books, instructions | 40 | 69 | 67 | 73 | 74 |
| 100 books, cycles | 48 | 77 | 40 | 47 | 43 |
| 100 books, fills from L3 | 1.00 | 1.00 | 0.92 | 0.92 | 1.20 |
| 100 books, fills from DRAM | 0.105 | 0.293 | 0.009 | 0.010 | 0.007 |
| 500 books, instructions | 40 | 68 | 67 | 73 | 74 |
| 500 books, cycles | 101 | 106 | 75 | 81 | 77 |
| 500 books, fills from L3 | 1.22 | 1.59 | 1.69 | 1.67 | 1.98 |
| 500 books, fills from DRAM | 0.550 | 0.493 | 0.113 | 0.116 | 0.144 |

Classic runs the fewest instructions and still takes the most cycles at 500 books, because it
reads from DRAM about five times as often as running totals. AMD has no `LLC-load-misses`; the
DRAM figure is `ls_dmnd_fills_from_sys.dram_io_near` and excludes hardware-prefetch fills.

**Huge pages**:

| 500 books, huge pages on / off | classic | rt16 | rt16t |
|---|---|---|---|
| Throughput, 1-lots | 27.1 / 29.6 | 18.2 / 20.6 | 20.6 / 23.1 |
| Throughput, small | 25.9 / 28.2 | 17.7 / 19.9 | 20.5 / 22.8 |
| Throughput, large | 24.7 / 26.6 | 16.9 / 19.3 | 19.8 / 22.1 |
| Page walks per message | 0 / 1.20 | 0 / 0.64 | 0 / 0.64 |

Off is 8 to 14% slower for every design and the order does not change. One pass only.

**Repeatability**: pass 1 against pass 2 differed by 0.3% typically and 3.9% at worst. Across all
four passes the spread of the median was 1.5% typically and 10.3% at worst.

**Where run 6 disagrees with the VM**

| Question | VM, runs 1 to 5 | Bare metal, run 6 |
|---|---|---|
| Cold throughput, 500 books | Level (39.2 vs 42.1 on 1-lots) | `rt16` 31 to 33% faster |
| Cold add latency | Level once the tail cache is in | Classic 3 to 5 ns quicker than `rt16t` |
| `rt16` add without the tail cache | Two to three times classic (medians 77 to 149 vs 37 to 47) | 1.7 times (means net of harness, 23 vs 14) |
| `bm256` cancel when cold | Twice `rt16` | 16 to 24% slower than `rt16` |
| Run-to-run spread, cold | 1.4x to 2.5x | 1.5% typical |

It agrees on the hot single book (classic wins, by more here), on the cold match advantage, on
memory, and on the bitmap family.

**All eight bitmap variants.** Only `node32` and `bm256` are in the default set. The other six
ran in the all-variant correctness pass only (`results/run6/exp/quick_all.csv`): one pass,
300,000 timed messages. Throughput, quickest in each row in bold:

| Workload | classic | rt16 | node32 | node32x | node64h | node64p | bm16 | bm16x | bm256 | bm256x |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 book, 1-lots | **5.9** | 8.5 | 7.7 | 8.4 | 8.8 | 12.6 | 10.5 | 10.4 | 8.6 | 8.9 |
| 1 book, large | **4.8** | 7.8 | 7.8 | 8.2 | 8.4 | 10.0 | 12.9 | 13.0 | 8.2 | 8.5 |
| 100 books, 1-lots | 12.1 | 10.5 | **10.1** | 10.9 | 11.7 | 16.6 | 13.8 | 13.2 | 11.1 | 11.1 |
| 100 books, large | 10.7 | **9.2** | 29.3 | 30.2 | 33.0 | 36.7 | 25.4 | 25.9 | 9.9 | 9.8 |
| 500 books, 1-lots | 24.8 | 18.5 | **13.6** | 18.8 | 16.4 | 19.9 | 21.6 | 25.1 | 19.4 | 21.5 |
| 500 books, small | 23.0 | **17.7** | 21.1 | 21.2 | 20.3 | 23.0 | 21.6 | 25.3 | 19.0 | 21.4 |
| 500 books, large | 21.6 | **17.3** | 35.8 | 35.0 | 37.4 | 46.1 | 34.9 | 35.1 | 18.5 | 21.0 |
| MB at 500 books, 1-lots | 160 | 70 | 53 | 70 | 51 | 45 | 59 | 70 | 63 | 70 |
| MB at 500 books, large | 160 | 76 | 960 | 640 | 1852 | 1543 | 350 | 280 | 68 | 76 |

`node32` is the fastest design measured on 1-lots at 500 books. On large orders every unary
bitmap is 1.6 to 2.1 times slower than classic and uses 4 to 12 times its memory. `bm256` tracks
`rt16` and never beats it. The 128-byte versions are no better. None was given a prefetch version
or run in the sweep. Untested and possibly worth a look for 1-lot flow: `node32+pfc`.

#### Experiments on the same machine

Built and measured after the planned passes. Layouts are in `docs/design.md`.

At 500 books, 1-lots; throughput is the median, latencies are means net of `noop`, mean of two
passes (`results/run6/exp`, `classic16` rows from `results/run6/c16`):

| Variant | Throughput | Add | Cancel | Match | MB |
|---|---|---|---|---|---|
| classic | 23.9 | 12.9 | 59.4 | 96.6 | 160 |
| classic16 | 24.0 | 13.3 | 55.8 | 121.6 | 100 |
| rt16 | 18.9 | 22.3 | 42.6 | 68.6 | 72 |
| rt16t | 21.2 | 15.4 | 46.6 | 66.7 | 72 |
| rt8 | 19.3 | 20.8 | 51.4 | 71.0 | 94 |
| rt8t | 20.4 | 13.4 | 50.2 | 75.4 | 94 |
| classic+pfc | 17.4 | 13.9 | 12.5 | 99.0 | 160 |
| classic16+pfc | 17.7 | 14.3 | 13.0 | 110.4 | 100 |
| rt16+pfc | 14.1 | 22.5 | 13.0 | 67.6 | 72 |
| rt16t+pfc | 15.2 | 18.3 | 15.6 | 70.6 | 72 |
| rt8+pfc | 14.8 | 22.3 | 11.5 | 74.6 | 94 |
| rt8t+pfc | 14.5 | 13.8 | 12.1 | 76.1 | 94 |
| classic+pf | 22.6 | 13.2 | 15.9 | 93.0 | 160 |
| rt16+pf | 19.0 | 16.1 | 18.6 | 64.2 | 72 |
| rt8+pf | 19.5 | 14.7 | 15.7 | 69.6 | 94 |

Classic reads 23.9 here against 27.1 in the first table. Its source did not change; the binary
did. So `rt16`'s lead at 500 books is 21% in this build and 33% in the first one.

Hot single book, 1-lots, throughput: classic 5.8, classic16 6.0, classic+pfc 6.1, rt8 7.8,
rt8t 8.4, rt8t+pfc 8.3, rt16 8.6, rt16t 9.4, classic+pf 13.5.

What each experiment showed:

- **One-line tombstone node (`rt8`, `rt8t`)**. Quicker than `rt16` on a hot book (7.8 vs 8.6) and
  slightly slower cold (19.3 vs 18.9), because it needs 2.6 times as many nodes. `rt8t` is the
  first node design to tie classic on cold add latency (13.4 vs 12.9).
- **Branch in the tail cache**. Updating the cache on cancel with a branch on "was that the tail
  node" cost `rt8t` about 2 ns per message at 500 books (22.5, then 20.5 without the branch).
  `rt16t` still has that branch.
- **Light prefetch (`+pfc`)**. One prefetch of a cancel's target, 8 messages ahead, no branch.
  Costs 0.3 ns or less on a hot book. At 500 books it takes classic from 23.9 to 17.4 and `rt16`
  from 18.9 to 14.1, and brings every design's cancel to 11 to 16 ns. With it, `rt8t` equals
  classic on add and cancel and is 17% ahead on throughput and 23% on matches.
- **Two-stage prefetch (`+pf`)**. Helps latency and matches, but costs about 8 ns per message on a
  hot book and gives back most of the throughput gain. Not worth it for throughput.
- **16-byte classic order (`classic16`)**. Identical to classic on a hot book. Fastest of
  everything at 100 books (9.1 against 12.3 for classic and 11.0 for `rt16`). No better than
  classic at 500 books, and slower on matches because the identity is now a second line.
- **Whole-row vector stores on add** (to help store forwarding into the cancel's vector load).
  No effect. Removed.

Book-count sweep, throughput on 1-lots. The 50, 200, 300 and 1,000 rows are one pass
(`results/run6/sweep`); the 1, 100 and 500 rows are the mean of two passes of the same binary
(`results/run6/c16`):

| Books | classic | classic16 | rt16 | rt8t | classic16+pfc | rt16+pfc | rt8t+pfc |
|---|---|---|---|---|---|---|---|
| 1 | 6.0 | 6.0 | 9.0 | 8.5 | 6.3 | 9.0 | 8.6 |
| 50 | 8.1 | 8.3 | 10.3 | 9.7 | 7.9 | 10.3 | 9.6 |
| 100 | 12.3 | 9.1 | 11.0 | 10.5 | 8.4 | 11.1 | 10.2 |
| 200 | 20.4 | 17.0 | 12.1 | 15.0 | 14.0 | 12.5 | 12.1 |
| 300 | 22.6 | 21.3 | 14.2 | 17.8 | 16.6 | 13.1 | 13.4 |
| 500 | 24.1 | 24.0 | 18.6 | 20.3 | 17.7 | 14.5 | 14.3 |
| 1000 | 25.7 | 25.8 | 24.0 | 22.1 | 19.4 | 18.4 | 15.8 |

Interpretation, not measurement: the winner at each size is the design whose hot lines fit in the
32 MB L3. Classic fits up to about 50 books, `classic16` to about 100, `rt16` (whose node lines
are half its 72 MB) to roughly 300. At 1,000 books nothing fits and the designs converge to
within 15% without prefetch. So the cold-book win is about hot bytes per order, as measured at
500 books: about 7 for `rt16`, 16 for `classic16`, 32 for classic.

**Footprint is not a fixed property of the node designs.** Hot bytes per live order, from peak
node counts on 1-lots:

| Books | classic | classic16 | rt16 (node line) | rt8 |
|---|---|---|---|---|
| 1 | 32 | 16 | 16.7 | 31.0 |
| 100 | 32 | 16 | 8.3 | 22.3 |
| 500 | 32 | 16 | 7.2 | 18.8 |

On the single book, which gets all the churn, `rt16` needs as many hot bytes per order as
`classic16`. Only the tail node takes new orders, so every other node just empties until it is
freed. With many books the churn is spread thin and most nodes are still fairly full. Inference,
not measured: a long-running engine would drift toward the single-book figure on every active
book, and the node designs' cold-book lead in this run would shrink with it. The benchmark needs
a run where every book is churned to a steady state before that lead is trusted.

Hot-book counters from an ad hoc `perf stat` (1 book, not saved to `results/`), per message net
of `noop`: classic 33 instructions, 14 cycles, 0.13 branch misses; `rt8` 53, 24, 0.36; `rt16` 70,
29, 0.24. The extra branch misses sit at node boundaries: starting a node on add and freeing one
on cancel.

**Surprises**

- The tail cache costs more than it buys on this machine: `rt16t` is 12 to 28% slower than `rt16`
  on throughput everywhere, for 3 to 7 ns off a cold add.
- RDTSC ticks in 10 ns steps on this chip, so every latency median came out as 20, 30, 40.
  The benchmark now also reports per-type mean latency (`add_mean`, `cancel_mean`, `match_mean`).
- The benchmark's memory-noise probe chases pointers through a 32 MB array, exactly this L3's
  size, so it reads 10 to 28 ns depending on what else is cached. It is not a noise measure here.
- Node fill depends on how churned the books are. From the peak node counts, `rt16` holds 3.8
  live orders per 16-slot node on the single book, 7.7 at 100 books and 8.9 at 500. See
  "Footprint is not a fixed property" below.
- `__builtin_prefetch` compiled to nothing in this file under g++ 13.3; `_mm_prefetch` works.
  Cause not found. Check the disassembly when adding prefetches.

**Measured, and not**

Everything in the tables is measured, on one machine and one core. That footprint is the cause of
the cold win is an inference from the counters and the sweep; no run varied footprint alone. The
prefetch results use a recorded message stream in which every future handle is known, which is
kinder than a real feed. Intel bare metal and a second core sharing the L3 are untested.

## Why classic is hard to beat

A classic cancel touches the order, both neighbours and the level, but only the order is a read
the CPU has to wait for. The neighbour updates are writes, which are queued. So classic costs
about one stalled read per message, and so does every node design. A layout cannot beat one. It
can only make that read hit cache more often (smaller footprint) or start it earlier (prefetch).

The same reasoning explains the slow node adds: classic's add only writes to cold memory, while a
node add had to read the tail node first. The tail cache removes that read.

## Ruled out

- The bitmap family as a general design. The original bitmap survives only as a 1-lot niche.
- Beating classic on a hot single book. Run 6 widened the gap and put it down to instruction
  count and branch misses at node boundaries.
- A smaller classic order as a way to match the node designs at 500 books (`classic16`, run 6).
- Whole-row vector stores on add as a fix for the hot-book gap (run 6).
- "Cold identity line" as the cause of slow adds. Moving identities into the node did nothing.
- One cache line versus two as a meaningful difference at these sizes.

## Answered by run 6

- Half the memory does turn into fewer misses with a normal-sized L3: 0.55 against 0.11 DRAM
  reads per message at 500 books.
- Cold cancel latency ranking at 500 books: `rt16`, `rt16t`, `bm256`, classic.
- `bm16`/`bm256` cancels slowing down when cold: the 2x gap did not reproduce. Probably a VM
  artefact.
- Tombstones against tags plus compress: built as `rt8`. Better hot, slightly worse cold, on this
  workload's cancel mix.
- Huge pages do not change the ordering.

## Still open

- The outlier add latency for `rt16xt` at 500 books, large orders. Not tested in run 6.
- How far node fill falls when every book is churned to a steady state, and what that does to the
  cold-book lead.
- Whether packing the nodes, or a design whose slots are reused, keeps the hot lines inside the
  L3 regardless of churn.
- Whether the prefetch gains survive a real feed, where the handle is only known after an ID
  lookup.
- The same comparison on Intel bare metal.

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
- Reported from the VM that running totals were level with classic when cold and that the tail
  cache made adds level. Bare metal showed running totals clearly ahead and classic still ahead
  on adds.
- Guessed in run 6 that narrow stores followed by a wide load were behind the hot-book gap. A
  vector-store version measured no different.
- Said in the run 6 write-ups that `rt16` "averages 3.8 live orders in a 16-slot node". That is
  the single-book figure; at 500 books it is 8.9. The 36 MB of hot lines at 500 books comes from
  the 8.9.
- The first run 6 summary said "a third faster at 500 books". That was one build; a later build
  of the same source put it at 21%.

## Novelty (not legal advice)

The unary-queue encoding with a tag row was not found in order-book literature. The encoding
itself is known from succinct data structures (Elias-Fano high bits, Golomb-Rice), and
fixed-capacity contiguous nodes and bitmap price ladders exist. So it is a new combination as far
as a non-systematic search could tell, not a proven first. Proprietary engines are invisible.
Running totals are closer to known fixed-slot designs. The Flash One design is patented; avoid
cloning its specific node structure.
