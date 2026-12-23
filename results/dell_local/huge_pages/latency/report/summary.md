# Latency run set summary: rt16 and rt32, in C++ and Rattle, against classic

commit not recorded, governor performance, no_turbo 0, nohz_full 4-6, CPU 13th Gen Intel(R) Core(TM) i7-13700, date 2026-12-22 18:29:15
Machine: Dell OptiPlex SFF Plus 7010, Core i7-13700, core 4.

Run details: memory locked (Aeron runs) matcher 180 of 180, producer 180 of 180; WARNING lines in run.log 0; thermal throttle counts did not grow in any of 35 runs (over the whole run: core +0, package +0).

Pages: [Engines side by side](rattle.html), [Replay charts](replay.html), [Replay verdicts](replay_verdicts.html), [What changed](changes.html), [Synthetic: in-process](synthetic_inprocess.html), [Synthetic: Aeron](synthetic_aeron.html), [Counters](counters.html), [Terms and method](terms.html)
Full text of the verdict tables, terms and chart list: [details.md](details.md).

## Bottom line

| ns | cancel p99 | add p99 | 16-31 mean | 16-31 p99 | 32-63 mean | 32-63 p99 | flat ns/msg |
|---|---|---|---|---|---|---|---|
| **Real ES** | | | | | | | |
| rt16 | 47 | 58 | **127.8** | **197** | **205.4** | 318* | 17.20 |
| rt32 | 58 | 59 | 145.1 | 212 | 233.0 | 348* | 19.03 |
| Rattle rt16 | 53 | **54** | 131.0 | 202 | 214.4 | 326* | **15.07** |
| Rattle rt32 | 63 | **55** | 146.9 | 218 | 241.1 | 355* | 17.61 |
| classic | **39** | **55** | 142.7 | 229 | 250.7 | 419* | **14.86** |
| **500 books** | | | | | | | |
| rt16 | 230 | 165 | **281.9** | **550** | **467.2** | **830** | 33.53 |
| rt32 | 291 | 214 | 351.0 | 682 | 601.0 | 1,100 | 35.04 |
| Rattle rt16 | 219 | 173 | 315.6 | 616 | 527.3 | 928 | 31.57 |
| Rattle rt32 | 289 | 217 | 359.1 | 691 | 617.8 | 1,097 | 34.61 |
| classic | **198** | **156** | 461.9 | 794 | 870.4 | 1,418 | **23.19** |
| **500 books, big sizes** | | | | | | | |
| rt16 | 335 | 286 | 1,323.5 | 2,348 | 2,564.0 | 4,228 | 42.70 |
| rt32 | 285 | 216 | **358.2** | **675** | **608.9** | **1,069** | 35.07 |
| Rattle rt16 | - | - | - | - | - | - | - |
| Rattle rt32 | 290 | 219 | **363.4** | **687** | 621.1 | **1,090** | 34.61 |
| classic | **172** | **156** | 462.4 | 800 | 862.0 | 1,411 | **23.14** |

Bold: fastest in its column, with any within 2%. * p99 of under 1,000 samples, so not marked. - not run. These come from a different harness (test program): do not compare them with the other charts. Sweep and message times are one request timed alone; flat out is total time over messages. CPU mitigations off for these runs.

rt16 wins 16+ order sweeps: mean 10-50% lower (6 of 6 clear), p99 14-41% lower (3 of 3 clear). Matches that long: 0.4% on real ES, 1.9% on 500 books.

Add, cancel and amend p99, rt16 against classic: 5-36% higher (4 of 6 clear). rt16 is slower sweeping 1-3 orders on real ES, 1-3 on 500 books. rt16 is faster sweeping 4-7 orders on 500 books.

rt32 against rt16: at normal sizes it is slower on 12 of 13 measures (5-33% more time); above 65,535 lots it is faster on 7 of 7 measures (15-76% less time).

### rt16 against classic, both C++, in more detail

Real CME E-mini S&P 500 futures (ES) flow, 3 windows, 3 passes each, rt16 against classic at speed 10. One ES book, hot in cache.

Typical message (p50): rt16 is a tie (under 10 ns) in 3 of 3 windows (+7% to +7% against classic).

p99, all messages: rt16 is a tie (under 10 ns) in 3 of 3 windows (+8% to +9% against classic).

p99.9, all messages: rt16 is a tie (under 10 ns) in 2, not separable in 1 of 3 windows (+0% to +4% against classic).

Matches that swept 16 or more orders, p99: rt16 is clearly lower in 1, not separable in 2 of 3 window-and-size cases (-21% to -7% against classic). (4 more had under 50 samples.)

Matches that swept 16 or more orders, mean: rt16 is clearly lower in 3 of 3 window-and-size cases (-31% to -20% against classic). (4 more had under 50 samples.)

Messages behind a big sweep, p99 (both definitions): rt16 is clearly lower in 1, clearly higher in 1, a tie (under 10 ns) in 1, not separable in 2 of 5 window-and-definition cases (-34% to +24% against classic).

Back to back, rt16 does 48.7M/s to 51.0M/s and classic 55.8M/s to 57.2M/s; the busiest ES millisecond is about 2.7M messages a second (a supplied figure, not recomputed here), so both have x18 or more headroom.

On paced real flow (speed 1 and 10), p50 is a tie in all 6 window-speed cases; across the 77 other decisive comparisons classic is ahead in every pass in 7 and rt16 in 32. Back to back, classic does 55.8M/s to 57.2M/s and rt16 48.7M/s to 51.0M/s, with classic ahead in every pass in 3 of 3 windows, and its p99 and p99.9 are lower in every pass in 0 of 6 cases. Per-case detail is on the replay verdict page; the synthetic flow is on its own pages.

Correctness: both engines reproduce the venue's fills to a mismatch rate of 0.35% to 0.67% of aggressors (tolerance 1%, all windows within it), and their whole-day fill streams are identical.

## rt16 and rt32, in C++ and Rattle, against classic

classic: the usual linked-list order book. rt16/rt32: the new design with 16/32-bit size totals, in C++. Rattle: the same designs written in Rattle, another programming language. Per size and per message verdicts are on the detail page.

"500 books, big sizes" is the 500-book stream with every order above 65,535 lots; it shows what rt32 is for. rt16 there is rt16 built to accept orders above 65,535 lots, each in a node of its own. Rattle rt16 takes at most 4,095 lots, so it was not run there.

Run log: 23 Dec 2026, kernel 6.12.0-264.29.1.el10_3.x86_64; the CPU's thermal-throttle count did not grow; CPU mitigations off.

### Match time by sweep size

![Match time by sweep size](png/highlight_rattle_sweep.png)

Match time by orders swept, as a multiple of classic's: below the classic line is faster.

rt16 at 16+ orders: mean 10-50% lower (6 of 6 clear); p99 14-41% lower (3 of 3 clear).

y is log. Each point is the median of the per-pass ratios to classic, so it can differ slightly from the table's medians. * = p99 of under 1,000 samples (real ES 32-63: 621; real ES 64+: 164; 500 books 64+: 344; 500 books, big sizes 64+: 344). Median of 5 passes, whisker lowest to highest. Each request timed alone; the clock's 14.7-15.9 ns is included (Rattle reads slightly high). A time ends when the request's writes have reached the cache. A different harness: do not compare with the other charts.

[Details](rattle.html)

### Time by message type

![Time by message type](png/highlight_rattle_types.png)

Time to add, cancel or amend one order: p99 (99 in 100 finish within), p50, p99.9.

rt16 against classic: p99 5-36% higher (4 of 6 clear); mean 5-30% higher (5 of 6 clear).

Axis from zero. Median of 5 passes, whisker lowest to highest. Each request timed alone; the clock's 14.7-15.9 ns is included (Rattle reads slightly high). A time ends when the request's writes have reached the cache. A different harness: do not compare with the other charts.

[Details](rattle.html)

### Flat out

![Flat out](png/highlight_rattle.png)

Average time per message with every request already waiting.

Fastest: real ES classic and Rattle rt16; 500 books classic; 500 books, big sizes classic.

No p99: total time over messages. Median of 5 passes, one short line each; axis from zero. A different harness: do not compare with the other charts. Rattle is compiled by LLVM and the C++ by GCC (run.sh's default; the files do not record it), so part of a gap may be the compiler.

[Details](rattle.html)

rt32 and Rattle have no paced replay, Aeron or load test runs yet, so what follows compares rt16 and classic (both C++) only.

## Highlights: real CME ES flow

### Match latency by sweep size (real ES flow)

![Match latency by sweep size (real ES flow)](png/highlight_replay_sweep.png)

Sweeps of 32-63 orders (107 matches), p99: rt16 421.9 ns vs classic 455.0 ns (-7%), the passes overlap, so no clear difference.

Sweeps of 32-63 orders (107 matches), mean: rt16 179.2 ns vs classic 261.5 ns (-31%), lower in every pass.

Sweeps of 16-31 orders (307 matches), p99: rt16 232.5 ns vs classic 256.1 ns (-9%), the passes overlap, so no clear difference.

Sweeps of 16-31 orders (307 matches), mean: rt16 116.0 ns vs classic 145.1 ns (-20%), lower in every pass.

Sweeps of 64+ orders have under 50 samples here: drawn as hollow dots, no verdict.

What it shows: real ES matches grouped by how many resting orders each one traded with, 5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes, speed 10. Why it matters: classic reads one order per order swept and rt16 one node per 16, so this is where the design should pay if long sweeps happen in real flow; the n under each size says how often they do.

[Details](replay.html#sweeps)

### All messages: percentile spectrum (real ES flow)

![All messages: percentile spectrum (real ES flow)](png/highlight_replay_spectrum.png)

p50: rt16 31.0 ns vs classic 29.0 ns (+7%), a tie (under 10 ns apart).

p99: rt16 67.0 ns vs classic 62.0 ns (+8%), a tie (under 10 ns apart).

p99.9: rt16 149.6 ns vs classic 149.6 ns (+0%), a tie (under 10 ns apart).

What it shows: the latency of every message (adds, cancels, amends and matches) from its scheduled arrival to its completion, at each percentile. Why it matters: most real messages are adds and cancels, so this is the figure a client sees; the grey line is the harness with no book.

[Details](replay.html#spectrum)

### What the book adds: floor-subtracted spectrum (real ES flow)

![What the book adds: floor-subtracted spectrum (real ES flow)](png/highlight_replay_floorsub.png)

rt16 adds about 14 ns at p50 and 41 ns at p99 (median over passes).

classic adds about 12 ns at p50 and 35 ns at p99 (median over passes).

What it shows: the spectrum above with the no-book floor subtracted percentile by percentile, so what is left is roughly what the book adds. Why it matters: the floor is shared by both engines, so this is the part rt16 and classic can actually change. Cut at p99.5 because beyond it the floor is itself machine noise; at paced speeds it includes queueing. Approximate: percentiles do not subtract exactly.

[Details](replay.html#spectrum)

### Behind a big sweep (real ES flow)

![Behind a big sweep (real ES flow)](png/highlight_replay_behind.png)

Behind a big sweep (time) p99: rt16 434.6 ns vs classic 514.7 ns (-16%), the passes overlap, so no clear difference.

Behind a big sweep (next 64) p99: rt16 82.4 ns vs classic 71.5 ns (+15%), the passes overlap, so no clear difference.

What it shows: the messages queued just after a match that swept 16 or more orders (solid bars) against all other non-match messages (hatched). Why it matters: a long sweep holds the matcher for longer, and everything behind it waits; an engine whose sweeps are cheaper should show it here.

[Details](replay.html#behind)

### Throughput and headroom (real ES flow)

![Throughput and headroom (real ES flow)](png/highlight_replay_throughput.png)

Busy 15 min, 5 Nov: rt16 49.7M/s vs classic 57.1M/s (-13%), lower in every pass; the median rates are x18 (rt16) and x21 (classic) the ES peak of about 2.7M/s.

Busy 15 min, 24 Nov: rt16 48.7M/s vs classic 55.8M/s (-13%), lower in every pass; the median rates are x18 (rt16) and x21 (classic) the ES peak of about 2.7M/s.

Quiet hour, 24 Nov: rt16 51.0M/s vs classic 57.2M/s (-11%), lower in every pass; the median rates are x19 (rt16) and x21 (classic) the ES peak of about 2.7M/s.

What it shows: how many messages a second each engine gets through when every request is already waiting (one clock read per message included), against the busiest millisecond ES produced (a figure supplied with the replay work, not recomputed here). Why it matters: it says how much headroom each engine has over the real feed. The slower engine's median rate is x18 the ES peak at its lowest, so on these runs capacity is not the limit and the per-message difference is about latency.

[Details](replay.html#throughput)

## Synthetic workload (assumed size mixes)

In-process cost per message, large-size mix: rt16 27.9 ns vs classic 24.4 ns (+14%), higher in every pass.

In-process cost per message, mixed-size mix: rt16 30.7 ns vs classic 27.4 ns (+12%), higher in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p50: rt16 243.4 ns vs classic 275.6 ns (-12%), lower in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p99: rt16 965.4 ns vs classic 5.33 us (-82%), lower in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p99.9: rt16 1.97 us vs classic 10.29 us (-81%), lower in every pass.

rt16 is 12 to 14% slower per message than classic. At p50 rt16 is clearly lower in 2 of 32 unsaturated comparisons, clearly higher in 20, and not separable in 10. On the large-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 4 of 32, clearly higher in 21, and not separable in 7. On the mixed-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 29 of 32, clearly higher in 0, and not separable in 3. Which mix resembles real flow is not known: the size mixes are assumed, not fitted to real data, so the tail comparison should be read as 'it depends on how often long sweeps occur'.

## Verdict summary

| Question | busy 15 min, 5 Nov | busy 15 min, 24 Nov | quiet hour, 24 Nov |
|---|---|---|---|
| Typical message, p50 | rt16 31.0 ns vs classic 29.0 ns (+7%), tie | rt16 32.0 ns vs classic 30.0 ns (+7%), tie | rt16 32.0 ns vs classic 30.0 ns (+7%), tie |
| p99, all messages | rt16 67.0 ns vs classic 62.0 ns (+8%), tie | rt16 65.0 ns vs classic 60.0 ns (+8%), tie | rt16 60.0 ns vs classic 55.0 ns (+9%), tie |
| p99.9, all messages | rt16 149.6 ns vs classic 149.6 ns (+0%), tie | rt16 120.2 ns vs classic 115.5 ns (+4%), overlap | rt16 78.0 ns vs classic 75.0 ns (+4%), tie |
| A match that sweeps 1 order, mean | rt16 48.7 ns vs classic 44.4 ns (+10%), higher, holds | rt16 46.4 ns vs classic 42.8 ns (+9%), higher, holds | rt16 46.9 ns vs classic 44.0 ns (+7%), higher, holds |
| Sweeps of 8-15 orders, p99 | rt16 169.5 ns vs classic 202.6 ns (-16%), lower, holds | rt16 147.2 ns vs classic 172.8 ns (-15%), overlap | rt16 116.0 ns vs classic 129.3 ns (-10%), small sample (n=27) |
| Sweeps of 16-31 orders, p99 | rt16 232.5 ns vs classic 256.1 ns (-9%), overlap | rt16 242.9 ns vs classic 307.8 ns (-21%), lower, holds | rt16 115.0 ns vs classic 143.0 ns (-20%), small sample (n=8) |
| Sweeps of 32-63 orders, p99 | rt16 421.9 ns vs classic 455.0 ns (-7%), overlap | rt16 274.1 ns vs classic 341.8 ns (-20%), small sample (n=26) | - |
| Sweeps of 64+ orders, p99 | rt16 1.11 us vs classic 1.51 us (-27%), small sample (n=28) | rt16 562.0 ns vs classic 953.1 ns (-41%), small sample (n=6) | - |
| Behind a big sweep (within 10 us), p99 | rt16 434.6 ns vs classic 514.7 ns (-16%), overlap | rt16 318.2 ns vs classic 482.9 ns (-34%), lower, holds | - |
| Behind a big sweep (next 64), p99 | rt16 82.4 ns vs classic 71.5 ns (+15%), overlap | rt16 92.3 ns vs classic 74.3 ns (+24%), higher, holds | rt16 58.2 ns vs classic 53.0 ns (+10%), tie |
| Back-to-back rate | rt16 49.7M/s vs classic 57.1M/s (-13%), lower, holds | rt16 48.7M/s vs classic 55.8M/s (-13%), lower, holds | rt16 51.0M/s vs classic 57.2M/s (-11%), lower, holds |
| Oracle | mismatch rate 0.665% of 1,252,543 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |

Every row: [replay verdicts](replay_verdicts.html).

[What changed since 16 Dec](changes.html)
