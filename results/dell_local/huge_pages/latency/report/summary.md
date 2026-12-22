# Latency run set summary

commit ? (?), governor performance, no_turbo 0, nohz_full 4-6, CPU 13th Gen Intel(R) Core(TM) i7-13700, date 2026-12-22 18:29:15
Machine: Dell OptiPlex SFF Plus 7010, Core i7-13700, core 4.

Run details: memory locked (Aeron runs) matcher 180 of 180, producer 180 of 180; WARNING lines in run.log 0; thermal throttle counts did not grow in any of 35 runs (over the whole run: core +0, package +0).

Pages: [Replay charts](replay.html), [Replay verdicts](replay_verdicts.html), [Synthetic: in-process](synthetic_inprocess.html), [Synthetic: Aeron](synthetic_aeron.html), [Counters](counters.html), [Terms and method](terms.html)
Full text of the verdict tables, terms and chart list: [details.md](details.md).

## Bottom line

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
