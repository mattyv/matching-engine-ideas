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
| Churn | Five times the churn halves the node designs' cold lead; classic is unaffected (run 7) | Medium |
| Merging nodes | Holds memory flat under churn but needs an ID table that costs more than it saves (run 8) | High |
| ID-to-location table | Costs classic 12 ns per message at 500 books, 6 with prefetch (run 8) | Medium |
| Chunk-and-offset bitmap | Correct and dense; slower than `bm256` and `rt16` (run 8) | Medium |
| What drives latency | Queue position and orders swept, not order size (run 7) | High |
| Match tail | Classic's p99 is about five times the contiguous designs' at 500 books (run 7) | Medium |
| Memory | Node designs use under half of classic's at default churn; the gap closes with churn | High |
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

### Run 7 (`results/run7`) - bins, mixed sizes, churn, Google Benchmark

Same machine and prep as run 6, rented for 57 minutes later the same day (one billed hour).
All 28 variants matched the reference on all four size mixes (224 of 224 rows).

New in the benchmark:

- **`mixed` size mix.** Assumed, not fitted: half the orders are 1 lot, sizes cluster on round
  numbers, 2% are 200 to 1,000 lots. Median 1, mean about 20.
- **Latency bins** (`FILE.bins.csv`): mean, p50 and p99 by message type, order size, price depth
  and queue position.
- **`churn=`** option, and `+pfc` versions of `node32` and `bm256`.
- **`bench/lob_gbench.cpp`**: a Google Benchmark front end for the replay.

**Throughput on the mixed sizes**, median ns per message, mean of two passes:

| Workload | classic | classic16 | node32 | bm256 | rt16 | rt16t | rt8t |
|---|---|---|---|---|---|---|---|
| 1 book, mixed | 5.3 | 5.2 | 10.1 | 8.4 | 7.9 | 9.3 | 8.3 |
| 1 book, mixed, +pfc | 5.4 | 5.5 | 9.6 | 8.7 | 8.0 | 9.3 | 8.1 |
| 100 books, mixed | 12.0 | 8.4 | 15.5 | 10.5 | 10.0 | 12.1 | 10.1 |
| 100 books, mixed, +pfc | 10.5 | 7.9 | 13.9 | 10.6 | 10.2 | 11.3 | 9.9 |
| 500 books, mixed | 24.9 | 24.2 | 24.7 | 19.3 | 17.4 | 20.0 | 20.1 |
| 500 books, mixed, +pfc | 18.1 | 18.2 | 19.3 | 14.2 | 13.5 | 14.5 | 14.2 |

`node32` falls away on mixed sizes, as expected. `bm256` and `rt16` keep their lead at 500 books.
Pass 1 and pass 2 differed by 0.6% typically and 7.0% at worst.

**Order size does not matter.** At 500 books on mixed sizes, mean add and cancel latency is the
same to within 1 ns across all five size bins for classic, `classic16`, `bm256`, `rt16` and
`rt8t`. Only `node32` varies with size.

**Queue position does.** Mean cancel latency, ns net of harness, 500 books, mixed:

| Position | Share | classic | classic16 | node32 | bm256 | rt16 | rt8t | classic+pfc | rt16+pfc | rt8t+pfc |
|---|---|---|---|---|---|---|---|---|---|---|
| oldest | 4% | 35 | 34 | 43 | 43 | 37 | 33 | 15 | 20 | 17 |
| front half | 22% | 106 | 97 | 112 | 103 | 90 | 101 | 14 | 14 | 14 |
| back half | 30% | 93 | 87 | 77 | 53 | 47 | 73 | 14 | 14 | 13 |
| newest | 44% | 19 | 20 | 20 | 21 | 18 | 16 | 12 | 13 | 12 |

The newest order is cheap for everyone because its line is still cached. With the target
prefetched, position stops mattering. "Front half" and "back half" are approximate: they split
the level's span of arrival numbers, not its count of live orders.

**Matches depend on orders touched.** Mean ns net of harness, 500 books, mixed:

| Orders touched | Share | classic | classic16 | node32 | bm256 | rt16 | rt8t |
|---|---|---|---|---|---|---|---|
| 1 | 60% | 28 | 29 | 38 | 33 | 38 | 32 |
| 2-3 | 25% | 58 | 63 | 73 | 63 | 64 | 58 |
| 4-7 | 9% | 134 | 145 | 128 | 97 | 98 | 106 |
| 8+ | 6% | 1292 | 1277 | 570 | 286 | 297 | 507 |

Classic is quickest when one order is touched and four to five times slower than `bm256` and
`rt16` on a sweep of eight or more. On a hot single book the same shape is there but mild
(8+ orders: classic 130, `rt16` 89).

**Percentiles**, raw ns including about 21 of harness, pass 1 only:

| 500 books, mixed | Add p50 / p99 | Cancel p50 / p99 | Match p50 / p99 |
|---|---|---|---|
| classic | 30 / 100 | 50 / 240 | 60 / 2454 |
| classic+pfc | 30 / 100 | 30 / 100 | 60 / 2474 |
| rt16 | 40 / 140 | 40 / 220 | 70 / 501 |
| rt16+pfc | 50 / 130 | 30 / 50 | 70 / 511 |
| bm256 | 40 / 110 | 50 / 240 | 70 / 481 |
| bm256+pfc | 50 / 140 | 30 / 60 | 70 / 501 |
| rt8t | 40 / 50 | 40 / 230 | 60 / 881 |
| rt8t+pfc | 40 / 50 | 30 / 50 | 60 / 871 |

Medians are close; the 99th percentiles are not. Classic's match p99 is about five times
`rt16`'s, and the cancel prefetch takes cancel p99 from 220 to 240 down to 50 to 100.

**Churn test.** Throughput at 500 books, default churn (two passes) against `churn=10`, five
times the default (one pass):

| 500 books, default → 5x churn | classic | classic16 | node32 | bm256 | rt16 | rt8t | classic+pfc | rt16+pfc | rt8t+pfc |
|---|---|---|---|---|---|---|---|---|---|
| 1-lots | 24.4 → 23.3 | 23.7 → 22.7 | 14.5 → 16.8 | 20.1 → 22.9 | 18.6 → 21.2 | 20.6 → 22.5 | 17.7 → 16.3 | 14.5 → 15.4 | 14.7 → 15.8 |
| small | 23.1 → 22.6 | 22.4 → 22.2 | 21.6 → 22.9 | 19.4 → 22.5 | 17.8 → 20.5 | 20.0 → 22.2 | 16.2 → 15.4 | 13.8 → 15.1 | 13.9 → 15.3 |
| large | 21.4 → 21.3 | 21.1 → 20.9 | 35.7 → 34.6 | 18.6 → 22.0 | 17.3 → 19.9 | 19.3 → 21.7 | 14.8 → 14.4 | 12.7 → 14.1 | 12.9 → 14.0 |
| mixed | 24.9 → 24.0 | 24.2 → 23.4 | 24.7 → 25.8 | 19.3 → 22.3 | 17.4 → 20.4 | 20.1 → 22.3 | 18.1 → 17.2 | 13.5 → 15.1 | 14.2 → 14.9 |

| 500 books, mixed | Orders per node | after 5x churn | MB | after 5x churn |
|---|---|---|---|---|
| classic | 1.00 | 1.00 | 160 | 160 |
| classic16 | 1.00 | 1.00 | 100 | 100 |
| bm256 | 10.70 | 6.15 | 67 | 117 |
| rt16 | 8.55 | 5.12 | 75 | 125 |
| rt8t | 3.24 | 2.27 | 99 | 141 |
| node32 | 3.24 | 2.54 | 296 | 378 |

`rt16`'s lead over classic on mixed sizes goes from 30% to 15%, and with prefetch on both from
25% to 12%. Classic gets slightly faster. This confirms the inference at the end of
run 6: node fill, and with it the cold-book lead, falls as books age. Where it settles was not
measured. The single book's 3.8 orders per node suggests it has further to fall.

**Google Benchmark.** Warm-up, five repetitions in random order, six counters over the timed
messages only. Against our harness its throughput differs by -1.2% typically (-6.3% to
+2.1%), and its repetitions vary by 0.44% typically (8.3% at worst). Per message, net of `noop`:

| 500 books, mixed | gbench ns | ours ns | Instr. | Cycles | Branch misses | DRAM reads | Prefetched from DRAM |
|---|---|---|---|---|---|---|---|
| classic | 24.67 | 24.9 | 35 | 104 | 0.33 | 0.629 | 0.000 |
| classic+pfc | 18.45 | 18.1 | 42 | 74 | 0.34 | 0.464 | 0.178 |
| bm256 | 19.10 | 19.3 | 78 | 77 | 0.21 | 0.175 | 0.000 |
| bm256+pfc | 14.19 | 14.2 | 86 | 53 | 0.21 | 0.040 | 0.068 |
| rt16 | 17.75 | 17.4 | 70 | 71 | 0.23 | 0.125 | 0.000 |
| rt16+pfc | 13.22 | 13.5 | 78 | 49 | 0.23 | 0.028 | 0.095 |
| rt8t | 19.21 | 20.1 | 58 | 77 | 0.53 | 0.208 | 0.000 |
| rt8t+pfc | 13.84 | 14.2 | 65 | 52 | 0.53 | 0.070 | 0.146 |
| node32 | 24.15 | 24.7 | 69 | 101 | 0.48 | 0.329 | 0.000 |

On the hot single book (mixed sizes): classic 35 instructions, 10 cycles, 0.09 branch misses;
`rt16` 69, 22, 0.20; `rt8t` 56, 23, 0.34; `rt16t` 73, 30, 0.36. These replace the ad hoc
figures quoted in run 6. The tail cache's extra branch misses show up directly (`rt16t` against
`rt16`). The prefetch costs about 8 instructions per message.

Notes: Ubuntu's `libbenchmark-dev` has no perf-counter support, so the library was built from
source with libpfm (`scripts/run7_gbench.sh`). libpfm's event names differ from `perf`'s. The
library prints `ns_per_msg` with an "s" suffix; the number is nanoseconds.

**Not measured**: latency at a fixed arrival rate or under bursts, p99.9 and max, modifies, an
order-ID lookup in the path, and more than one level of extra churn.

### Run 8 (`results/run8`) - merging, the chunk-and-offset bitmap, and what the ID table costs

Same machine and prep as runs 6 and 7, rented for about 100 minutes on 2 Dec 2026. All 40
variants matched the reference on all four size mixes (320 of 320 rows). The new variants were
written without being runnable locally; that check is what establishes they are correct.

New variants (layouts in `docs/design.md`):

- **`bm256m`, `rt16m`**: when a cancel leaves a node half empty or less and it fits with a
  neighbour at the same level, the two are poured together. A moved order gets a new node and
  tag, so these keep an ID-to-location table; add returns the order id and cancel reads the table
  first.
- **`bm256q`, `rt16q`, `ck8q`**: the same with a calmer trigger. A node tries to merge only when
  its count hits exactly a half, a quarter or an eighth.
- **`classicm`**: classic with the same table and no merging. The control.
- **`ck8`, `ck8m`**: Matt's chunk-and-offset bitmap, without and with merging.

**Throughput**, median ns per message, one pass, all from one build (`results/run8/quiet`):

| Mixed sizes | classic | classicm | bm256 | bm256m | bm256q | rt16 | rt16m | rt16q | ck8 | ck8m | ck8q |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 book | 5.1 | 5.7 | 8.4 | 10.6 | 10.6 | 7.9 | 9.8 | 9.9 | 13.3 | 26.6 | 19.3 |
| 100 books | 11.8 | 22.6 | 10.6 | 18.5 | 16.7 | 9.9 | 16.8 | 17.5 | 16.2 | 34.8 | 24.8 |
| 500 books | 24.6 | 36.9 | 19.1 | 38.3 | 38.3 | 17.6 | 36.9 | 36.9 | 25.3 | 57.8 | 46.9 |
| 500 books, 5x churn | 23.7 | 36.1 | 22.1 | 37.9 | 38.1 | 20.2 | 37.3 | 37.7 | 28.0 | 57.1 | 46.6 |

| Mixed sizes, with prefetch | classic+pfc | classicm+pfc | bm256+pfc | bm256q+pfc | rt16+pfc | rt16q+pfc | ck8+pfc | ck8q+pfc |
|---|---|---|---|---|---|---|---|---|
| 1 book | 5.4 | 5.8 | 8.4 | 9.9 | 8.0 | 9.9 | 13.4 | 18.9 |
| 100 books | 10.4 | 16.1 | 10.3 | 14.0 | 10.0 | 14.8 | 15.5 | 21.9 |
| 500 books | 18.0 | 24.0 | 14.0 | 24.0 | 13.4 | 24.5 | 19.3 | 30.7 |
| 500 books, 5x churn | 17.0 | 23.1 | 15.7 | 23.5 | 14.7 | 24.1 | 20.0 | 29.6 |

Two passes of the main set differed by 0.4% typically and 7.5% at worst; the two builds agree to
1.0% typically.

**Memory and node fill:**

| 500 books, mixed | bm256 | bm256m | bm256q | rt16 | rt16m | rt16q | ck8 | ck8m | ck8q |
|---|---|---|---|---|---|---|---|---|---|
| MB, normal churn | 67 | 53 | 54 | 75 | 58 | 59 | 71 | 53 | 57 |
| MB, 5x churn | 117 | 53 | 55 | 125 | 58 | 60 | 127 | 53 | 57 |
| Orders per node, normal | 10.7 | 13.6 | 13.2 | 8.6 | 11.1 | 10.8 | 11.3 | 15.0 | 14.1 |
| Orders per node, 5x churn | 6.2 | 13.6 | 13.2 | 5.1 | 11.1 | 10.8 | 6.3 | 15.0 | 14.1 |

Merging holds memory and fill flat under five times the churn, where the unmerged designs nearly
double. `bench/bitmap_sim.cpp` predicted the merged node counts to within a few percent before
the server was rented.

**Latency:**

| 500 books, mixed, mean ns net of harness | Add | Cancel | Match |
|---|---|---|---|
| classic | 14.6 | 60.5 | 119.9 |
| classicm | 14.6 | 112.7 | 124.1 |
| classic+pfc | 15.5 | 13.7 | 122.2 |
| classicm+pfc | 16.1 | 15.8 | 126.0 |
| bm256 | 23.2 | 50.6 | 58.6 |
| bm256q | 25.8 | 110.9 | 60.9 |
| bm256+pfc | 24.0 | 16.5 | 59.9 |
| bm256q+pfc | 27.7 | 27.3 | 61.9 |
| rt16 | 23.6 | 41.3 | 64.3 |
| rt16q | 28.4 | 104.0 | 66.2 |
| ck8 | 25.1 | 51.8 | 59.5 |
| ck8q | 28.3 | 123.1 | 60.7 |

**Counters** (whole process, all four mixes, net of `noop`):

| Per message, 500 books | Instructions | Cycles | Fills from L3 | Reads from DRAM |
|---|---|---|---|---|
| classic | 33 | 95 | 1.21 | 0.55 |
| classicm | 36 | 145 | 1.30 | 0.74 |
| bm256 | 74 | 77 | 1.98 | 0.14 |
| bm256m | 85 | 149 | 2.20 | 0.41 |
| rt16m | 78 | 149 | 1.92 | 0.38 |
| ck8 | 85 | 100 | 1.96 | 0.18 |
| ck8m | 195 | 262 | 2.23 | 0.51 |

What it shows:

- **The ID table is the cost, not the merging.** Classic goes from 24.6 to 36.9 at 500 books
  just from the table, and its mean cancel from 60 to 113 ns: one more cold read, in series
  with the read of the order. The merging designs land in the same place as `classicm`.
- **Merging loses even under churn.** At five times the churn `bm256` runs 22.1 unmerged and
  38.1 merged; `rt16` 20.2 and 37.7. Halving the memory did not buy the table back.
- **The calmer trigger makes no difference to `bm256` and `rt16`** at 500 books, and takes `ck8`
  from 57.8 to 46.9. The model (after it was taught to count failed attempts) says about nine
  eager attempts in ten fail; the calmer rule halves the attempts for about 5% of the fill.
- **Prefetch hides the table for classic** (cancel 14 against 16 ns) **and only partly for the
  node designs** (16 against 27). The prefetch of the node can only start once the table
  entry has arrived.
- **The plain node designs keep a smaller lead under churn**: `rt16` over classic by 15%
  without prefetch and 14% with it; `bm256` by 7% and 7%.
- **`ck8` is correct and dense but slow.** Most orders per node of the three, level with classic
  on throughput at 500 books, behind `bm256` and `rt16`, about 85 instructions per message.
- **On a hot book merging is pure overhead**: `bm256` 8.4, `bm256q` 10.6; classic 5.1.

Caveats: the table here has an entry for every order ever added (about 68 MB at 500 books), so
nearly every lookup misses. A table sized to live orders would be about 20 MB and cheaper; that
was not tested. The churn and calmer-rule figures are one pass. One extra churn level only.

Billing note: Cherry's usage figure doubled some hours after runs 6 and 7 ($5.88 became $11.76
with nothing running). Not explained. Budget on about $4 per server-hour until it is.

## Run 9: everything with an ID table (2 Dec 2026)

Matt's point: a client names an order by an ID, so every engine needs an ID-to-location table,
classic included. That makes the fair comparison "everything with the table", not merged nodes
against table-free ones. Same machine as runs 6 to 8. New code: `bm256t` (tail cache for
`bm256`), `bm256tq` and `rt16tq` (tail cache with table and calmer merging), `bm256i` and `rt16i`
(table, no merging), `bm256d` and `rt16d` (deferred merging: at the trigger, prefetch the
neighbours and merge eight cancels later), and `table=live` (table entries reused, so the table is
sized to live orders). All 60 variants matched the reference with both table sizes (960 of 960
rows). One pass per figure. Web report: https://claude.ai/artifact/7YY6hK7zEzZEhSthBE96XP

Measured, 500 books, mixed sizes, `table=live`. Throughput is median ns per message net of `noop`;
add, cancel and match are mean ns net of timer overhead; p99 is raw.

| | ns/msg | Add | Cancel | Match | Cancel p99 | Match p99 | MB |
|---|---|---|---|---|---|---|---|
| `classicm` | 33.5 | 16.4 | 106.6 | 138.7 | 350 | 2634 | 160 |
| `bm256i` | 28.1 | 27.3 | 94.0 | 65.2 | 350 | 561 | 67 |
| `rt16i` | 26.1 | 28.3 | 86.7 | 70.9 | 330 | 571 | 75 |
| `bm256q` | 34.4 | 29.2 | 109.5 | 65.5 | 531 | 511 | 54 |
| `rt16q` | 34.3 | 33.5 | 101.3 | 72.0 | 531 | 541 | 59 |
| `bm256d` | 32.9 | 31.5 | 99.7 | 65.2 | 360 | 511 | 54 |
| `rt16d` | 32.8 | 32.8 | 93.3 | 69.8 | 340 | 541 | 59 |
| `bm256tq` | 36.7 | 17.4 | 112.5 | 67.5 | 531 | 521 | 54 |
| `rt16tq` | 33.8 | 17.5 | 103.8 | 70.9 | 531 | 541 | 59 |
| `classicm+pfc` | 21.4 | 17.8 | 16.6 | 132.9 | 120 | 2634 | 160 |
| `bm256q+pfc` | 22.6 | 32.4 | 29.7 | 67.6 | 381 | 511 | 54 |
| `rt16q+pfc` | 23.5 | 33.3 | 31.2 | 73.4 | 381 | 541 | 59 |
| `bm256d+pfc` | 21.3 | 31.0 | 24.3 | 66.6 | 240 | 511 | 54 |
| `rt16d+pfc` | 21.5 | 33.8 | 23.9 | 70.7 | 200 | 541 | 59 |
| `bm256tq+pfc` | 22.8 | 18.9 | 31.9 | 69.3 | 381 | 521 | 54 |
| `rt16tq+pfc` | 22.2 | 21.8 | 33.1 | 68.2 | 381 | 541 | 59 |

Without the table, same build: `classic` 21.9, `bm256` 16.0, `bm256t` 18.0, `rt16` 14.5, `rt16tb`
15.1; with prefetch `classic+pfc` 15.1, `bm256+pfc` 11.0, `rt16+pfc` 10.4.

What it showed:

- **With the table and the prefetch it is a tie on throughput**: `classicm+pfc` 21.4, `bm256d+pfc`
  21.3, `rt16d+pfc` 21.5. Classic is quicker on cancels (16.6 against 24, p99 120 against 200 to
  240). The node designs match in half the time with a fifth of the p99, in a third of the memory.
- **Merging is back in play** if the table is a given. Run 8's rejection compared it with
  table-free designs.
- **Merging itself costs about 6 to 8 ns per message** unprefetched (`bm256i` 28.1, `bm256q` 34.4).
  Node designs with the table and no merging beat `classicm` by 16 to 22%.
- **The tail cache does what it was built for**: add mean 23.8 to 16.6 for `bm256`, 26.4 to 18.0
  for `rt16` (classic 15.7), and 29 to 17 with the table and merging. It costs throughput without
  the table (`bm256t` 18.0 against 16.0; `rt16tb` 15.1 against 14.5), so stage 1's gate is not met.
- **Deferred merging** cut the prefetched cancel mean from about 30 to 24 and its p99 from 381 to
  200 to 240, and gained 1 to 2 ns per message. It does not reach classic's cancel.
- **Table size hardly matters** (surprise): `classicm` 35.0 to 33.5, `classicm+pfc` 22.0 to 21.4.
  The cost is the extra dependent trip to memory, not the table's footprint.
- **Under 5x churn** the merged designs stay at 55 to 60 MB and the same speed (`bm256d+pfc` 21.3,
  `rt16d+pfc` 21.5, `classicm+pfc` 20.5).
- **Hot single book**: classic 2.2, `classicm` 2.8, `bm256` 5.3, `bm256d` 7.2 (net of `noop`).

Caveats and gaps:

- `table=live` makes merge_node look up each moved order's slot through `slotOf[]`, a large side
  array a real engine would not have (it would keep the slot with the order). The merged variants
  were slower with the live table than the full one (`rt16q+pfc` 23.5 against 21.1), which is
  probably this artefact. Untested interpretation.
- `bm256i+pfc` and `rt16i+pfc` were left out of the run script by mistake, so "table, no merging,
  prefetch" is unmeasured. The tail cache was not combined with deferred merging.
- One pass. The three-way tie is inside run-to-run variation (up to 7.5% seen in run 8).

Cost: one billed hour and a bit, $1.96 shown at deletion (server 1081453, up 07:56 to 08:51 UTC).

## Run 10: where the cancel gap comes from (2 Dec 2026)

Same model of machine (Threadripper PRO 7965WX), a different unit in Stockholm because Chicago was
out of stock. New code: `bm256td`, `rt16td` (tail cache with deferred merging). All 64 variants
matched the reference (512 of 512 rows). Everything below has the ID table (`table=all`) and the
cancel prefetch. Three passes at normal churn (spread under 2%), one at `churn=10`.
Web report: https://claude.ai/artifact/Ua8aVbz2U8rGbwPMybckWg

Measured, 500 books, mixed sizes, median of three passes; ns per message net of `noop`, means net of
timer overhead:

| | ns/msg | Add | Cancel | Match | Cancel p99 | Match p99 | MB | ns/msg at 5x churn | MB at 5x |
|---|---|---|---|---|---|---|---|---|---|
| `classicm+pfc` | 21.5 | 16.4 | 16.0 | 126 | 120 | 2544 | 160 | 20.7 | 160 |
| `bm256i+pfc` | 17.0 | 25.6 | 16.9 | 63 | 60 | 511 | 67 | 18.6 | 117 |
| `rt16i+pfc` | 16.3 | 26.7 | 15.4 | 70 | 60 | 551 | 75 | 17.7 | 125 |
| `bm256q+pfc` | 20.4 | 28.7 | 25.2 | 63 | 260 | 491 | 54 | 20.4 | 55 |
| `rt16q+pfc` | 21.1 | 28.2 | 26.0 | 69 | 260 | 511 | 59 | 21.2 | 60 |
| `bm256d+pfc` | 19.1 | 28.4 | 21.1 | 63 | 140 | 471 | 54 | 19.2 | 55 |
| `rt16d+pfc` | 19.3 | 28.9 | 20.0 | 66 | 110 | 501 | 59 | 19.3 | 60 |
| `bm256td+pfc` | 20.1 | 17.9 | 24.0 | 66 | 150 | 491 | 54 | 20.1 | 55 |
| `rt16td+pfc` | 18.8 | 20.7 | 21.4 | 66 | 120 | 501 | 59 | 18.8 | 60 |

Other mixes, ns per message (1-lots / small / large): `classicm+pfc` 20.6 / 19.3 / 18.2;
`rt16i+pfc` 17.1 / 16.5 / 15.8; `bm256i+pfc` 17.8 / 17.0 / 16.7; `rt16d+pfc` 19.8 / 19.4 / 19.0;
`bm256d+pfc` 19.9 / 19.6 / 19.1; `rt16td+pfc` 19.4 / 18.9 / 18.6.

What it showed:

- **The cancel gap is all merging.** With the table and no merging a node cancel costs what
  classic's does (15.4 and 16.9 against 16.0) with half the p99. The table adds about 2 ns to a
  prefetched cancel for every design.
- **With the table and no merging the node designs lead classic on every mix**: 21 to 24% on mixed,
  8 to 17% on the others. Under 5x churn the lead is 10 to 14% and memory grows to 117 to 125 MB.
- **Deferred merging leads classic by 10 to 11% on mixed**, about 4% on 1-lots, level on small and
  about 5% behind on large. Its speed and memory do not move under 5x churn.
- **Run 9's tie was mostly the `table=live` artefact** (interpretation: `classicm+pfc` agrees
  between the runs at 21.4 and 21.5, while `bm256d+pfc` went from 21.3 to 19.1 with `table=all`).
- **Merging is a memory decision**: about 3 ns per message for a flat 55 to 60 MB.
- **The tail cache helps `rt16` with deferred merging** (add 28.9 to 20.7, throughput 19.3 to 18.8)
  and hurts `bm256` (19.1 to 20.1) although its add improves.

Caveats: churn figures are one pass at one level; the size mix is assumed and changes the ranking
with merging; no modifies; no load test; every figure assumes the cancel is known eight messages
ahead.

Cost: $1.96 shown at deletion (server 1081532, up 09:07 to 10:05 UTC).

## Run 11: a tail cache for bm256 that does not cost the cancel (2 Dec 2026)

Same machine model (Chicago unit). Two fixes for `bm256t`'s slower cancel, measured apart: `bm256ts`
(side array, upkeep is a store to a branch-free selected address, no load) and `bm256tl` (cache inside
a 32-byte level entry, same store). The pruned file ran: 33 variants, large and mixed mixes only. All
matched the reference (132 of 132 rows). Three passes (spread mostly under 2.5%), one at `churn=10`.

Measured, 500 books, mixed sizes, cancel prefetch, median of three; ns per message net of `noop`:

| | ns/msg | Add | Cancel | Cancel p99 | Match | ns/msg, large mix |
|---|---|---|---|---|---|---|
| `classic+pfc` | 15.0 | 15.0 | 12.9 | 110 | 124 | 11.8 |
| `bm256+pfc` | 11.3 | 24.9 | 15.0 | 60 | 62 | 10.9 |
| `bm256t+pfc` (side array, blend) | 13.6 | 17.2 | 19.6 | 120 | 65 | 13.3 |
| `bm256ts+pfc` (side array, store only) | 13.0 | 17.7 | 19.9 | 120 | 65 | 12.3 |
| `bm256tl+pfc` (in the level entry) | 11.1 | 16.8 | 16.8 | 70 | 65 | 10.7 |
| `rt16+pfc` | 10.5 | 24.9 | 13.4 | 50 | 67 | 9.4 |
| `rt16tb+pfc` | 10.1 | 16.1 | 14.0 | 50 | 65 | 9.1 |
| `classicm+pfc` | 21.2 | 17.0 | 16.2 | 120 | 135 | 17.7 |
| `bm256d+pfc` | 19.5 | 28.0 | 20.9 | 140 | 65 | 19.8 |
| `bm256td+pfc` | 20.1 | 18.4 | 23.6 | 150 | 67 | 20.2 |
| `bm256tsd+pfc` | 20.1 | 19.0 | 24.2 | 150 | 67 | 20.3 |
| `bm256tld+pfc` | 20.1 | 17.5 | 23.5 | 150 | 67 | 19.9 |
| `rt16d+pfc` | 19.1 | 29.0 | 19.9 | 100 | 66 | 19.2 |
| `rt16td+pfc` | 18.7 | 20.4 | 21.2 | 110 | 66 | 18.6 |

- **Without the table, the in-level cache works**: `bm256tl` has the fast add (16.8 against 24.9) with
  throughput no worse than plain `bm256` (11.1 against 11.3). The side array was the problem; removing
  the load alone (`ts`) recovers only a little. Stage 1's gate is met for both designs (`rt16tb` too:
  10.1 against 10.5).
- **With the table and deferred merging it made no difference**: `td`, `tsd` and `tld` are all 20.1,
  behind `bm256d` at 19.5. The tail cache still costs the merged `bm256` about 2.5 ns per cancel.
  Cause not found.
- **Classic leads the merged designs on the large mix** (17.7 against 18.6 to 20.3), as in run 10.
- Retired after this run: `bm256t`, `bm256ts`, `bm256tsd`.

Cost: $1.96 shown at deletion (server 1081580, up 10:47 to 11:21 UTC).

## Run 12: a second CPU family, and the ranking flips (2 Dec 2026)

Intel Xeon Gold 6330 (Ice Lake, two sockets, one pinned core, 42 MB L3 per socket, fixed at 2.0 GHz
with no turbo). Pruned benchmark: 27 active variants, large and mixed mixes. All matched the
reference (132 of 132 rows). Three passes at 1 and 500 books (spread under 2.6%), one at `churn=10`,
then `perf stat` on five variants. Web report (runs 11 and 12): https://claude.ai/artifact/Mooa64rqzHvBNwYGBBvjAP

Measured, 500 books, mixed sizes, cancel prefetch, ns per message net of `noop`, median of three.
AMD figures are run 11 (table-only rows from run 10):

| | AMD (to 5.36 GHz) | Intel (2.0 GHz) | Slowdown |
|---|---|---|---|
| `classic+pfc` | 15.0 | 20.2 | 1.35x |
| `rt16+pfc` | 10.5 | 21.5 | 2.05x |
| `bm256+pfc` | 11.3 | 25.2 | 2.24x |
| `classicm+pfc` | 21.2 | 25.0 | 1.18x |
| `rt16i+pfc` | 16.3 | 24.9 | 1.53x |
| `bm256i+pfc` | 17.0 | 28.9 | 1.71x |
| `rt16d+pfc` | 19.1 | 32.6 | 1.71x |
| `bm256d+pfc` | 19.5 | 35.1 | 1.80x |
| `rt16td+pfc` | 18.7 | 32.3 | 1.73x |
| `bm256td+pfc` | 20.1 | 37.6 | 1.87x |

Intel also: hot single book `classic+pfc` 6.1, `rt16+pfc` 13.3; match p99 about 780 ns for the node
designs against 2,790 to 2,840 for classic; large mix `classic+pfc` 15.9, `rt16+pfc` 19.8.

Intel counters, whole process at 500 books net of `noop` (billions; misses in millions):

| | Instructions | Cycles | IPC | LLC load misses | Branch misses |
|---|---|---|---|---|---|
| `classic+pfc` | 12.7 | 18.7 | 0.68 | 59 | 89 |
| `rt16+pfc` | 26.5 | 18.9 | 1.40 | 22 | 57 |
| `bm256+pfc` | 29.8 | 20.5 | 1.45 | 19 | 51 |
| `classicm+pfc` | 14.5 | 25.9 | 0.56 | 120 | 89 |
| `rt16td+pfc` | 37.0 | 34.3 | 1.08 | 77 | 168 |

- **On this machine classic wins or ties everywhere on throughput.** The node designs' lead in runs
  6 to 11 is specific to the fast-clock AMD part, at least in part. Biggest caveat found so far.
- **Not AVX-512 throttling (measured)**: ref-cycles equal cycles and the lvl1 and lvl2 turbo-licence
  counters are zero.
- **Interpretation**: the node designs trade memory waits for instructions (twice classic's
  instructions, under half its LLC misses, the same cycles). Memory waits cost about the same
  nanoseconds on any chip; instructions cost 2.5 times as long at 2.0 GHz. The node designs slow
  by about the clock ratio, classic by 1.35. Not separated from the other differences between the
  machines (vendor, 42 against 32 MB L3, memory, core design).
- **The match tail carries over**; the throughput lead does not.
- **`rt16td` runs 168 million branch misses** against 57 for plain `rt16`: the merge and table paths
  mispredict. A lead for stage 5.
- Intel's TSC ticks every cycle, so latency is no longer in 10 ns steps there.

Cost: about $0.74 shown at deletion (server 1081587, up 11:03 to 11:53 UTC).

## Run 13: latency under load (2 Dec 2026)

The first load test (stage 0). New mode in the benchmark: `load=RATES burst=SIZES` replays the timed
messages against an arrival schedule and records arrival-to-completion time, so queueing counts. The
cancel prefetch fires only for messages that have already arrived. AMD Threadripper PRO 7965WX,
500 books and 1 book, mixed sizes, 2 million messages, one pass. All variants matched the reference.
Web report: https://claude.ai/artifact/P9wESuCZXfw2CKTBCTpk2G

Measured, 500 books, mixed, ns (50% / 99% / 99.9%), evenly spaced:

| | 1M/s | 10M/s | 20M/s |
|---|---|---|---|
| `noop` (harness) | 17 / 37 / 2513 | 17 / 30 / 2811 | 10 / 30 / 3505 |
| `classic+pfc` | 31 / 266 / 3810 | 29 / 3793 / 8119 | 80 / 6600 / 11127 |
| `rt16tb+pfc` | 30 / 206 / 2697 | 26 / 312 / 3542 | 30 / 901 / 4146 |
| `bm256tl+pfc` | 36 / 253 / 3009 | 30 / 378 / 3905 | 40 / 951 / 4336 |
| `classicm+pfc` | 33 / 373 / 4042 | 48 / 4085 / 8658 | 260 / 7441 / 12789 |
| `rt16i+pfc` | 41 / 335 / 2678 | 45 / 559 / 4136 | 200 / 1362 / 4657 |
| `rt16td+pfc` | 37 / 329 / 2929 | 47 / 591 / 4069 | 240 / 1382 / 4557 |
| `bm256d+pfc` | 46 / 333 / 2725 | 66 / 604 / 4071 | 250 / 1582 / 4967 |

Bursts at 10M/s, µs (50% / 99%): bursts of 100: `noop` 0.44 / 0.87, `classic+pfc` 1.23 / 6.52,
`rt16tb+pfc` 1.12 / 2.91, `classicm+pfc` 1.52 / 6.90, `rt16td+pfc` 1.53 / 3.45. Bursts of 1,000:
`noop` 4.2 / 8.4, `classic+pfc` 12.8 / 32.0, `rt16tb+pfc` 10.2 / 20.9, `bm256tl+pfc` 11.9 / 24.7,
`classicm+pfc` 15.3 / 36.6, `rt16i+pfc` 13.8 / 28.7, `rt16td+pfc` 14.7 / 29.8, `bm256d+pfc` 15.5 / 31.4.
One hot book, bursts of 1,000 at 10M/s: `classic+pfc` 5.8 / 11.9, `rt16tb+pfc` 7.2 / 14.5.

- **Under load classic's sweeps delay what is queued behind them.** At 10M/s spaced the 99% is
  3.8 µs for classic and 0.3 for `rt16tb`, with the same median. With the table: 4.1 against 0.6.
- **Quiet market (1M/s spaced, no prefetch possible)**: medians level; node 99% a little lower;
  match 99% about 630 ns against 2,900.
- **Bursts**: table-free node designs clear a burst of 1,000 about 20% sooner than classic and have
  two thirds of its 99%. With the table and merging the median is level with `classicm` and the 99%
  about 20% lower.
- **Hot single book**: classic clears bursts soonest.
- **Noise floor**: `noop`'s own 99.9% is about 2.5 µs and its worst 9 to 17 µs (the machine, not the
  book), so nothing beyond the 99% discriminates here.

Method notes: the first attempt took a serialised timestamp (`lfence; rdtsc; lfence`) after every
message. That cost about 30 ns per message, more than the work, and capped every variant near 30M/s.
Replaced with one plain `rdtsc` per message (the read at the start of a message is the previous
message's completion); the harness now costs 8 to 17 ns. First-try files: `results/run13/first_try`.
Not yet run on the slow-clock Intel machine. One pass, one seed, synthetic arrivals.

Cost: $1.96 shown at deletion (server 1081658, up 12:28 to 12:58 UTC).

## Run 14: the same machine at two clock speeds (2 Dec 2026)

Tests run 12's explanation directly. One Threadripper PRO 7965WX, one build, one session; the pinned
core's `scaling_max_freq` set to full and then to 2.0 GHz (amd-pstate-epp). Clock measured from
cycles over task time: 4.79 and 1.86 GHz. For each: a throughput pass at 1 and 500 books, then the
load test at 500 books. All variants matched the reference. One pass.
Web report: https://claude.ai/artifact/EqKnQcv4WscF4Foo8BNrpn

Throughput, 500 books, mixed, cancel prefetch, ns per message net of `noop`:

| | 4.79 GHz | 1.86 GHz | Slowdown | Intel 2.0 GHz (run 12) |
|---|---|---|---|---|
| `classic+pfc` | 15.0 | 17.8 | 1.19x | 20.2 |
| `rt16+pfc` | 10.0 | 19.0 | 1.91x | 21.5 |
| `rt16tb+pfc` | 9.5 | 18.5 | 1.94x | not run |
| `bm256tl+pfc` | 11.3 | 20.5 | 1.82x | not run |
| `classicm+pfc` | 21.1 | 24.0 | 1.14x | 25.0 |
| `rt16i+pfc` | 16.2 | 22.9 | 1.42x | 24.9 |
| `rt16td+pfc` | 18.6 | 29.2 | 1.57x | 32.3 |
| `bm256d+pfc` | 19.0 | 29.7 | 1.56x | 35.1 |

Load test at 1.86 GHz, 500 books, mixed, ns (50% / 99%), evenly spaced:

| | 1M/s | 5M/s | 10M/s |
|---|---|---|---|
| `noop` | 46 / 94 | 42 / 90 | 37 / 258 |
| `classic+pfc` | 69 / 1299 | 68 / 4584 | 78 / 6595 |
| `rt16tb+pfc` | 67 / 383 | 66 / 1747 | 70 / 3780 |
| `bm256tl+pfc` | 74 / 378 | 74 / 1771 | 82 / 4037 |
| `classicm+pfc` | 74 / 1432 | 76 / 4783 | 168 / 7090 |
| `rt16i+pfc` | 87 / 431 | 90 / 1782 | 160 / 4410 |
| `rt16td+pfc` | 83 / 456 | 86 / 2499 | 224 / 5498 |
| `bm256d+pfc` | 99 / 446 | 96 / 2633 | 243 / 5852 |

Bursts of 1,000 at 10M/s, µs (50% / 99%), 1.86 GHz: `classic+pfc` 22.0 / 50.3, `rt16tb+pfc` 23.1 /
47.3, `classicm+pfc` 24.6 / 55.1, `rt16td+pfc` 28.9 / 58.1. At 20M/s capped, `bm256tl`, `rt16i`,
`rt16td` and `bm256d` cannot keep up (backlog grows without limit); classic and `rt16tb` still cope.

- **The clock explanation is confirmed (measured).** Only the frequency changed and the Intel
  pattern reappears, with capped figures 4 to 15% below the Xeon's.
- **At a slow clock the node designs keep only the tail**: the 99% is 30 to 40% of classic's at 1M
  and 5M a second without the table, about half with it, and the margin narrows as the rate rises.
  Classic clears a burst of 1,000 slightly sooner at the median.
- **Capacity**: a slower design saturates at a lower arrival rate. The merged designs reach that
  limit before classic at 1.86 GHz.
- The full-speed half reproduces runs 11 and 13 within a few percent.

Caveats: one pass, one seed; a capped fast chip still has the fast machine's memory and caches.

Cost: $1.96 shown at deletion (server 1081718, up 13:36 to 14:03 UTC).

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
- Merging nodes with a table rewrite as the churn fix (run 8). It fixes memory and loses on
  speed. Still open in a form that needs no table.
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
- Where node fill settles with still more churn. Five times the default took `rt16` from 8.9 to
  5.1 orders per node and halved its lead; the single book sits at 3.8.
- Latency at a fixed arrival rate and under bursts, with p99.9 and max.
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
- Expected in run 8 that merging would keep the cold lead under churn. It kept the memory and
  lost the lead, because of the table. The occupancy model also missed the failed merge attempts
  until it was changed to count them.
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
