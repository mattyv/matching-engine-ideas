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

They happen with no book at all, so they come from the machine or the harness, not the engines. The cause is not known. Runs
differ in length, so do not read these counts as rates.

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
