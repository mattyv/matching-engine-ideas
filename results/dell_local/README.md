# Perf box results (16 Dec 2026)

Dell OptiPlex SFF Plus 7010, Core i7-13700 (AVX2, no hyperthreading), Rocky Linux 10.3, GCC 16.2.1.
Matcher on CPU 4, producer on CPU 5, Aeron's media driver on CPU 8. Do not compare these numbers directly
with the laptop's. The final code is the working tree built that evening on top of `3ec90f2`.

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
| `lookahead_fix/` | Why -O3 and LTO slowed rt16, and the fix: 7 passes, both engines, four build types. `docs/decisions.md` has the short version. |
| `raw/`, `summary.txt`, `run.sh`, `summarise.py` | First comparison of rt16, rt32 and classic, at -O2. |
| `o3_lto/` | The same at -O3 with LTO, **before** the look-ahead fix. |
| `stalls/` | 360 Aeron runs looking for the laptop's stalls: none. -O2, memory not locked. |
| `es_flags/`, `es_fixes/`, `es_pgo/` | The hunt for the -O3 slowdown: build flags, alignment, inlining. The two profile-guided builds in `es_fixes/` are invalid (the profile was never loaded). Profile-guided builds are ruled out by decision. |
| `aeron_march/` | Aeron's library built generic against `-march=native`: 5-7 ns lower p50 at 1M/s, so kept. |
