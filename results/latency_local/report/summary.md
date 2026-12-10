# Latency run set summary

commit 75dde4c (dirty), profile performance, AC on mains, CPU AMD Ryzen AI 9 HX PRO 370 w/ Radeon 890M, date 2026-12-10 11:50:35
Machine: ThinkPad P14s Gen 6, Ryzen AI 9 HX PRO 370, core 2.

## Highlights

### 1. Cost per message

![1. Cost per message](png/highlight_cost.png)

Large-size mix: rt16 35.8 ns vs classic 31.0 ns (+15%), higher in every pass.

Mixed-size mix: rt16 38.9 ns vs classic 36.3 ns (+7%), higher in every pass.

What it shows: the time the engine takes per message when messages are fed back to back, dot = median over seeds, whisker = min to max. Why it matters: this per-message cost is what sets p50 in every other chart here, so the engine that is slower per message trails at the median whatever it does in the tail.

### 2. Match cost by sweep length

![2. Match cost by sweep length](png/highlight_sweep.png)

Mixed-size mix: matches sweeping 1 order cost rt16 61 ns against classic's 49 ns (x1.24); at 8+ orders, 517 ns against 2065 ns (x0.25). 16% of this mix's matches sweep 4 or more orders.

Large-size mix: matches sweeping 1 order cost rt16 65 ns against classic's 50 ns (x1.30); at 4-7 orders, 159 ns against 309 ns (x0.51). 9% of this mix's matches sweep 4 or more orders.

What it shows: mean serialised latency of a match against how many resting orders it traded with. Why it matters: classic reads one 32-byte order per order swept, rt16 one node per 16, so a ratio that falls as the sweep grows is where rt16's design pays; how often long sweeps happen depends on the size mix, which is assumed here (see Terms).

### 3. Aeron percentile spectrum, mixed-size mix

![3. Aeron percentile spectrum, mixed-size mix](png/highlight_aeron_mixed.png)

p50: rt16 520.9 ns vs classic 410.7 ns (+27%), higher in every pass.

p99: rt16 2.16 us vs classic 8.10 us (-73%), lower in every pass.

p99.9: rt16 5.66 us vs classic 16.38 us (-65%), the passes overlap, so no clear difference.

In short: rt16 is lower at p99; rt16 is higher at p50; no clear difference at p99.9.

What it shows: latency from a message's arrival tick to its completion, through a real Aeron stream, at 10M messages/s. Why it matters: this mix has rare long sweeps, which are expensive for classic and set its tail; if real flow looks like this, the tail is where rt16 helps.

### 4. Aeron percentile spectrum, large-size mix

![4. Aeron percentile spectrum, large-size mix](png/highlight_aeron_large.png)

p50: rt16 410.7 ns vs classic 340.6 ns (+21%), higher in every pass.

p99: rt16 1.57 us vs classic 1.13 us (+39%), higher in every pass.

p99.9: rt16 6.77 us vs classic 4.00 us (+69%), the passes overlap, so no clear difference.

In short: rt16 is higher at p50, p99; no clear difference at p99.9.

What it shows: the same test with the large mix, where almost every match sweeps one or two orders. Why it matters: with short sweeps rt16's node reads buy nothing, so what remains is its higher per-message cost; this is the counterpoint to the mixed-mix chart.

### 5. The far tail

![5. The far tail](png/highlight_far_tail.png)

p99.99: rt16 14.12 us, classic 14.99 us, no-book floor 21.03 us.

max: rt16 35.63 us, classic 45.24 us, no-book floor 66.68 us.

Both engines are within a factor of two of the floor at p99.99, so the far tail is mostly the machine and the harness, not the book code.

What it shows: the far tail (p99.9, p99.99, max) of each engine next to the same test with no book (median over seeds, whisker = min to max). Why it matters: if the floor is as high as the engines, a slow max cannot be blamed on, or fixed in, the order book.

### Bottom line

rt16 is 7 to 15% slower per message than classic, which is why its p50 trails. On the large-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 1 of 32, clearly higher in 13, and not separable in 18. On the mixed-size mix, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly lower in 23 of 32, clearly higher in 2, and not separable in 7. Which mix resembles real flow is not known: the size mixes are assumed, not fitted to real data, so the tail comparison should be read as 'it depends on how often long sweeps occur'.

## Terms

- **Workload**: One-sided: sells rest on the book; buys arrive as IOC orders that only trade. Cancels and amends (amends are 20% of steps) hit resting sells.
- **Match**: One incoming IOC buy. It trades against resting sells, best price first and oldest first within a price, until it is filled or runs out of price; any rest is cancelled.
- **Sweep**: What one match does: walk the resting sells in time order, trading with each in turn. "A sweep of 8 orders" means one buy traded with 8 resting orders. A sweep can cross several price levels ("levels swept") and, in rt16, several 64-byte nodes of up to 16 orders each ("nodes read"). Classic reads one 32-byte order per order swept; rt16 reads one node per 16 and finds how many it fills with one compare on the running totals, which is why rt16's match cost grows far more slowly with sweep length.
- **Large mix**: Every resting order and every buy is 40-400 lots, so most sweeps touch 1-2 orders.
- **Mixed mix**: Resting sizes are assumed exchange-like: half are 1 lot, 2% are 200-1000 lots. Buys are the sum of two such draws, so one larger buy can sweep dozens of small orders. Not fitted to real data.
- **Single / burst N**: Arrival pattern in the load tests: single = evenly spaced messages; burst N = N messages arriving at the same instant, so p50 includes waiting behind the rest of the burst.
- **Saturated**: The engine cannot keep up with the offered rate, so latency measures the queue, not the engine. Such points are greyed and never get a verdict.
- **noop / noopblk**: The harness with no book: the floor that the machine, the harness and Aeron cost on their own.

## Verdicts

rt16 vs classic, median over passes; "holds" only if the sign of the difference is the same in every pass (ties under 10 ns for percentiles, at least 3 passes, 5 for Aeron, saturated panels excluded).

| set | mix | load | burst | metric | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|---|---|
| A | large | n/a | - | ns/msg | 31.0 ns/msg | 35.8 ns/msg | +15.5% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | add mean | 34.0 ns | 33.7 ns | -1.0% | 5 | overlap |
| A | large | n/a | - | cancel mean | 147.2 ns | 152.2 ns | +3.3% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | match mean | 118.4 ns | 92.0 ns | -22.3% | 5 | rt16 lower in every pass: holds |
| A | large | n/a | - | amend mean | 152.1 ns | 172.5 ns | +13.4% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | p50 | 40.0 ns | 40.0 ns | +0.0% | 5 | overlap |
| A | large | n/a | - | p99 | 388.9 ns | 400.7 ns | +3.0% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | p99.9 | 540.1 ns | 562.0 ns | +4.1% | 5 | overlap |
| A | mixed | n/a | - | ns/msg | 36.3 ns/msg | 38.9 ns/msg | +7.2% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | add mean | 35.0 ns | 32.9 ns | -6.1% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | cancel mean | 149.2 ns | 151.8 ns | +1.7% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | match mean | 205.0 ns | 110.0 ns | -46.4% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | amend mean | 157.2 ns | 166.4 ns | +5.9% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | p50 | 40.0 ns | 40.0 ns | +0.0% | 5 | tie |
| A | mixed | n/a | - | p99 | 400.7 ns | 388.9 ns | -2.9% | 5 | overlap |
| A | mixed | n/a | - | p99.9 | 1.76 us | 672.3 ns | -61.9% | 5 | rt16 lower in every pass: holds |
| B | large | 1M/s | 1 | p50 | 40.1 ns | 44.1 ns | +10.0% | 5 | tie |
| B | large | 1M/s | 1 | p99 | 464.9 ns | 466.9 ns | +0.4% | 5 | tie |
| B | large | 1M/s | 1 | p99.9 | 3.78 us | 4.00 us | +5.9% | 5 | overlap |
| B | large | 1M/s | 100 | p50 | 2.14 us | 2.30 us | +7.5% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99 | 5.34 us | 5.47 us | +2.4% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99.9 | 10.89 us | 11.07 us | +1.7% | 5 | overlap |
| B | large | 2M/s | 1 | p50 | 39.1 ns | 42.1 ns | +7.7% | 5 | tie |
| B | large | 2M/s | 1 | p99 | 436.8 ns | 437.8 ns | +0.2% | 5 | tie |
| B | large | 2M/s | 1 | p99.9 | 4.98 us | 5.19 us | +4.1% | 5 | overlap |
| B | large | 2M/s | 100 | p50 | 2.13 us | 2.33 us | +9.4% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99 | 4.73 us | 5.37 us | +13.6% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99.9 | 9.56 us | 9.98 us | +4.4% | 5 | overlap |
| B | large | 5M/s | 1 | p50 | 46.1 ns | 58.1 ns | +26.1% | 5 | overlap |
| B | large | 5M/s | 1 | p99 | 527.0 ns | 603.1 ns | +14.4% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 1 | p99.9 | 7.85 us | 6.47 us | -17.6% | 5 | overlap |
| B | large | 5M/s | 100 | p50 | 2.14 us | 2.10 us | -1.9% | 5 | overlap |
| B | large | 5M/s | 100 | p99 | 5.91 us | 5.23 us | -11.5% | 5 | rt16 lower in every pass: holds |
| B | large | 5M/s | 100 | p99.9 | 12.08 us | 11.04 us | -8.6% | 5 | overlap |
| B | large | 10M/s | 1 | p50 | 160.3 ns | 230.4 ns | +43.8% | 5 | saturated |
| B | large | 10M/s | 1 | p99 | 1.32 us | 1.91 us | +44.7% | 5 | saturated |
| B | large | 10M/s | 1 | p99.9 | 9.19 us | 20.46 us | +122.7% | 5 | saturated |
| B | large | 10M/s | 100 | p50 | 2.18 us | 2.29 us | +5.0% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99 | 4.69 us | 5.67 us | +20.9% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99.9 | 12.04 us | 12.74 us | +5.8% | 5 | overlap |
| B | large | 15M/s | 1 | p50 | 421.3 ns | 562.0 ns | +33.4% | 5 | saturated |
| B | large | 15M/s | 1 | p99 | 2.39 us | 6.18 us | +158.8% | 5 | saturated |
| B | large | 15M/s | 1 | p99.9 | 12.90 us | 69.54 us | +438.9% | 5 | saturated |
| B | large | 15M/s | 100 | p50 | 2.00 us | 2.16 us | +8.0% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99 | 5.11 us | 6.65 us | +30.2% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99.9 | 15.92 us | 28.50 us | +79.0% | 5 | overlap |
| B | large | 20M/s | 1 | p50 | 711.3 ns | 1.55 us | +118.3% | 5 | saturated |
| B | large | 20M/s | 1 | p99 | 11.13 us | 543.47 us | +4782.7% | 5 | saturated |
| B | large | 20M/s | 1 | p99.9 | 42.41 us | 560.44 us | +1221.5% | 5 | saturated |
| B | large | 20M/s | 100 | p50 | 1.94 us | 2.15 us | +10.8% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99 | 10.44 us | 165.66 us | +1487.0% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99.9 | 43.57 us | 184.70 us | +323.9% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 1 | p50 | 40.1 ns | 44.1 ns | +10.0% | 5 | tie |
| B | mixed | 1M/s | 1 | p99 | 621.1 ns | 484.9 ns | -21.9% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 1 | p99.9 | 8.19 us | 4.31 us | -47.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p50 | 2.20 us | 2.47 us | +12.3% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 100 | p99 | 10.22 us | 6.36 us | -37.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p99.9 | 17.28 us | 11.46 us | -33.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p50 | 39.1 ns | 44.1 ns | +12.8% | 5 | tie |
| B | mixed | 2M/s | 1 | p99 | 1.44 us | 494.9 ns | -65.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p99.9 | 9.35 us | 5.18 us | -44.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p50 | 2.24 us | 2.51 us | +12.1% | 5 | rt16 higher in every pass: holds |
| B | mixed | 2M/s | 100 | p99 | 10.28 us | 6.14 us | -40.3% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p99.9 | 17.48 us | 10.95 us | -37.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p50 | 47.1 ns | 55.1 ns | +17.0% | 5 | tie |
| B | mixed | 5M/s | 1 | p99 | 4.22 us | 936.2 ns | -77.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p99.9 | 12.05 us | 7.25 us | -39.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p50 | 2.02 us | 2.28 us | +12.9% | 5 | rt16 higher in every pass: holds |
| B | mixed | 5M/s | 100 | p99 | 9.88 us | 5.99 us | -39.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p99.9 | 17.21 us | 11.87 us | -31.0% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 1 | p50 | 200.4 ns | 230.4 ns | +15.0% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99 | 7.28 us | 2.26 us | -68.9% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99.9 | 15.89 us | 14.94 us | -6.0% | 5 | saturated |
| B | mixed | 10M/s | 100 | p50 | 2.32 us | 2.44 us | +5.2% | 5 | rt16 higher in every pass: holds |
| B | mixed | 10M/s | 100 | p99 | 12.49 us | 6.11 us | -51.1% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 100 | p99.9 | 42.36 us | 15.06 us | -64.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 1 | p50 | 538.5 ns | 679.2 ns | +26.1% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99 | 11.97 us | 7.08 us | -40.9% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99.9 | 20.35 us | 46.72 us | +129.6% | 5 | saturated |
| B | mixed | 15M/s | 100 | p50 | 2.24 us | 2.30 us | +2.7% | 5 | overlap |
| B | mixed | 15M/s | 100 | p99 | 13.46 us | 8.72 us | -35.3% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 100 | p99.9 | 23.38 us | 45.88 us | +96.2% | 5 | overlap |
| B | mixed | 20M/s | 1 | p50 | 2.65 us | 1.28 us | -51.7% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99 | 592.99 us | 407.00 us | -31.4% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99.9 | 636.10 us | 464.21 us | -27.0% | 5 | saturated |
| B | mixed | 20M/s | 100 | p50 | 2.77 us | 2.50 us | -9.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 20M/s | 100 | p99 | 85.12 us | 408.70 us | +380.2% | 5 | rt16 higher in every pass: holds |
| B | mixed | 20M/s | 100 | p99.9 | 123.01 us | 413.42 us | +236.1% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1 | p50 | 88.2 ns | 92.2 ns | +4.5% | 5 | tie |
| C | large | 1M/s | 1 | p99 | 506.9 ns | 506.9 ns | +0.0% | 5 | overlap |
| C | large | 1M/s | 1 | p99.9 | 2.16 us | 2.53 us | +16.8% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p50 | 2.96 us | 3.25 us | +9.8% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99 | 7.64 us | 8.41 us | +10.1% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99.9 | 26.60 us | 27.07 us | +1.8% | 5 | overlap |
| C | large | 1M/s | 1000 | p50 | 23.66 us | 26.27 us | +11.0% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99 | 63.48 us | 67.94 us | +7.0% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99.9 | 79.99 us | 86.09 us | +7.6% | 5 | overlap |
| C | large | 10M/s | 1 | p50 | 340.6 ns | 410.7 ns | +20.6% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1 | p99 | 1.13 us | 1.57 us | +39.0% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1 | p99.9 | 4.00 us | 6.77 us | +69.4% | 5 | overlap |
| C | large | 10M/s | 100 | p50 | 2.83 us | 3.00 us | +6.0% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p99 | 5.43 us | 5.92 us | +9.0% | 5 | overlap |
| C | large | 10M/s | 100 | p99.9 | 10.30 us | 9.80 us | -4.9% | 5 | overlap |
| C | large | 10M/s | 1000 | p50 | 21.23 us | 23.00 us | +8.4% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99 | 42.89 us | 47.25 us | +10.2% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99.9 | 51.37 us | 58.15 us | +13.2% | 5 | overlap |
| C | mixed | 1M/s | 1 | p50 | 86.2 ns | 90.2 ns | +4.6% | 5 | tie |
| C | mixed | 1M/s | 1 | p99 | 653.6 ns | 525.4 ns | -19.6% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1 | p99.9 | 6.85 us | 2.47 us | -63.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p50 | 3.03 us | 3.40 us | +12.2% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 100 | p99 | 13.48 us | 9.04 us | -33.0% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p99.9 | 27.19 us | 29.73 us | +9.4% | 5 | overlap |
| C | mixed | 1M/s | 1000 | p50 | 26.32 us | 28.34 us | +7.7% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 1000 | p99 | 74.71 us | 72.65 us | -2.8% | 5 | overlap |
| C | mixed | 1M/s | 1000 | p99.9 | 99.04 us | 92.98 us | -6.1% | 5 | overlap |
| C | mixed | 10M/s | 1 | p50 | 410.7 ns | 520.9 ns | +26.8% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 1 | p99 | 8.10 us | 2.16 us | -73.3% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1 | p99.9 | 16.38 us | 5.66 us | -65.4% | 5 | overlap |
| C | mixed | 10M/s | 100 | p50 | 2.96 us | 3.15 us | +6.4% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 100 | p99 | 11.70 us | 6.69 us | -42.8% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 100 | p99.9 | 19.25 us | 12.09 us | -37.2% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1000 | p50 | 23.57 us | 24.86 us | +5.5% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 1000 | p99 | 55.05 us | 50.68 us | -7.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1000 | p99.9 | 66.16 us | 63.17 us | -4.5% | 5 | overlap |

## Engine counters (separate untimed run, not a timing)

| counter | rt16blk / large (500 books) | rt16blk / mixed (500 books) |
|---|---|---|
| requests_add | 14239555 | 14771421 |
| requests_ioc | 920372 | 919494 |
| requests_cancel | 8240861 | 7705951 |
| requests_amend | 4599212 | 4603134 |
| requests_stale | 0 | 0 |
| requests_rejected_no_ticket | 0 | 0 |
| requests_rejected_no_node | 0 | 0 |
| blocks_by_size_1 | 0 | 0 |
| blocks_by_size_2_4 | 0 | 0 |
| blocks_by_size_5_8 | 0 | 0 |
| blocks_by_size_9_32 | 0 | 0 |
| blocks_by_size_33_plus | 31250 | 31250 |
| amend_unchanged | 0 | 0 |
| amend_shrunk_in_place | 3214452 | 1542447 |
| amend_requeued | 1384760 | 3060687 |
| amend_crossed | 0 | 0 |
| amend_rejected | 0 | 0 |
| add_joined_tail | 14588897 | 16408402 |
| add_new_node_tail_full | 839973 | 926029 |
| add_new_node_totals_overflow | 0 | 0 |
| add_new_node_tail_wide | 0 | 0 |
| add_new_level | 195445 | 497677 |
| add_wide_order | 0 | 0 |
| node_from_free_list | 566249 | 955617 |
| node_from_fresh | 469169 | 468089 |
| nodes_freed_at_head | 76468 | 128127 |
| nodes_freed_at_middle | 114908 | 134499 |
| nodes_freed_at_tail | 243204 | 258247 |
| nodes_freed_at_only | 131754 | 434766 |
| merge_triggers_head | 60695 | 66407 |
| merge_triggers_middle | 272668 | 312002 |
| merge_triggers_tail | 328697 | 349139 |
| merge_triggers_only | 1105 | 10673 |
| merges_due | 663164 | 738221 |
| folded_before | 81246 | 96616 |
| folded_after | 48404 | 54601 |
| skipped_refilled | 159 | 191 |
| skipped_other | 0 | 0 |
| failed | 533355 | 586813 |
| due_folded_at_head | 14326 | 16273 |
| due_folded_at_middle | 114900 | 134483 |
| due_folded_at_tail | 424 | 461 |
| due_folded_at_only | 0 | 0 |
| due_failed_at_head | 46369 | 50134 |
| due_failed_at_middle | 157768 | 177518 |
| due_failed_at_tail | 328119 | 348510 |
| due_failed_at_only | 1099 | 10651 |
| failed_before_no_neighbour | 47468 | 60785 |
| failed_before_wide | 0 | 0 |
| failed_before_too_full | 485887 | 526028 |
| failed_before_overflow | 0 | 0 |
| failed_after_no_neighbour | 329218 | 359161 |
| failed_after_wide | 0 | 0 |
| failed_after_too_full | 204137 | 227652 |
| failed_after_overflow | 0 | 0 |
| orders_moved_in_folds | 1037199 | 1209734 |
| matches | 920372 | 919494 |
| match_nodes_read_1 | 781079 | 699801 |
| match_nodes_read_2 | 133936 | 145707 |
| match_nodes_read_3 | 5336 | 40189 |
| match_nodes_read_4 | 21 | 15319 |
| match_nodes_read_5 | 0 | 6903 |
| match_nodes_read_6 | 0 | 4056 |
| match_nodes_read_7 | 0 | 2497 |
| match_nodes_read_8 | 0 | 1666 |
| match_nodes_read_9_plus | 0 | 3356 |
| match_levels_swept_1 | 837933 | 730507 |
| match_levels_swept_2 | 81987 | 135812 |
| match_levels_swept_3 | 452 | 35160 |
| match_levels_swept_4_plus | 0 | 18015 |
| orders_traded | 1914401 | 2920364 |
| levels_created | 195445 | 497677 |
| levels_emptied_by_match | 83306 | 288619 |
| levels_emptied_by_cancel | 48448 | 146147 |
| live_nodes | 469084 | 468067 |
| live_orders | 4999998 | 4999997 |
| wide_nodes | 0 | 0 |
| levels_with_orders | 63691 | 62911 |
| node_fill_head_1 | 101 | 136 |
| node_fill_head_2 | 310 | 435 |
| node_fill_head_3 | 934 | 956 |
| node_fill_head_4 | 1978 | 1922 |
| node_fill_head_5 | 3177 | 2760 |
| node_fill_head_6 | 4453 | 3724 |
| node_fill_head_7 | 5027 | 4141 |
| node_fill_head_8 | 5179 | 4722 |
| node_fill_head_9 | 7530 | 7794 |
| node_fill_head_10 | 6737 | 7371 |
| node_fill_head_11 | 6891 | 7205 |
| node_fill_head_12 | 6624 | 6835 |
| node_fill_head_13 | 5810 | 5457 |
| node_fill_head_14 | 4519 | 4076 |
| node_fill_head_15 | 2736 | 2409 |
| node_fill_head_16 | 1164 | 1135 |
| node_fill_middle_1 | 46 | 85 |
| node_fill_middle_2 | 305 | 321 |
| node_fill_middle_3 | 994 | 1089 |
| node_fill_middle_4 | 2567 | 2669 |
| node_fill_middle_5 | 5300 | 5308 |
| node_fill_middle_6 | 9015 | 9025 |
| node_fill_middle_7 | 13968 | 13640 |
| node_fill_middle_8 | 18915 | 18403 |
| node_fill_middle_9 | 49484 | 48297 |
| node_fill_middle_10 | 44536 | 45169 |
| node_fill_middle_11 | 41334 | 42163 |
| node_fill_middle_12 | 38760 | 39303 |
| node_fill_middle_13 | 35880 | 36012 |
| node_fill_middle_14 | 32080 | 32051 |
| node_fill_middle_15 | 27323 | 27757 |
| node_fill_middle_16 | 21716 | 22786 |
| node_fill_tail_1 | 3544 | 3376 |
| node_fill_tail_2 | 3544 | 3464 |
| node_fill_tail_3 | 3575 | 3499 |
| node_fill_tail_4 | 3660 | 3632 |
| node_fill_tail_5 | 3796 | 3617 |
| node_fill_tail_6 | 3940 | 3741 |
| node_fill_tail_7 | 3909 | 3724 |
| node_fill_tail_8 | 3989 | 3991 |
| node_fill_tail_9 | 3938 | 4037 |
| node_fill_tail_10 | 4180 | 3910 |
| node_fill_tail_11 | 4251 | 4022 |
| node_fill_tail_12 | 4441 | 3978 |
| node_fill_tail_13 | 4355 | 4369 |
| node_fill_tail_14 | 4463 | 4174 |
| node_fill_tail_15 | 4255 | 4202 |
| node_fill_tail_16 | 3330 | 3342 |
| node_fill_only_1 | 177 | 587 |
| node_fill_only_2 | 116 | 308 |
| node_fill_only_3 | 51 | 219 |
| node_fill_only_4 | 42 | 148 |
| node_fill_only_5 | 25 | 112 |
| node_fill_only_6 | 13 | 88 |
| node_fill_only_7 | 14 | 58 |
| node_fill_only_8 | 4 | 57 |
| node_fill_only_9 | 5 | 57 |
| node_fill_only_10 | 4 | 30 |
| node_fill_only_11 | 11 | 35 |
| node_fill_only_12 | 7 | 29 |
| node_fill_only_13 | 12 | 33 |
| node_fill_only_14 | 20 | 30 |
| node_fill_only_15 | 11 | 31 |
| node_fill_only_16 | 9 | 11 |
| nodes_per_level_1 | 521 | 1833 |
| nodes_per_level_2 | 3211 | 1797 |
| nodes_per_level_3 | 13189 | 9527 |
| nodes_per_level_4 | 11664 | 11573 |
| nodes_per_level_5 | 8168 | 9113 |
| nodes_per_level_6 | 6063 | 6562 |
| nodes_per_level_7 | 4111 | 4858 |
| nodes_per_level_8 | 3120 | 3465 |
| nodes_per_level_9_plus | 13644 | 14183 |
| tickets_issued | 5000027 | 5000025 |
| tickets_retired | 0 | 0 |
| books_with_orders | 500 | 500 |
| max_nodes_per_book | 20693 | 21029 |
| max_orders_per_book | 228504 | 231566 |
| max_levels_per_book | 128 | 128 |
| max_span_ticks | 127 | 127 |
| sum_span_ticks | 63235 | 63015 |
| busiest_book | 1 | 1 |

## Charts

- [spectrum_A_large](png/spectrum_A_large.png) (1. Percentile spectrum)
- [spectrum_A_mixed](png/spectrum_A_mixed.png) (1. Percentile spectrum)
- [spectrum_B_large](png/spectrum_B_large.png) (1. Percentile spectrum)
- [spectrum_B_mixed](png/spectrum_B_mixed.png) (1. Percentile spectrum)
- [spectrum_C_large](png/spectrum_C_large.png) (1. Percentile spectrum)
- [spectrum_C_mixed](png/spectrum_C_mixed.png) (1. Percentile spectrum)
- [load_B_large_burst1](png/load_B_large_burst1.png) (2. Latency vs offered load)
- [load_B_large_burst100](png/load_B_large_burst100.png) (2. Latency vs offered load)
- [load_B_mixed_burst1](png/load_B_mixed_burst1.png) (2. Latency vs offered load)
- [load_B_mixed_burst100](png/load_B_mixed_burst100.png) (2. Latency vs offered load)
- [load_C_large_burst1](png/load_C_large_burst1.png) (2. Latency vs offered load)
- [load_C_large_burst100](png/load_C_large_burst100.png) (2. Latency vs offered load)
- [load_C_large_burst1000](png/load_C_large_burst1000.png) (2. Latency vs offered load)
- [load_C_mixed_burst1](png/load_C_mixed_burst1.png) (2. Latency vs offered load)
- [load_C_mixed_burst100](png/load_C_mixed_burst100.png) (2. Latency vs offered load)
- [load_C_mixed_burst1000](png/load_C_mixed_burst1000.png) (2. Latency vs offered load)
- [pertype_A_large_0_0](png/pertype_A_large_0_0.png) (3. Per-type spectrum)
- [pertype_A_mixed_0_0](png/pertype_A_mixed_0_0.png) (3. Per-type spectrum)
- [pertype_B_large_10000000_1](png/pertype_B_large_10000000_1.png) (3. Per-type spectrum)
- [pertype_B_large_10000000_100](png/pertype_B_large_10000000_100.png) (3. Per-type spectrum)
- [pertype_B_mixed_10000000_1](png/pertype_B_mixed_10000000_1.png) (3. Per-type spectrum)
- [pertype_B_mixed_10000000_100](png/pertype_B_mixed_10000000_100.png) (3. Per-type spectrum)
- [pertype_C_large_10000000_1](png/pertype_C_large_10000000_1.png) (3. Per-type spectrum)
- [pertype_C_large_1000000_1](png/pertype_C_large_1000000_1.png) (3. Per-type spectrum)
- [pertype_C_large_10000000_100](png/pertype_C_large_10000000_100.png) (3. Per-type spectrum)
- [pertype_C_mixed_10000000_1](png/pertype_C_mixed_10000000_1.png) (3. Per-type spectrum)
- [pertype_C_mixed_1000000_1](png/pertype_C_mixed_1000000_1.png) (3. Per-type spectrum)
- [pertype_C_mixed_10000000_100](png/pertype_C_mixed_10000000_100.png) (3. Per-type spectrum)
- [cost_large](png/cost_large.png) (4. Per-message cost)
- [cost_mixed](png/cost_mixed.png) (4. Per-message cost)
- [heatmap_large](png/heatmap_large.png) (5. Where rt16 wins and loses)
- [heatmap_mixed](png/heatmap_mixed.png) (5. Where rt16 wins and loses)
- [floor_A_large](png/floor_A_large.png) (6. Engine minus noop floor)
- [floor_A_mixed](png/floor_A_mixed.png) (6. Engine minus noop floor)
- [floor_B_large](png/floor_B_large.png) (6. Engine minus noop floor)
- [floor_B_mixed](png/floor_B_mixed.png) (6. Engine minus noop floor)
- [floor_C_large](png/floor_C_large.png) (6. Engine minus noop floor)
- [floor_C_mixed](png/floor_C_mixed.png) (6. Engine minus noop floor)
