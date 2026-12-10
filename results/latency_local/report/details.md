# Latency run set: details

Front page text: [summary.md](summary.md).

## Replay: windows

| window | when | timed messages | venue time | wall clock at speed 1 | wall clock at speed 10 | oracle and engine agreement |
|---|---|---|---|---|---|---|
| busy 15 min, 5 Nov | 5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes | 1,829,015 | 900 s | 97.7 s (gaps cut to 100us) | 34.5 s (gaps cut to 1ms) | mismatch rate 0.665% of 1,252,543 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |
| busy hour, 24 Nov | 24 Nov 2026 14:30-15:30 UTC, typical day, busiest hour | 5,113,772 | 3,600 s | 299.0 s (gaps cut to 100us) | 112.7 s (gaps cut to 1ms) | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |
| quiet hour, 24 Nov | 24 Nov 2026 04:00-05:00 UTC, quiet overnight hour | 197,382 | 3,600 s | 15.2 s (gaps cut to 100us) | 7.7 s (gaps cut to 1ms) | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |

## Replay: headroom over the ES peak

| window | engine | back-to-back rate (min / median / max) | headroom over the ES peak |
|---|---|---|---|
| busy 15 min, 5 Nov | rt16 | 35.0M/s / 35.2M/s / 35.4M/s | x13 (median) |
| busy 15 min, 5 Nov | classic | 49.3M/s / 50.4M/s / 50.7M/s | x19 (median) |
| busy hour, 24 Nov | rt16 | 34.7M/s / 35.1M/s / 35.2M/s | x13 (median) |
| busy hour, 24 Nov | classic | 49.5M/s / 50.5M/s / 50.5M/s | x19 (median) |
| quiet hour, 24 Nov | rt16 | 34.4M/s / 35.8M/s / 36.0M/s | x13 (median) |
| quiet hour, 24 Nov | classic | 46.1M/s / 51.6M/s / 51.9M/s | x19 (median) |

## Replay verdicts

rt16 against classic on each metric: median over passes. "holds" only if rt16 is lower in every pass, or higher in every pass (paired by pass); otherwise "overlap". Percentile differences under one clock tick (10 ns) count as ties. Fewer than 3 passes: "too few passes". A group with under 50 samples is "small sample" and never "holds". Runs where the engine was late for more than half of its schedule are "saturated". Metrics: p50, p99 and p99.9 of all messages; mean and p99 per sweep size; p99 of the messages behind a big sweep by both definitions; back-to-back rate. Speed 10 and 1 measure latency with queueing from the real arrival pattern; back to back measures service time.

### busy 15 min, 5 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 1,829,015 | 37.0 ns | 38.0 ns | +2.7% | 5 | tie |
| speed 1 (real time) | all messages p99 | 1,829,015 | 404.7 ns | 303.3 ns | -25.1% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | all messages p99.9 | 1,829,015 | 3.84 us | 3.76 us | -2.0% | 5 | overlap |
| speed 1 (real time) | sweep 1 mean | 54,065 | 90.7 ns | 86.8 ns | -4.3% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 54,065 | 477.9 ns | 289.0 ns | -39.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 mean | 22,333 | 98.3 ns | 93.6 ns | -4.8% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 22,333 | 380.2 ns | 247.4 ns | -34.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 mean | 8,812 | 135.7 ns | 105.5 ns | -22.2% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 8,812 | 722.8 ns | 326.1 ns | -54.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 mean | 1,941 | 231.6 ns | 130.9 ns | -43.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 1,941 | 1.69 us | 566.5 ns | -66.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 mean | 307 | 373.2 ns | 193.5 ns | -48.2% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 307 | 2.11 us | 645.1 ns | -69.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 mean | 107 | 812.6 ns | 372.4 ns | -54.2% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 p99 | 107 | 4.33 us | 1.43 us | -67.1% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 64+ mean | 28 | 3.65 us | 1.02 us | -71.9% | 5 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 28 | 15.10 us | 3.31 us | -78.1% | 5 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 167 | 14.09 us | 2.45 us | -82.6% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | behind sweep (next 64) p99 | 26,479 | 454.8 ns | 422.2 ns | -7.2% | 5 | overlap |
| speed 10 | all messages p50 | 1,829,015 | 36.0 ns | 38.0 ns | +5.6% | 5 | tie |
| speed 10 | all messages p99 | 1,829,015 | 385.1 ns | 294.4 ns | -23.6% | 5 | rt16 lower in every pass: holds |
| speed 10 | all messages p99.9 | 1,829,015 | 3.80 us | 4.15 us | +9.4% | 5 | overlap |
| speed 10 | sweep 1 mean | 54,065 | 91.7 ns | 86.4 ns | -5.8% | 5 | overlap |
| speed 10 | sweep 1 p99 | 54,065 | 440.8 ns | 287.0 ns | -34.9% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 mean | 22,333 | 95.5 ns | 88.8 ns | -6.9% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 22,333 | 334.6 ns | 203.4 ns | -39.2% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 mean | 8,812 | 123.3 ns | 100.0 ns | -18.9% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 8,812 | 589.6 ns | 277.0 ns | -53.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 mean | 1,941 | 189.7 ns | 123.3 ns | -35.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 1,941 | 1.49 us | 428.8 ns | -71.2% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 mean | 307 | 309.2 ns | 183.1 ns | -40.8% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 307 | 1.82 us | 570.5 ns | -68.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 mean | 107 | 650.3 ns | 301.2 ns | -53.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 p99 | 107 | 3.68 us | 922.6 ns | -74.9% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 64+ mean | 28 | 2.60 us | 828.8 ns | -68.2% | 5 | small sample |
| speed 10 | sweep 64+ p99 | 28 | 13.96 us | 3.17 us | -77.3% | 5 | small sample |
| speed 10 | behind sweep (time) p99 | 493 | 5.67 us | 1.78 us | -68.6% | 5 | rt16 lower in every pass: holds |
| speed 10 | behind sweep (next 64) p99 | 26,479 | 966.7 ns | 805.4 ns | -16.7% | 5 | overlap |
| back to back | all messages p50 | 1,829,015 | 20.0 ns | 30.0 ns | +50.0% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99 | 1,829,015 | 50.0 ns | 109.9 ns | +119.8% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99.9 | 1,829,015 | 100.0 ns | 199.7 ns | +99.7% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 mean | 54,065 | 40.1 ns | 49.5 ns | +23.5% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 54,065 | 60.1 ns | 130.2 ns | +116.7% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 mean | 22,333 | 49.2 ns | 54.5 ns | +10.7% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 22,333 | 70.1 ns | 140.2 ns | +100.0% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 4-7 mean | 8,812 | 58.8 ns | 60.5 ns | +2.8% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 4-7 p99 | 8,812 | 90.2 ns | 140.2 ns | +55.6% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 8-15 mean | 1,941 | 76.0 ns | 77.2 ns | +1.5% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 8-15 p99 | 1,941 | 130.2 ns | 160.3 ns | +23.1% | 5 | overlap |
| back to back | sweep 16-31 mean | 307 | 132.4 ns | 128.0 ns | -3.3% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 307 | 220.4 ns | 190.3 ns | -13.6% | 5 | overlap |
| back to back | sweep 32-63 mean | 107 | 227.1 ns | 201.2 ns | -11.4% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 p99 | 107 | 340.6 ns | 280.5 ns | -17.6% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 64+ mean | 28 | 565.3 ns | 428.3 ns | -24.2% | 5 | small sample |
| back to back | sweep 64+ p99 | 28 | 1.36 us | 1.07 us | -21.3% | 5 | small sample |
| back to back | behind sweep (next 64) p99 | 26,479 | 40.1 ns | 100.2 ns | +150.0% | 5 | rt16 higher in every pass: holds |
| back to back | back-to-back rate | - | 50.4M/s | 35.2M/s | -30.1% | 5 | rt16 lower in every pass: holds |

### busy hour, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 5,113,772 | 37.0 ns | 39.0 ns | +5.4% | 5 | tie |
| speed 1 (real time) | all messages p99 | 5,113,772 | 338.4 ns | 294.4 ns | -13.0% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | all messages p99.9 | 5,113,772 | 2.96 us | 2.63 us | -11.3% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 1 mean | 129,767 | 90.2 ns | 86.6 ns | -4.0% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 129,767 | 562.0 ns | 318.6 ns | -43.3% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 mean | 41,447 | 104.5 ns | 94.6 ns | -9.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 41,447 | 539.5 ns | 293.5 ns | -45.6% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 mean | 10,730 | 136.8 ns | 107.7 ns | -21.3% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 10,730 | 863.5 ns | 372.2 ns | -56.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 mean | 2,483 | 209.6 ns | 125.7 ns | -40.0% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 2,483 | 1.31 us | 482.9 ns | -63.3% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 mean | 366 | 468.1 ns | 198.8 ns | -57.5% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 366 | 2.59 us | 681.2 ns | -73.7% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 mean | 115 | 798.2 ns | 304.2 ns | -61.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 p99 | 115 | 4.30 us | 1.17 us | -72.8% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 64+ mean | 38 | 3.79 us | 898.7 ns | -76.3% | 5 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 38 | 15.72 us | 3.24 us | -79.4% | 5 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 75 | 19.17 us | 5.06 us | -73.6% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | behind sweep (next 64) p99 | 31,722 | 523.9 ns | 474.4 ns | -9.5% | 5 | rt16 lower in every pass: holds |
| speed 10 | all messages p50 | 5,113,772 | 37.0 ns | 38.0 ns | +2.7% | 5 | tie |
| speed 10 | all messages p99 | 5,113,772 | 306.3 ns | 282.9 ns | -7.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | all messages p99.9 | 5,113,772 | 3.47 us | 3.37 us | -2.9% | 5 | overlap |
| speed 10 | sweep 1 mean | 129,767 | 83.9 ns | 84.2 ns | +0.3% | 5 | overlap |
| speed 10 | sweep 1 p99 | 129,767 | 442.3 ns | 284.5 ns | -35.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 mean | 41,447 | 96.6 ns | 90.4 ns | -6.4% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 41,447 | 422.2 ns | 251.9 ns | -40.3% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 mean | 10,730 | 124.1 ns | 106.3 ns | -14.3% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 10,730 | 727.8 ns | 296.5 ns | -59.3% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 mean | 2,483 | 181.6 ns | 123.5 ns | -32.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 2,483 | 1.17 us | 391.2 ns | -66.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 mean | 366 | 327.7 ns | 217.1 ns | -33.8% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 366 | 2.13 us | 601.1 ns | -71.8% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 mean | 115 | 601.9 ns | 277.0 ns | -54.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 p99 | 115 | 3.76 us | 725.8 ns | -80.7% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 64+ mean | 38 | 2.55 us | 797.1 ns | -68.7% | 5 | small sample |
| speed 10 | sweep 64+ p99 | 38 | 11.14 us | 2.76 us | -75.2% | 5 | small sample |
| speed 10 | behind sweep (time) p99 | 251 | 10.06 us | 3.62 us | -64.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | behind sweep (next 64) p99 | 31,722 | 929.1 ns | 1.10 us | +18.1% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p50 | 5,113,772 | 20.0 ns | 30.0 ns | +50.0% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99 | 5,113,772 | 50.0 ns | 90.0 ns | +80.0% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99.9 | 5,113,772 | 80.0 ns | 199.7 ns | +149.6% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 mean | 129,767 | 39.9 ns | 49.1 ns | +23.0% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 129,767 | 60.1 ns | 130.2 ns | +116.7% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 mean | 41,447 | 49.8 ns | 54.9 ns | +10.1% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 41,447 | 70.1 ns | 140.2 ns | +100.0% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 4-7 mean | 10,730 | 62.5 ns | 64.3 ns | +3.0% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 4-7 p99 | 10,730 | 99.7 ns | 140.2 ns | +40.7% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 8-15 mean | 2,483 | 81.7 ns | 79.2 ns | -3.1% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 8-15 p99 | 2,483 | 140.2 ns | 150.3 ns | +7.1% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 16-31 mean | 366 | 144.9 ns | 139.4 ns | -3.8% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 366 | 280.5 ns | 220.4 ns | -21.4% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 mean | 115 | 235.3 ns | 205.3 ns | -12.7% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 p99 | 115 | 410.7 ns | 300.5 ns | -26.8% | 5 | rt16 lower in every pass: holds |
| back to back | sweep 64+ mean | 38 | 573.1 ns | 380.4 ns | -33.6% | 5 | small sample |
| back to back | sweep 64+ p99 | 38 | 1.39 us | 741.3 ns | -46.8% | 5 | small sample |
| back to back | behind sweep (next 64) p99 | 31,722 | 40.1 ns | 100.2 ns | +150.0% | 5 | rt16 higher in every pass: holds |
| back to back | back-to-back rate | - | 50.5M/s | 35.1M/s | -30.5% | 5 | rt16 lower in every pass: holds |

### quiet hour, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 197,382 | 38.0 ns | 39.0 ns | +2.6% | 5 | tie |
| speed 1 (real time) | all messages p99 | 197,382 | 291.4 ns | 280.1 ns | -3.9% | 5 | overlap |
| speed 1 (real time) | all messages p99.9 | 197,382 | 2.87 us | 2.76 us | -3.9% | 5 | overlap |
| speed 1 (real time) | sweep 1 mean | 2,354 | 86.0 ns | 91.1 ns | +5.8% | 5 | overlap |
| speed 1 (real time) | sweep 1 p99 | 2,354 | 390.2 ns | 332.6 ns | -14.8% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 mean | 666 | 98.1 ns | 106.6 ns | +8.6% | 5 | overlap |
| speed 1 (real time) | sweep 2-3 p99 | 666 | 503.9 ns | 227.4 ns | -54.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 mean | 127 | 133.5 ns | 108.2 ns | -18.9% | 5 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 127 | 412.7 ns | 260.5 ns | -36.9% | 5 | overlap |
| speed 1 (real time) | sweep 8-15 mean | 27 | 297.8 ns | 139.9 ns | -53.0% | 5 | small sample |
| speed 1 (real time) | sweep 8-15 p99 | 27 | 1.09 us | 283.5 ns | -73.9% | 5 | small sample |
| speed 1 (real time) | sweep 16-31 mean | 8 | 292.4 ns | 167.4 ns | -42.7% | 5 | small sample |
| speed 1 (real time) | sweep 16-31 p99 | 8 | 365.7 ns | 197.9 ns | -45.9% | 5 | small sample |
| speed 1 (real time) | behind sweep (next 64) p99 | 494 | 143.3 ns | 79.1 ns | -44.8% | 5 | overlap |
| speed 10 | all messages p50 | 197,382 | 37.0 ns | 39.0 ns | +5.4% | 5 | tie |
| speed 10 | all messages p99 | 197,382 | 261.2 ns | 236.5 ns | -9.5% | 5 | overlap |
| speed 10 | all messages p99.9 | 197,382 | 2.87 us | 2.63 us | -8.6% | 5 | overlap |
| speed 10 | sweep 1 mean | 2,354 | 91.8 ns | 86.9 ns | -5.3% | 5 | overlap |
| speed 10 | sweep 1 p99 | 2,354 | 349.1 ns | 237.4 ns | -32.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 mean | 666 | 89.7 ns | 85.5 ns | -4.7% | 5 | overlap |
| speed 10 | sweep 2-3 p99 | 666 | 382.2 ns | 209.4 ns | -45.2% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 mean | 127 | 119.6 ns | 101.9 ns | -14.8% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 127 | 348.6 ns | 191.8 ns | -45.0% | 5 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 mean | 27 | 272.2 ns | 130.9 ns | -51.9% | 5 | small sample |
| speed 10 | sweep 8-15 p99 | 27 | 1.20 us | 283.5 ns | -76.4% | 5 | small sample |
| speed 10 | sweep 16-31 mean | 8 | 259.3 ns | 175.0 ns | -32.5% | 5 | small sample |
| speed 10 | sweep 16-31 p99 | 8 | 230.9 ns | 209.4 ns | -9.3% | 5 | small sample |
| speed 10 | behind sweep (next 64) p99 | 494 | 76.1 ns | 87.2 ns | +14.5% | 5 | overlap |
| back to back | all messages p50 | 197,382 | 20.0 ns | 30.0 ns | +50.0% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99 | 197,382 | 50.0 ns | 70.0 ns | +40.0% | 5 | rt16 higher in every pass: holds |
| back to back | all messages p99.9 | 197,382 | 80.0 ns | 170.3 ns | +112.9% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 mean | 2,354 | 42.3 ns | 50.9 ns | +20.2% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 2,354 | 70.1 ns | 100.2 ns | +42.8% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 mean | 666 | 52.3 ns | 57.3 ns | +9.4% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 666 | 80.1 ns | 130.2 ns | +62.5% | 5 | rt16 higher in every pass: holds |
| back to back | sweep 4-7 mean | 127 | 70.3 ns | 72.1 ns | +2.6% | 5 | overlap |
| back to back | sweep 4-7 p99 | 127 | 100.2 ns | 110.2 ns | +10.0% | 5 | overlap |
| back to back | sweep 8-15 mean | 27 | 93.1 ns | 93.5 ns | +0.4% | 5 | small sample |
| back to back | sweep 8-15 p99 | 27 | 120.2 ns | 130.2 ns | +8.3% | 5 | small sample |
| back to back | sweep 16-31 mean | 8 | 139.0 ns | 131.5 ns | -5.4% | 5 | small sample |
| back to back | sweep 16-31 p99 | 8 | 160.3 ns | 170.3 ns | +6.3% | 5 | small sample |
| back to back | behind sweep (next 64) p99 | 494 | 40.1 ns | 60.1 ns | +50.0% | 5 | rt16 higher in every pass: holds |
| back to back | back-to-back rate | - | 51.6M/s | 35.8M/s | -30.7% | 5 | rt16 lower in every pass: holds |

## Synthetic verdicts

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

## Terms

- **Replay**: Real CME ES order flow (front month, Databento market-by-order data, see Source) fed to each engine message by message at the venue's own timestamps, one ES book per engine, hot in cache (the case least favourable to rt16). Latency is completion time minus the message's scheduled arrival, so waiting in a queue counts. A match is an add that crosses the book.
- **Source**: CME E-mini S&P 500 futures (ES): the standard-size S&P 500 index future, $50 times the index, tick 0.25 points ($12.50), one of the most traded futures in the world (Micro E-mini, MES, is a tenth the size and not used here). Front month by volume (Databento continuous symbol ES.v.0, in November the December 2026 contract). Market-by-order feed from Databento (dataset GLBX.MDP3, schema mbo). Days: 5 Nov 2026 (a sell-off day) and 24 Nov 2026 (a typical day). scripts/es_to_requests.py turns it into engine requests and changes the feed in these ways: a cancel stamped in the same instant as a trade or crossing add just before it is moved ahead of that trade (self-match prevention shows up after the trade in the feed); an iceberg reload (a modify of an order already used up) becomes a new resting add; an order's hidden quantity is clamped to the size shown (the engine has no hidden size); a modify that restates what we already hold (an echo amend) is dropped; orders outside a 4096-tick price band are dropped.
- **Window**: The slice of the day that is timed. Everything before it is replayed untimed to build the book. Here: busy15 = 5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes; busy1h = 24 Nov 2026 14:30-15:30 UTC, typical day, busiest hour; quiet1h = 24 Nov 2026 04:00-05:00 UTC, quiet overnight hour.
- **speed / max_gap**: Replay speed divides the gaps between the venue's timestamps: speed 1 is real time, speed 10 is ten times as dense, so queues form. max_gap first caps any single gap (for example 1 ms) so quiet stretches do not stall the run; the cap is applied before the speed divisor. Speed max (back to back) ignores timestamps and measures service time and throughput: nothing queues there.
- **Oracle**: The venue's own fills for every aggressor, from the feed. After a run the harness compares each aggressor's engine fills with the venue's (count, resting order, quantity). Up to 1% of aggressors may differ, because the converter cannot reproduce every detail; aggressors that hit an order the converter dropped (tainted) are not compared. The report also checks that rt16 and classic produce an identical whole-day fill stream: where they agree with each other, a mismatch with the venue comes from the data or the converter, not from one engine.
- **Behind a big sweep**: Non-match messages that follow a match which swept 16 or more orders, counted two ways. By time: the message arrives within 10 us after the sweep. Next 64: it is among the 64 messages after the sweep. They are compared with all other non-match messages. The question is whether a long sweep delays the messages queued behind it. The time version needs timestamps, so it does not exist at speed max.
- **Workload**: One-sided: sells rest on the book; buys arrive as IOC orders that only trade. Cancels and amends (amends are 20% of steps) hit resting sells.
- **Match**: One incoming IOC buy. It trades against resting sells, best price first and oldest first within a price, until it is filled or runs out of price; any rest is cancelled.
- **Sweep**: What one match does: walk the resting sells in time order, trading with each in turn. "A sweep of 8 orders" means one buy traded with 8 resting orders. A sweep can cross several price levels ("levels swept") and, in rt16, several 64-byte nodes of up to 16 orders each ("nodes read"). Classic reads one 32-byte order per order swept; rt16 reads one node per 16 and finds how many it fills with one compare on the running totals, which is why rt16's match cost grows far more slowly with sweep length.
- **Large mix**: Every resting order and every buy is 40-400 lots, so most sweeps touch 1-2 orders.
- **Mixed mix**: Resting sizes are assumed exchange-like: half are 1 lot, 2% are 200-1000 lots. Buys are the sum of two such draws, so one larger buy can sweep dozens of small orders. Not fitted to real data.
- **Single / burst N**: Arrival pattern in the load tests: single = evenly spaced messages; burst N = N messages arriving at the same instant, so p50 includes waiting behind the rest of the burst.
- **Saturated**: The engine cannot keep up with the offered rate, so latency measures the queue, not the engine. Such points are greyed and never get a verdict.
- **noop / noopblk**: The harness with no book: the floor that the machine, the harness and Aeron cost on their own.
- **Floor-subtracted**: An engine's latency percentile minus the floor's (noopblk, above) at the same percentile in the same pass, so it roughly shows what the book adds. Example (busy hour, speed 10): classic p50 about 37 ns, floor p50 about 19 ns, so the book adds about 18 ns. Shown p50 to p99.5 only: beyond about p99.5 the floor itself is machine noise. A point is 'within floor noise' when the per-pass differences do not all have the same sign, or one is within 10 ns of zero. At speed 1 and 10 the difference includes queueing behind earlier messages, not only the book's own work. Approximate: percentiles do not subtract exactly (the p99 of a sum is not the sum of the p99s), so it indicates book cost, not an exact figure.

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
- [replay_sweep_s10](png/replay_sweep_s10.png) (R sweeps)
- [replay_sweep_s1](png/replay_sweep_s1.png) (R sweeps)
- [replay_sweep_smax](png/replay_sweep_smax.png) (R sweeps)
- [replay_behind_s10](png/replay_behind_s10.png) (R behind)
- [replay_behind_s1](png/replay_behind_s1.png) (R behind)
- [replay_spectrum_s10](png/replay_spectrum_s10.png) (R spectrum)
- [replay_floorsub_s10](png/replay_floorsub_s10.png) (R spectrum)
- [replay_spectrum_s1](png/replay_spectrum_s1.png) (R spectrum)
- [replay_floorsub_s1](png/replay_floorsub_s1.png) (R spectrum)
- [replay_throughput](png/replay_throughput.png) (R throughput)
