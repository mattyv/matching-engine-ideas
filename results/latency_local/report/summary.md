# Latency run set summary

commit 75dde4c (dirty), profile performance, AC on mains, CPU AMD Ryzen AI 9 HX PRO 370 w/ Radeon 890M, date 2026-12-10 11:50:35
Machine: ThinkPad P14s Gen 6, Ryzen AI 9 HX PRO 370, core 2.

Pages: [Replay charts](replay.html), [Replay verdicts](replay_verdicts.html), [Synthetic: in-process](synthetic_inprocess.html), [Synthetic: Aeron](synthetic_aeron.html), [Counters](counters.html), [Terms and method](terms.html)
Full text of the verdict tables, terms and chart list: [details.md](details.md).

## Bottom line

Real CME E-mini S&P 500 futures (ES) flow, 3 windows, 5 passes each, rt16 against classic at speed 10. One ES book, hot in cache (the case least favourable to rt16).

Typical message (p50): rt16 is a tie (under 10 ns) in 3 of 3 windows (+3% to +6% against classic).

p99, all messages: rt16 is clearly lower in 2, not separable in 1 of 3 windows (-24% to -8% against classic).

p99.9, all messages: rt16 is not separable in 3 of 3 windows (-9% to +9% against classic).

Matches that swept 16 or more orders, p99: rt16 is clearly lower in 4 of 4 window-and-size cases (-81% to -69% against classic). (3 more had under 50 samples.)

Matches that swept 16 or more orders, mean: rt16 is clearly lower in 4 of 4 window-and-size cases (-54% to -34% against classic). (3 more had under 50 samples.)

Messages behind a big sweep, p99 (both definitions): rt16 is clearly lower in 2, clearly higher in 1, not separable in 2 of 5 window-and-definition cases (-69% to +18% against classic).

Back to back, rt16 does 35.1M/s to 35.8M/s and classic 50.4M/s to 51.6M/s; the busiest ES millisecond is about 2.7M messages a second (a supplied figure, not recomputed here), so both have x13 or more headroom.

On paced real flow (speed 1 and 10), p50 is a tie in all 6 window-speed cases; across the 82 other decisive comparisons classic is ahead in every pass in 1 and rt16 in 63 (classic's: behind sweep (next 64) p99, busy hour, 24 Nov at speed 10, 929 against 1097 ns). Back to back, classic does 50.4M/s to 51.6M/s and rt16 35.1M/s to 35.8M/s, with classic ahead in every pass in 3 of 3 windows, and its p99 and p99.9 are lower in every pass in 6 of 6 cases. Per-case detail is on the replay verdict page; the synthetic flow is on its own pages.

Correctness: both engines reproduce the venue's fills to a mismatch rate of 0.35% to 0.67% of aggressors (tolerance 1%, all windows within it), and their whole-day fill streams are identical.

## Highlights: real CME ES flow

### Match latency by sweep size (real ES flow)

![Match latency by sweep size (real ES flow)](png/highlight_replay_sweep.png)

Sweeps of 32-63 orders (115 matches), p99: rt16 725.8 ns vs classic 3.76 us (-81%), lower in every pass.

Sweeps of 32-63 orders (115 matches), mean: rt16 277.0 ns vs classic 601.9 ns (-54%), lower in every pass.

Sweeps of 16-31 orders (366 matches), p99: rt16 601.1 ns vs classic 2.13 us (-72%), lower in every pass.

Sweeps of 16-31 orders (366 matches), mean: rt16 217.1 ns vs classic 327.7 ns (-34%), lower in every pass.

Sweeps of 64+ orders have under 50 samples here: drawn as hollow dots, no verdict.

What it shows: real ES matches grouped by how many resting orders each one traded with, 24 Nov 2026 14:30-15:30 UTC, typical day, busiest hour, speed 10. Why it matters: classic reads one order per order swept and rt16 one node per 16, so this is where the design should pay if long sweeps happen in real flow; the n under each size says how often they do.

[Details](replay.html#sweeps)

### All messages: percentile spectrum (real ES flow)

![All messages: percentile spectrum (real ES flow)](png/highlight_replay_spectrum.png)

p50: rt16 38.0 ns vs classic 37.0 ns (+3%), a tie (under 10 ns apart).

p99: rt16 282.9 ns vs classic 306.3 ns (-8%), lower in every pass.

p99.9: rt16 3.37 us vs classic 3.47 us (-3%), the passes overlap, so no clear difference.

What it shows: the latency of every message (adds, cancels, amends and matches) from its scheduled arrival to its completion, at each percentile. Why it matters: most real messages are adds and cancels, so this is the figure a client sees; the grey line is the harness with no book.

[Details](replay.html#spectrum)

### What the book adds: floor-subtracted spectrum (real ES flow)

![What the book adds: floor-subtracted spectrum (real ES flow)](png/highlight_replay_floorsub.png)

rt16 adds about 19 ns at p50 and 254 ns at p99 (median over passes).

classic adds about 18 ns at p50 and 277 ns at p99 (median over passes).

What it shows: the spectrum above with the no-book floor subtracted percentile by percentile, so what is left is roughly what the book adds. Why it matters: the floor is shared by both engines, so this is the part rt16 and classic can actually change. Cut at p99.5 because beyond it the floor is itself machine noise; at paced speeds it includes queueing. Approximate: percentiles do not subtract exactly.

[Details](replay.html#spectrum)

### Behind a big sweep (real ES flow)

![Behind a big sweep (real ES flow)](png/highlight_replay_behind.png)

Behind a big sweep (time) p99: rt16 3.62 us vs classic 10.06 us (-64%), lower in every pass.

Behind a big sweep (next 64) p99: rt16 1.10 us vs classic 929.1 ns (+18%), higher in every pass.

What it shows: the messages queued just after a match that swept 16 or more orders (solid bars) against all other non-match messages (hatched). Why it matters: a long sweep holds the matcher for longer, and everything behind it waits; an engine whose sweeps are cheaper should show it here.

[Details](replay.html#behind)

### Throughput and headroom (real ES flow)

![Throughput and headroom (real ES flow)](png/highlight_replay_throughput.png)

Busy 15 min, 5 Nov: rt16 35.2M/s vs classic 50.4M/s (-30%), lower in every pass; the median rates are x13 (rt16) and x19 (classic) the ES peak of about 2.7M/s.

Busy hour, 24 Nov: rt16 35.1M/s vs classic 50.5M/s (-31%), lower in every pass; the median rates are x13 (rt16) and x19 (classic) the ES peak of about 2.7M/s.

Quiet hour, 24 Nov: rt16 35.8M/s vs classic 51.6M/s (-31%), lower in every pass; the median rates are x13 (rt16) and x19 (classic) the ES peak of about 2.7M/s.

What it shows: how many messages a second each engine can process with no timestamps, against the busiest millisecond ES produced (a figure supplied with the replay work, not recomputed here). Why it matters: both engines have far more headroom than the real feed needs, so the per-message difference is about latency, not capacity.

[Details](replay.html#throughput)

## Synthetic workload (assumed size mixes)

In-process cost per message, large-size mix: rt16 35.8 ns vs classic 31.0 ns (+15%), higher in every pass.

In-process cost per message, mixed-size mix: rt16 38.9 ns vs classic 36.3 ns (+7%), higher in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p50: rt16 520.9 ns vs classic 410.7 ns (+27%), higher in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p99: rt16 2.16 us vs classic 8.10 us (-73%), lower in every pass.

Aeron end to end, 10M messages/s, mixed-size mix, p99.9: rt16 5.66 us vs classic 16.38 us (-65%), the passes overlap, so no clear difference.

rt16 is 7 to 15% slower per message than classic, which is why its p50 trails. On the large-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 1 of 32, clearly higher in 13, and not separable in 18. On the mixed-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 23 of 32, clearly higher in 2, and not separable in 7. Which mix resembles real flow is not known: the size mixes are assumed, not fitted to real data, so the tail comparison should be read as 'it depends on how often long sweeps occur'.

## Verdict summary

| Question | busy 15 min, 5 Nov | busy hour, 24 Nov | quiet hour, 24 Nov |
|---|---|---|---|
| Typical message, p50 | rt16 38.0 ns vs classic 36.0 ns (+6%), tie | rt16 38.0 ns vs classic 37.0 ns (+3%), tie | rt16 39.0 ns vs classic 37.0 ns (+5%), tie |
| p99, all messages | rt16 294.4 ns vs classic 385.1 ns (-24%), lower, holds | rt16 282.9 ns vs classic 306.3 ns (-8%), lower, holds | rt16 236.5 ns vs classic 261.2 ns (-9%), overlap |
| p99.9, all messages | rt16 4.15 us vs classic 3.80 us (+9%), overlap | rt16 3.37 us vs classic 3.47 us (-3%), overlap | rt16 2.63 us vs classic 2.87 us (-9%), overlap |
| A match that sweeps 1 order, mean | rt16 86.4 ns vs classic 91.7 ns (-6%), overlap | rt16 84.2 ns vs classic 83.9 ns (+0%), overlap | rt16 86.9 ns vs classic 91.8 ns (-5%), overlap |
| Sweeps of 8-15 orders, p99 | rt16 428.8 ns vs classic 1.49 us (-71%), lower, holds | rt16 391.2 ns vs classic 1.17 us (-67%), lower, holds | rt16 283.5 ns vs classic 1.20 us (-76%), small sample (n=27) |
| Sweeps of 16-31 orders, p99 | rt16 570.5 ns vs classic 1.82 us (-69%), lower, holds | rt16 601.1 ns vs classic 2.13 us (-72%), lower, holds | rt16 209.4 ns vs classic 230.9 ns (-9%), small sample (n=8) |
| Sweeps of 32-63 orders, p99 | rt16 922.6 ns vs classic 3.68 us (-75%), lower, holds | rt16 725.8 ns vs classic 3.76 us (-81%), lower, holds | - |
| Sweeps of 64+ orders, p99 | rt16 3.17 us vs classic 13.96 us (-77%), small sample (n=28) | rt16 2.76 us vs classic 11.14 us (-75%), small sample (n=38) | - |
| Behind a big sweep (within 10 us), p99 | rt16 1.78 us vs classic 5.67 us (-69%), lower, holds | rt16 3.62 us vs classic 10.06 us (-64%), lower, holds | - |
| Behind a big sweep (next 64), p99 | rt16 805.4 ns vs classic 966.7 ns (-17%), overlap | rt16 1.10 us vs classic 929.1 ns (+18%), higher, holds | rt16 87.2 ns vs classic 76.1 ns (+14%), overlap |
| Back-to-back rate | rt16 35.2M/s vs classic 50.4M/s (-30%), lower, holds | rt16 35.1M/s vs classic 50.5M/s (-31%), lower, holds | rt16 35.8M/s vs classic 51.6M/s (-31%), lower, holds |
| Oracle | mismatch rate 0.665% of 1,252,543 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |

Every row: [replay verdicts](replay_verdicts.html).
