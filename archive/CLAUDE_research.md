# matching-engine-ideas

**Resuming? Read `docs/handover.md` first** (state of the header engine's performance gap, untested last change, next steps).

Matt's exploration of faster order-book queue layouts for an exchange matching engine on x86.
It started as a thought experiment (a price level's FIFO queue stored as a unary bitmap) and
became a benchmark study. This file is the brief for anyone picking the work up cold.

Read `docs/findings.md` before proposing anything: several plausible ideas have already been
tested and ruled out, and a few early claims were wrong and later corrected.

## Where things are

| Path | What |
|---|---|
| `bench/lob_bench.cpp` | The benchmark, one file. 27 variants active; 45 retired ones are commented out where they are registered (`// retired:`) and their code is still in the file. Also writes latency bins. |
| `bench/history/` | Earlier versions (1 to 5), kept so old results can be reproduced. |
| `results/run1` to `run5` | CSV and raw output of the VM runs. |
| `results/run6` | The bare-metal run: passes, counters, machine details, experiments. |
| `results/run7` | Bins, mixed sizes, churn test and Google Benchmark output, same machine. |
| `results/run8` | Merging, the chunk-and-offset bitmap and the ID-table control, same machine. |
| `results/run14` | The same machine at 4.79 and 1.86 GHz: throughput and load test. |
| `results/run13` | The load test: arrival-to-completion latency, spaced and in bursts. |
| `results/run12` | Intel Xeon Gold 6330 at 2.0 GHz: the ranking flips. Counters in `perf/`. |
| `results/run11` | The `bm256` tail cache moved into the level entry (`bm256tl`). |
| `results/run10` | Where the cancel gap comes from: table for all, prefetch, three passes, churn. |
| `results/run9` | Everything with an ID table: tail caches, table-only controls, deferred merging, live-sized table. |
| `include/lob/rt16_engine.hpp` | `rt16_engine`: a matching engine (add/cancel/amend, matching internal) for a set of instruments, each with a buy and a sell side, sharing one node pool and one ID table. **C++26, `-std=c++26`**; checks are plain `assert`, on in debug/sanitizer builds and off with `-DNDEBUG`. Storage is `std::pmr`. `process(block, fill, done)` applies a block of 32-byte `lob::request` records in order and prefetches ahead inside it (`strided_requests` views an Aeron block in place). With the ID table on, the engine hands out tickets as handles (up to `max_live_orders` live), takes the caller's order id as a free value reported back in fills, reports `leaves` on every fill, and rejects (`result::rejected`) rather than asserts when no node or ticket is free. One policy type selects order id type, levels per side, tail cache, ID table, merging, merge delay, look-ahead distances, `node_capacity` and `max_live_orders`. Format with `.clang-format`; `scripts/tidy.sh` runs clang-tidy. |
| `bench/rt16_engine_check.cpp` | Replays the benchmark's workloads through the header (seven configs) and compares with the reference. |
| `tests/rt16_engine_fuzz.cpp` | Google FuzzTest property test of the header against a simple reference model: typed add/cancel/amend ops and `process()` blocks (not a hand-decoded byte stream), exact fill sequences with leaves, filled/remaining, resting lots, that every reject was justified by a full pool, and a full drain at the end of every input, one `FUZZ_TEST` per config (seven). Uses `rt16_engine::level_total()` to avoid overflowing a level rather than shadowing it itself. |
| `CMakeLists.txt` | Builds `tests/rt16_engine_fuzz.cpp` against FuzzTest (FetchContent, pinned commit). Exists only because FuzzTest's own build is CMake-based; nothing else in the repo uses CMake. |
| `scripts/test_header.sh` | The header's whole test: FuzzTest fuzzing-mode build under Clang with ASan+UBSan and asserts on (all 7 configs, `--fuzz_for`), a release build with asserts off (`-DNDEBUG`, still g++), and Clang source-based coverage (`llvm-cov`) as evidence. Run it on an x86 box with `scripts/x86.sh 'scripts/test_header.sh 5'` (seconds per fuzz test). |
| `scripts/mutate_header.sh`, `mull.yml` | Mutation test of the header with Mull (`mull-19`, matching the container's Clang), on the fuzz test in unit-test mode. `mull.yml` limits mutants to the header. Run with `scripts/x86.sh 'scripts/mutate_header.sh'`; report in `results/header_check/mull/`. |
| `scripts/x86.sh` | Copies the tree to the rented box (IP in `build/server_ip`) and runs one command there in a container built from `scripts/Dockerfile.clang`. The only way to compile or run the header; the Mac cannot. |
| `scripts/Dockerfile.clang` | `gcc:16` (the release build's GCC) plus Clang, CMake, Ninja and llvm (for FuzzTest and `llvm-cov`). Built once on the box by `scripts/x86.sh`. |
| `bench/bitmap_sim.cpp` | Like `fill_sim.cpp`, for bitmap chunk layouts and merge rules; counts failed merge attempts. |
| `bench/lob_gbench.cpp` | Google Benchmark front end: warm-up, repetitions, counters over the timed region. |
| `bench/fill_sim.cpp` | Portable model of node occupancy under churn fixes. No timing; runs on the Mac (build with `-isysroot` of the 26.5 SDK). Reproduces the benchmark's node counts exactly. |
| `scripts/run_perf.sh` | Runs each variant under `perf stat`. Event names for Intel and AMD. |
| `scripts/prep_bare_metal.sh`, `run_bare_metal*.sh` | Prepare a rented box and run the whole sequence. |
| `docs/run6-report.html`, `run6-experiments.html`, `run7-report.html`, `run8-report.html`, `run9-report.html`, `run10-report.html`, `run12-report.html` (runs 11 and 12), `run13-report.html`, `run14-report.html` | The web reports (artifact page bodies, published separately). |
| `docs/design.md` | Every layout, with byte-level structs. |
| `docs/findings.md` | What each run showed, what is ruled out, what was corrected. |
| `docs/decisions.md` | Design decisions, one line each, with the reason. |
| `docs/next-steps.md` | The plan from here. |
| `docs/references.md` | Papers and projects looked at. |

## Build and run

```
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench
./lob_bench 1 100 500 csv=out.csv        # book counts; default variants
./lob_bench 100 only=classic,rt16t       # chosen variants
./lob_bench 100 only=all                 # every active variant
```

Options: `per=N` orders per book (default 10000), `timed=N` timed messages (default 2000000),
`csv=FILE`, `only=LIST|all`, `churn=X` (default 2.0), `table=live` (ID table sized to live orders; default one entry per order ever added),
`load=1M,10M burst=1,100,1000` (load test: arrival-to-completion latency at fixed arrival rates, evenly
spaced or in bursts; writes `FILE.load.csv`). Two size mixes run: large and mixed (an assumed
exchange-like spread); 1-lots and small are retired (start `mixi` at 0 in `main()` to bring them back). The node variants need AVX-512 (BW, VL, VBMI2) and BMI2.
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

Active (2 Dec 2026): `noop`, `classic`, `classicm`, `rt16`, `rt16i`, `rt16d`, `rt16td`, `bm256`, `bm256i`,
`bm256d`, `bm256td`, each with `+pfc`, plus `bm256tl` (tail cache inside a 32-byte level entry, run 11's winner),
`bm256tld` and `rt16tb`. Everything else in the table below
is retired: to bring one back, uncomment its `// retired:` line in `main()`.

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
| `rt8`, `rt8t` | One-line node: 8 running totals, identities inline, tombstones (`t` = tail cache) |
| `classic16` | Classic with a 16-byte order, identity in a separate array |
| `classicm` | Classic reading an ID-to-location table on every cancel (control for the merge variants) |
| `bm256m`, `rt16m`, `ck8m` | Merge a half-empty node into a neighbour; needs the ID table |
| `bm256q`, `rt16q`, `ck8q` | The same, trying only when the count hits a half, a quarter or an eighth |
| `bm256i`, `rt16i` | The ID table with no merging (control) |
| `bm256d`, `rt16d` | Deferred merging: prefetch the neighbours at the trigger, merge eight cancels later |
| `bm256t`, `rt16tb` | Tail cache with branch-free upkeep |
| `bm256tq`, `rt16tq` | Tail cache, ID table and calmer merging together |
| `bm256td`, `rt16td` | Tail cache, ID table and deferred merging together |
| `ck8` | Matt's chunk-and-offset bitmap: eight 8-bit chunks, a 16-bit offset each, 24 orders per node |
| `NAME+pfc`, `NAME+pf` | Same book with prefetching: light (cancel target only) or two-stage. `+pfc` exists for classic, classic16, node32, bm256, rt16, rt16t, rt8, rt8t |

## Rules learned the hard way

- Every variant must match the reference model (fill checksum and total resting lots) on every
  workload before any timing is believed. The harness prints `OK` or `MISMATCH` per row.
- On a VM, memory-bound timings vary 1.4x to 2x between runs. Treat cold-book gaps under about
  30% as noise. Hot single-book throughput is repeatable to a few percent.
- Run variants interleaved and report min, median and max, not a single number.
- Latency must be measured serialised (`lfence; rdtsc; lfence`), and it tells a different story
  from back-to-back throughput. Report both. The exception is the load test, where a serialised
  read per message costs more than the work (about 30 ns): use one plain `rdtsc` per message and
  always show the `noop` row beside the results.
- Keep books realistic: about 10,000 resting orders per book. A 2M-order single book is not real.
- A write to a cold cache line is cheap (the CPU queues it). A read of one stalls. Count stalled
  reads per message, not lines touched. Getting this wrong produced a bad prediction.
- Say plainly when something is untested or a guess.
- Compare variants within one build. Adding variants to the binary moved classic's 500-book
  figure by 12% with no change to its source.
- On AMD, RDTSC ticks in about 10 ns steps, so latency medians are coarse. Use the per-type means.
- After adding a prefetch, check the disassembly. `__builtin_prefetch` compiled to nothing in this
  file; `_mm_prefetch` works.
- Code is written by the Sonnet coding agent to a brief and reviewed before commit. The benchmark
  cannot be linked or run on the Mac (syntax check only), so the reference check on a server is the
  test. For the header, give the agent a live box and `scripts/x86.sh` so it can compile and run.
- A test that has never failed proves nothing: after changing the header's tests, plant a bug in a
  scratch copy and confirm it is caught (`results/header_check/cpp26/mutate.sh`). Check the planted
  bug really changes behaviour; one of the first four did not.
- The occupancy models (`fill_sim.cpp`, `bitmap_sim.cpp`) run on the Mac and matched the real node
  counts exactly, but they have no clock. Count the work as well as the space: run 8's model
  missed the failed merge attempts until it counted them.
- Results from one CPU did not carry over to another (run 12). Check any ranking on a second
  machine, ideally one with a different clock speed, before calling it a property of the design.
- Results from the VM's 260 MB L3 did not carry over to a 32 MB L3. Do not rank cold-book designs
  on a machine with an outsized cache.

## How Matt likes answers

Concise and punchy. He is a C++ / low-latency engineer with about 20 years in trading systems, so
engineering detail is welcome, but explain new encodings with a small worked example before
naming them. When he says "diagram time", draw it.

## State of play (2 Dec 2026, after run 14)

Runs 6 to 11 were on bare metal (AMD Threadripper PRO 7965WX, Zen 4, up to 5.36 GHz, 32 MB L3) and
replace the VM's cold-book answers. **Every figure below is from that one chip unless it says
otherwise, and run 12 showed the ranking does not carry over to a slow clock.**

- **Run 12, Intel Xeon Gold 6330 fixed at 2.0 GHz**: classic ties `rt16` without the table (20.2
  against 21.5 ns per message) and beats every table-carrying node design (`classicm+pfc` 25.0,
  `rt16i+pfc` 24.9, `rt16td+pfc` 32.3). The node designs run twice classic's instructions for under
  half its cache misses; that trade pays only when instructions are cheap. Not AVX-512 throttling
  (measured). The short match tail does carry over. Cutting instructions is now the lever.
- **Run 14 confirmed it is the clock**: the same Threadripper capped from 4.79 to 1.86 GHz slows
  classic 1.19 times and `rt16` 1.91 times (`classic+pfc` 17.8, `rt16tb+pfc` 18.5, `classicm+pfc`
  24.0, `rt16td+pfc` 29.2). Under load at the slow clock the node designs keep a shorter tail (99%
  about 40% of classic's at 5 million a second, half with the table) but the merged ones saturate
  first. **The node designs are a fast-clock design until their instruction count comes down.**

- **Hot single book**: classic wins by 30 to 70%. On mixed sizes it runs 35 instructions and
  0.09 branch misses per message against 56 and 0.34 for `rt8t`. A real engine core handles
  thousands of books, so this regime matters less than the cold one.
- **Cold**: the winner is whichever design's hot lines fit in the L3. At default churn, running
  totals are 20 to 40% faster than classic from 200 to 500 books.
- **Churn erodes that.** Five times the churn takes `rt16` from 8.9 to 5.1 live orders per node
  and about halves its lead. Classic is unaffected. The node designs need slot reuse or packing.
- **What drives latency** is queue position and orders swept, not order size. Classic has the
  best medians and the worst tail: a match sweeping eight or more orders costs about 1,290 ns
  against about 290 for `bm256` and `rt16`.
- **Prefetching a cancel's target** 8 messages ahead is nearly free hot, cuts 25 to 30% cold for
  every design, and flattens cancel latency across queue positions.
- **The unary bitmap** is the fastest design on 1-lots and does not survive mixed sizes. `bm256`
  and `rt16` do.
- **Every engine needs an ID-to-location table** (Matt, 2 Dec 2026: clients name orders by ID), so
  designs are compared with the table and the cancel prefetch. Run 10, 500 books, mixed sizes,
  three passes: `classicm+pfc` 21.5 ns per message; `rt16i+pfc` 16.3 and `bm256i+pfc` 17.0 (table,
  no merging); `rt16d+pfc` 19.3 and `bm256d+pfc` 19.1 (deferred merging); `rt16td+pfc` 18.8.
- **The node designs keep their lead with the table**: 21 to 24% with no merging, on every size
  mix by at least 8%. A node cancel then costs the same as classic's (about 16 ns).
- **Merging is a memory decision.** Deferred merging (`d`) costs about 3 ns per message and holds
  55 to 60 MB flat under churn (classic 160; unmerged nodes grow to about 120). With it the lead
  over classic is about 10% on mixed sizes, nil on small and about 5% behind on large.
- **The table's cost is the extra dependent read, not its size.** Do not use `table=live` for merge
  variants: it adds a lookup inside each merge that a real engine would not have (run 9's tie).
- **Matt's chunk-and-offset bitmap (`ck8`)** is correct and the densest, but slower than `bm256`
  and `rt16`.
- **The tail cache** makes a node add as cheap as classic's (`bm256` 23.8 to 16.6 ns) but still costs
  1 to 2 ns per message of throughput without the table.

**Direction (2 Dec 2026)**: Matt wants `rt16`, `bm256` and `rt8t` developed further as research
and development, with classic plus the cancel prefetch as the baseline. The staged programme,
with a gate for each stage, is at the top of `docs/next-steps.md`.

- **Under load (run 13, AMD only)** classic's slow matches delay what is queued behind them: at 10
  million messages a second, evenly spaced, the 99% is 3.8 µs for classic and 0.3 for `rt16tb`
  (4.1 against 0.6 with the table and merging), with level medians. In a quiet market the designs
  are level and no prefetch is possible. Nothing beyond the 99% discriminates: the machine's own
  noise floor is about 2.5 µs at 99.9%.

Venues judge engines on variability (see `docs/references.md`). The benchmark still has no modifies.
See `docs/next-steps.md`.
