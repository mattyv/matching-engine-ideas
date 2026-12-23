# Perf box results (16-22 Dec 2026)

Dell OptiPlex SFF Plus 7010, Core i7-13700 (AVX2, no hyperthreading), Rocky Linux 10.3, GCC 16.2.1.
Matcher on CPU 4, producer on CPU 5, Aeron's media driver on CPU 8. Do not compare these numbers directly
with the laptop's. The final code is the working tree built that evening on top of `3ec90f2`.

The newest numbers are in "Everything on reserved huge pages" below; this first part is 16 Dec.
All five engines side by side (rt16 and rt32, C++ and Rattle, against classic; 23 Dec) are in `five_engines/`.

**Read `latency/report/index.html` first.** It is the full report: the in-process, load, Aeron and real ES runs at
-O3 with link-time optimisation, with the look-ahead fix; memory locked in the Aeron runs. 0 failed runs.

| rt16 against classic | rt16 | classic |
|---|---|---|
| ES, typical message (p50, busiest 15 min) | 31 ns | 29 ns |
| ES, p99 | 66 ns | 61 ns |
| ES, sweeps of 32-63 orders, mean | 177 ns | 252 ns |
| ES, flat out | 49-51M/s | 56-58M/s |
| Aeron 10M/s single, mixed sizes, p50 | 261 ns | 276 ns (passes overlap) |
| same, p99 | 1.04 us | 5.27 us |
| same, worst message (median of 5 passes) | 5.6 us | 19.1 us |
| same, worst message over all 5 passes | 6.5 us | 20.2 us |
| Aeron 10M/s, bursts of 100, large sizes, p99 | 5.66 us | 5.31 us |

**Pauses.** No message took more than 150 us in the Aeron runs (180 here, 360 in `stalls/`). Elsewhere some did, up to 0.6 ms:

| Runs with a message over 150 us | rt16 | classic | no book |
|---|---|---|---|
| ES replay at real time and 10x | 7 of 18 | 7 of 18 | 17 of 18 |
| In-process load test | 2 of 120 | 1 of 120 | 1 of 120 |

They happen with no book at all, so they come from the machine, not the engines. Runs differ in length, so do not read these
counts as rates.

**Cause and fix (17 Dec 2026).** The kernel's `khugepaged` was collapsing small pages into huge ones in the background, because the
box had huge pages on `always`. They are now on `madvise` (only for memory that asks, as the engines' pools do). The same replay
binary, windows, speeds and number of passes as above, run again (`pauses_madvise/`):

| Huge pages | Runs with a message over 150 us (rt16, classic, no book) | Worst message |
|---|---|---|
| `always` | 7, 7, 17 of 18 each | 609 us |
| `madvise` | 0, 0, 0 of 18 each | 18.2 us |

`sysjitter` on core 4, three runs of 60 s: worst gap 9.8 us, against 268-296 us. The kernel counted no collapses during the whole test.
p50 and p99 moved by 2 ns at most in all 18 window, speed and engine combinations. **p99.9 rose a little**: higher in every pass in 6 of the 12 combinations with an engine,
mostly by 4-17 ns and by about 40 ns for rt16 in the quiet hour. The two sets were run a day apart, so this is not proved to be the
setting. A likely cause: the price levels are ordinary vectors, which got huge pages on `always` and no longer do. The in-process load test was not rerun. The report in
`latency/` is from before the change, so its maxima can include these pauses.

**Not proved gone.** Later the same day 2 of 182 runs of `instrument_bench` had one block of about 0.4 ms (one XTR run, one Quill run).
The kernel's collapse count rose during both of those passes, but also during passes with no pause. `madvise` still lets `khugepaged`
collapse memory that asked for huge pages, and the engines' pools ask, so it is the suspect. 120 further runs, one variant at a time,
had no pause (`instrument/collapse.csv`; 4 of them had collapses, spread over all three variants), so this was not reproduced.

**Reserved huge pages (22 Dec 2026).** That morning the box went to `transparent_hugepage=never hugepages=512`, so `khugepaged` doesn't
run, and the engines take their pools from the reserved pages. In this test the price levels were still ordinary vectors on small pages.
rt16, ES 5 Nov, 15:50-16:00 at 10x, three replays per row, all correct (raw files on the box, `~/benchmarks/hugepool-20261222`):

| Setup | p50 (ns) | p99 (ns) | Worst (us) |
|---|---|---|---|
| `madvise`, scanner hourly, traced | 31.72, 31.72, 31.25 | 70.07, 69.13, 69.60 | 4.40, 4.32, 4.40 |
| `never`, reserved pages, traced | 32.67, 31.72, 32.67 | 70.55, 69.60, 70.55 | 4.31, 4.42, 4.47 |
| `never`, reserved pages, after the reboot, not traced | 31.25, 31.25, 31.25 | 68.18, 68.18, 69.13 | 4.34, 4.39, 4.37 |

The first two rows were alternated and show no speed gain. The third was a separate set.

## Everything on reserved huge pages (22 Dec 2026)

The box now boots with `transparent_hugepage=never hugepages=16384` (32 GiB of 2 MiB pages). Each engine takes all its tables in one
allocation from that reserve, the benchmarks' inputs and results are there too, and so are Aeron's files
(`/mnt/bench-hugepages`). The full run sets again, in `huge_pages/` (`run.sh` is the queue, `REVISION` the code;
`latency/report/index.html` the report). 0 failed runs, no run on small pages, medians over passes.

| | rt16 | classic | 16 Dec: rt16, classic |
|---|---|---|---|
| ES p50, p99 (busiest 15 min, 10x) | 31, 67 ns | 30, 62 ns | 31, 67; 29, 62 |
| ES, sweeps of 32-63 orders, mean | 179 ns | 261 ns | 177, 252 |
| Aeron 10M/s single, mixed sizes, p50 | 243 ns | 276 ns | 261, 276 |
| same, p99 (lowest-highest pass) | 965 ns (949-985) | 5,327 (5,190-5,525) | 1,040 (995-1,050), 5,269 |
| same, worst message | 4.6 us (4.1-5.7) | 19.6 (18.0-21.1) | 5.6 (5.1-6.5), 19.1 |
| Aeron 10M/s single, large sizes, p99 | 731 ns (724-753) | 767 (760-777) | 786 (758-809), 785 |
| ES replays with a message over 150 us | 0 of 18 | 0 of 18 | 7, 7 (no book: 0 of 18 now, 17 then) |

- **Pauses:** worst message in the 54 ES replays 8.4 us (609 us on `always`, 18.2 us on `madvise`).
- **Faster:** rt16's p50 and p99 through Aeron at 10M/s single, clear of every 16 Dec pass. Its worst message improved too, but the
  passes overlap. Bursts of 100 and 1,000 are within about 3%, both ways.
- **Slower:** flat-out ES p99.9 rose for both engines in the two busy windows, from 59-67 to 92-94 ns, and real-time ES p50 by 0.5-2.5 ns.
  Not explained; the two sets were six days and several changes apart, so no single change can be blamed or credited.
- The engine alone on 500 books is unchanged (rt16 27.9, classic 24.4 ns a message, large sizes): on 16 Dec its pools already had
  transparent huge pages.

**Huge pages exposed a cache-set conflict.** With 4,096 price levels a book's level table is exactly 64 KiB, so the same price in
every book maps to the same few cache sets. The caches past L1 use physical addresses: 4 KiB pages can break the pattern up by luck, 2 MiB pages keep
it. 500 books (`gen_books`, all books trading round one price, so close to a worst case), everything on reserved pages, three passes, ns per message:

| Levels per book | Rattle | rt16 | classic |
|---|---|---|---|
| 4,096 | 43.5-43.7 | 44.6-44.8 | 36.7-36.9 |
| 4,100 | 31.3-31.7 | 33.1-33.6 | 23.2-24.6 |

L3 misses fell by about 30-40%. On one instrument there is nothing to conflict, and 4,100 costs 0.1-0.3 ns (a third bitmap layer, and
no longer a power of two). `staggered_levels()` picks the size. At the default 128 levels, 128 against 132 made no difference in three passes.

**Rattle** (`huge_pages/rattle/`), five interleaved passes, ns per message (lowest-highest), same hashes from all three:

| | Rattle | rt16 | classic |
|---|---|---|---|
| ES 24 Nov, whole day | 15.07 (15.03-15.10) | 18.06 (17.95-18.18) | 15.25 (15.23-15.32) |
| 500 books | 31.53 (31.40-32.19) | 33.26 (33.13-33.88) | 22.77 (22.47-23.59) |

Rattle's language runtime can't take reserved pages itself, so its replay program moves its memory onto them after the engine is built.
An earlier belief that Rattle got transparent huge pages under `madvise` was wrong: measured, it got none.

**Size the reserve for the largest engine.** At 1,024 pages, rt16 at 500 books (946 pages in one piece) did not fit beside its
inputs and fell back to 4 KiB pages: 29.7 ns a message against 27.6. The harnesses now print a WARNING when that happens.

## What timestamps and logging cost (17 Dec 2026)

`bench/instrument_bench.cpp`, results in `instrument/`: rt16, one hour of ES (5.1M messages) flat out in blocks of 32, seven
interleaved passes, median difference from the same loop with nothing added (17.9 ns per message). Two copies of "nothing added"
differed by 0.2 ns (0.7 at most), so smaller gaps mean nothing. All 182 runs matched the reference.

| Added | Every message | One message in 64 | Once per block |
|---|---|---|---|
| `rdtsc` pair, stored in an array | +10.0 ns | +1.0 | +0.8 |
| `rdtscp` pair | +16.4 | +1.0 | +1.2 |
| fenced pair | +20.6 | +1.3 | +1.2 |
| `rdtsc` pair into HdrHistogram | +9.7 | | +0.5 |
| the same, readable by another thread while running | +19.2 | | +0.6 |
| Quill log record | +4.5 (no drops) | +0.6 | +0.9 |
| XTR log record | +5.4 (no drops) | +1.2 | +0.8 |

All in ns per message. One read on its own: `rdtsc` 5.1 ns, `rdtscp` 7.3 ns. The every-message logging figures are from a 64 MB queue
and 500,000 messages; with a 256 KB queue the cost was the same but over 80% of records were dropped, because flat out the
writer cannot keep up. Per-message timing here takes two reads; reusing one read as the next message's start was not timed.
Not timed: paced load, classic, a real disk (files went to `/dev/shm`), or the laptop.

The "flat out" ES rate includes one clock read per message, for both engines.

CPU 4 was thermally throttled during the first Aeron pass only (the counts in `latency/run.log` grow once). That pass
agrees with the other four, so it was kept.

| Folder | What |
|---|---|
| `latency/`, `replay/` | The final run sets and the report. |
| `huge_pages/` | The run sets of 22 Dec: everything on reserved huge pages, with Rattle. |
| `lookahead_fix/` | Why -O3 and LTO slowed rt16, and the fix: 7 passes, both engines, four build types. `docs/decisions.md` has the short version. |
| `raw/`, `summary.txt`, `run.sh`, `summarise.py` | First comparison of rt16, rt32 and classic, at -O2. |
| `o3_lto/` | The same at -O3 with LTO, **before** the look-ahead fix. |
| `stalls/` | 360 Aeron runs looking for the laptop's stalls: none. -O2, memory not locked. |
| `es_flags/`, `es_fixes/`, `es_pgo/` | The hunt for the -O3 slowdown: build flags, alignment, inlining. The two profile-guided builds in `es_fixes/` are invalid (the profile was never loaded). Profile-guided builds are ruled out by decision. |
| `aeron_march/` | Aeron's library built generic against `-march=native`: 5-7 ns lower p50 at 1M/s, so kept. |
