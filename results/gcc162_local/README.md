# GCC 16.2: ES replay and Aeron (15 Dec 2026)

Source: commit 106873a plus the toolchain change; the engine headers are identical to 106873a.
Core 2 (replay) and cores 1-3 (Aeron) isolated with Tuna, performance profile, AC power. `run.sh` made
the runs, `summarise.py` the figures, `summary.txt` has all of them.

## ES replay, back to back, 5 Nov 2026, 15:50-16:05 UTC, 5 passes

All 20 runs OK, with the same fill hash. Whole-run ns per message (from throughput), and the mean for sweeps
of 64 or more orders, of which there are only 28 a run. Median of the passes:

| | GCC 16 snapshot | GCC 16.2 | 16.2 faster in |
|---|---|---|---|
| rt16 | 22.7 | 22.8 | 1 of 5 |
| classic | 20.2 | 18.6 | 5 of 5 |
| rt16, sweeps of 64+ | 328 | 337 | 2 of 5 |
| classic, sweeps of 64+ | 536 | 538 | 2 of 5 |

Why 16.2 helps classic and not rt16 is not known.

## Through Aeron, 500 books, 20% amends, 5 passes

All 60 runs of each rate OK. Bursts of 100 and 1000 at 1M/s are in `summary.txt` only. Median of the passes, rt16 / classic, microseconds:

| Mix | Rate | Burst | p50 | p99 | rt16 p99 lower in |
|---|---|---|---|---|---|
| mixed | 1M/s | 1 | 0.088 / 0.088 | 0.72 / 1.06 | 4 of 5 |
| mixed | 10M/s | 1 | 0.49 / 0.41 | 2.1 / 8.0 | 4 of 5 |
| mixed | 10M/s | 100 | 3.1 / 2.9 | 6.7 / 11.8 | 5 of 5 |
| mixed | 10M/s | 1000 | 25.2 / 24.2 | 51.9 / 57.0 | 4 of 5 |
| large | 1M/s | 1 | 0.088 / 0.086 | 0.50 / 0.49 | 2 of 5 |
| large | 10M/s | 1 | 0.41 / 0.34 | 1.44 / 1.12 | 1 of 5 |
| large | 10M/s | 100 | 3.0 / 2.8 | 5.9 / 5.4 | 1 of 5 |
| large | 10M/s | 1000 | 23.4 / 21.6 | 48.9 / 43.7 | 1 of 5 |

The 1M/s mixed row is not settled: in pass 1 rt16 was slower (775 against 621 ns) with no stall in
either run, and rt16's p99 is above its 9 Dec value (0.72 against 0.53 us).

## Stalls

A stalled run here is one with a p99.9 above 100 us.

| Rate, burst | 9 Dec | 15 Dec |
|---|---|---|
| 1M/s, 1 and 100 | 0 of 40 | 0 of 40 |
| 1M/s, 1000 | 3 of 20 | 11 of 20 |
| 10M/s, all bursts | 0 of 60 | 9 of 60 (5 rt16, 4 classic) |

At 10M/s the maximum was 0.2 to 0.5 ms. The stalls fall in every pass and in both positions, with no
page faults and no back-pressure counted. At 10M/s they explain every pass that goes against the
pattern in the table. Cause not found; see below.

### Which compiler built Aeron: not the cause

`stalls.sh`, with the music player closed: the same runs with Aeron and `aeron_e2e` built by Ubuntu's
GCC 16 and by GCC 16.2, 5 passes, order alternated (`stalls_summary.txt`). Stalled at 10M/s: 9 of 60
and 13 of 60. At 1M/s in bursts of 1000: 12 of 20 and 10 of 20. Both engines stall.

### The code: not settled

The 10 Dec code (2d7f4c0) against this one, both with the GCC 16 build of Aeron, order alternated.
Runs at 10M/s with a maximum above 150 us:

| Test | 10 Dec code | This code | This code, 10M/s only |
|---|---|---|---|
| 22:46-22:55, 5 passes, 10M/s only (`stalls_old_new/`) | 1 of 60 | - | 2 of 60 |
| 22:55-23:14, 4 passes, 1M/s then 10M/s (`stalls_with_1M/`) | 2 of 48 | 5 of 48 | 11 of 48 |

- Running 1M/s first does not set the stalls up: the runs without it stalled most.
- This code stalled more often, 18 of 156 against 3 of 108 in all, but the 10 Dec code stalls too. With
  the same load on both sides it is 7 of 108 against 3 of 108, which could be chance.
- The rate moves a lot with time: 2 of 60, then 11 of 48, for the same program and load. So something
  outside the program matters, whether or not the code does as well.

Next: record what the matcher, producer and Aeron cores are doing when a stall happens (kernel scheduler
and interrupt events), instead of comparing more counts.
