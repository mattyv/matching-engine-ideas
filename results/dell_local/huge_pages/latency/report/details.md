# Latency run set: details

Front page text: [summary.md](summary.md).

## Replay: windows

| window | when | timed messages | venue time | wall clock at speed 1 | wall clock at speed 10 | oracle and engine agreement |
|---|---|---|---|---|---|---|
| busy 15 min, 5 Nov | 5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes | 1,829,015 | 900 s | 97.7 s (gaps cut to 100us) | 34.5 s (gaps cut to 1ms) | mismatch rate 0.665% of 1,252,543 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |
| busy 15 min, 24 Nov | 24 Nov 2026 14:30-14:45 UTC, typical day, busiest 15 minutes | 1,628,340 | 900 s | 92.2 s (gaps cut to 100us) | 34.0 s (gaps cut to 1ms) | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |
| quiet hour, 24 Nov | 24 Nov 2026 04:00-05:00 UTC, quiet overnight hour | 197,382 | 3,600 s | 15.2 s (gaps cut to 100us) | 7.7 s (gaps cut to 1ms) | mismatch rate 0.353% of 745,726 aggressors (tolerance 1.0%, within it); rt16 and classic fill streams agree |

## Replay: headroom over the ES peak

| window | engine | back-to-back rate (min / median / max) | headroom over the ES peak |
|---|---|---|---|
| busy 15 min, 5 Nov | rt16 | 49.6M/s / 49.7M/s / 49.8M/s | x18 (median) |
| busy 15 min, 5 Nov | classic | 56.9M/s / 57.1M/s / 58.3M/s | x21 (median) |
| busy 15 min, 24 Nov | rt16 | 47.9M/s / 48.7M/s / 49.5M/s | x18 (median) |
| busy 15 min, 24 Nov | classic | 54.9M/s / 55.8M/s / 56.3M/s | x21 (median) |
| quiet hour, 24 Nov | rt16 | 50.5M/s / 51.0M/s / 51.3M/s | x19 (median) |
| quiet hour, 24 Nov | classic | 57.0M/s / 57.2M/s / 58.4M/s | x21 (median) |

## Replay verdicts

rt16 against classic on each metric: median over passes. "holds" only if rt16 is lower in every pass, or higher in every pass (paired by pass); otherwise "overlap". Percentile differences under 10 ns count as ties. Fewer than 3 passes: "too few passes". A group with under 50 samples is "small sample" and never "holds". Runs where the engine was late for more than half of its schedule are "saturated". Metrics: p50, p99 and p99.9 of all messages; mean and p99 per sweep size; p99 of the messages behind a big sweep by both definitions; back-to-back rate. Speed 10 and 1 measure latency with queueing from the real arrival pattern; back to back measures service time.

### busy 15 min, 5 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 1,829,015 | 31.0 ns | 34.0 ns | +9.7% | 3 | tie |
| speed 1 (real time) | all messages p99 | 1,829,015 | 61.0 ns | 68.0 ns | +11.5% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 1,829,015 | 148.1 ns | 135.5 ns | -8.6% | 3 | overlap |
| speed 1 (real time) | sweep 1 mean | 54,065 | 45.4 ns | 51.0 ns | +12.3% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 54,065 | 92.8 ns | 100.8 ns | +8.7% | 3 | tie |
| speed 1 (real time) | sweep 2-3 mean | 22,333 | 55.0 ns | 54.5 ns | -0.9% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 22,333 | 85.7 ns | 93.8 ns | +9.4% | 3 | tie |
| speed 1 (real time) | sweep 4-7 mean | 8,812 | 67.3 ns | 62.4 ns | -7.3% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 8,812 | 112.7 ns | 119.8 ns | +6.3% | 3 | tie |
| speed 1 (real time) | sweep 8-15 mean | 1,941 | 90.9 ns | 78.4 ns | -13.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 1,941 | 210.7 ns | 156.2 ns | -25.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 mean | 307 | 146.6 ns | 116.4 ns | -20.6% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 307 | 266.6 ns | 203.1 ns | -23.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 mean | 107 | 270.2 ns | 181.6 ns | -32.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 p99 | 107 | 522.7 ns | 413.3 ns | -20.9% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 64+ mean | 28 | 699.6 ns | 408.2 ns | -41.7% | 3 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 28 | 1.82 us | 1.10 us | -39.6% | 3 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 167 | 950.2 ns | 607.5 ns | -36.1% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | behind sweep (next 64) p99 | 26,479 | 53.5 ns | 61.5 ns | +15.0% | 3 | tie |
| speed 10 | all messages p50 | 1,829,015 | 29.0 ns | 31.0 ns | +6.9% | 3 | tie |
| speed 10 | all messages p99 | 1,829,015 | 62.0 ns | 67.0 ns | +8.1% | 3 | tie |
| speed 10 | all messages p99.9 | 1,829,015 | 149.6 ns | 149.6 ns | +0.0% | 3 | tie |
| speed 10 | sweep 1 mean | 54,065 | 44.4 ns | 48.7 ns | +9.8% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 54,065 | 102.3 ns | 108.4 ns | +6.0% | 3 | tie |
| speed 10 | sweep 2-3 mean | 22,333 | 53.1 ns | 51.8 ns | -2.5% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 22,333 | 90.9 ns | 94.7 ns | +4.2% | 3 | tie |
| speed 10 | sweep 4-7 mean | 8,812 | 65.6 ns | 59.9 ns | -8.7% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 8,812 | 117.4 ns | 122.6 ns | +4.4% | 3 | overlap |
| speed 10 | sweep 8-15 mean | 1,941 | 88.7 ns | 77.0 ns | -13.2% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 1,941 | 202.6 ns | 169.5 ns | -16.4% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 mean | 307 | 145.1 ns | 116.0 ns | -20.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 307 | 256.1 ns | 232.5 ns | -9.2% | 3 | overlap |
| speed 10 | sweep 32-63 mean | 107 | 261.5 ns | 179.2 ns | -31.5% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 p99 | 107 | 455.0 ns | 421.9 ns | -7.3% | 3 | overlap |
| speed 10 | sweep 64+ mean | 28 | 674.7 ns | 404.3 ns | -40.1% | 3 | small sample |
| speed 10 | sweep 64+ p99 | 28 | 1.51 us | 1.11 us | -26.7% | 3 | small sample |
| speed 10 | behind sweep (time) p99 | 493 | 514.7 ns | 434.6 ns | -15.5% | 3 | overlap |
| speed 10 | behind sweep (next 64) p99 | 26,479 | 71.5 ns | 82.4 ns | +15.2% | 3 | overlap |
| back to back | all messages p50 | 1,829,015 | 16.0 ns | 18.0 ns | +12.5% | 3 | tie |
| back to back | all messages p99 | 1,829,015 | 41.0 ns | 48.0 ns | +17.1% | 3 | tie |
| back to back | all messages p99.9 | 1,829,015 | 94.0 ns | 93.0 ns | -1.1% | 3 | tie |
| back to back | sweep 1 mean | 54,065 | 26.7 ns | 32.1 ns | +20.4% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 54,065 | 42.1 ns | 48.3 ns | +14.6% | 3 | tie |
| back to back | sweep 2-3 mean | 22,333 | 36.5 ns | 36.6 ns | +0.3% | 3 | overlap |
| back to back | sweep 2-3 p99 | 22,333 | 54.0 ns | 57.8 ns | +7.0% | 3 | tie |
| back to back | sweep 4-7 mean | 8,812 | 46.0 ns | 42.8 ns | -6.9% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 8,812 | 69.1 ns | 68.7 ns | -0.7% | 3 | tie |
| back to back | sweep 8-15 mean | 1,941 | 64.0 ns | 55.9 ns | -12.7% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 8-15 p99 | 1,941 | 110.8 ns | 90.4 ns | -18.4% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 mean | 307 | 118.0 ns | 97.3 ns | -17.6% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 307 | 181.3 ns | 136.8 ns | -24.5% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 mean | 107 | 220.2 ns | 153.1 ns | -30.5% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 p99 | 107 | 330.5 ns | 217.3 ns | -34.2% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 64+ mean | 28 | 589.6 ns | 335.9 ns | -43.0% | 3 | small sample |
| back to back | sweep 64+ p99 | 28 | 1.36 us | 720.6 ns | -47.1% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 26,479 | 34.6 ns | 45.0 ns | +30.2% | 3 | overlap |
| back to back | back-to-back rate | - | 57.1M/s | 49.7M/s | -12.9% | 3 | rt16 lower in every pass: holds |

### busy 15 min, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 1,628,340 | 31.0 ns | 33.0 ns | +6.5% | 3 | tie |
| speed 1 (real time) | all messages p99 | 1,628,340 | 59.0 ns | 65.0 ns | +10.2% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 1,628,340 | 117.8 ns | 120.2 ns | +2.0% | 3 | tie |
| speed 1 (real time) | sweep 1 mean | 54,920 | 43.8 ns | 47.5 ns | +8.6% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 54,920 | 82.4 ns | 90.0 ns | +9.2% | 3 | overlap |
| speed 1 (real time) | sweep 2-3 mean | 19,000 | 53.9 ns | 51.5 ns | -4.3% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 19,000 | 91.8 ns | 95.2 ns | +3.6% | 3 | tie |
| speed 1 (real time) | sweep 4-7 mean | 4,638 | 67.9 ns | 60.7 ns | -10.6% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 4,638 | 130.2 ns | 122.6 ns | -5.8% | 3 | tie |
| speed 1 (real time) | sweep 8-15 mean | 935 | 89.0 ns | 74.2 ns | -16.7% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 935 | 164.8 ns | 134.9 ns | -18.1% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 mean | 132 | 156.1 ns | 125.5 ns | -19.6% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 132 | 292.6 ns | 271.3 ns | -7.3% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 mean | 26 | 254.2 ns | 177.5 ns | -30.2% | 3 | small sample |
| speed 1 (real time) | sweep 32-63 p99 | 26 | 378.8 ns | 276.5 ns | -27.0% | 3 | small sample |
| speed 1 (real time) | sweep 64+ mean | 6 | 842.5 ns | 468.0 ns | -44.4% | 3 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 6 | 985.8 ns | 595.6 ns | -39.6% | 3 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 29 | 476.8 ns | 385.9 ns | -19.1% | 3 | small sample |
| speed 1 (real time) | behind sweep (next 64) p99 | 10,050 | 54.5 ns | 60.6 ns | +11.3% | 3 | tie |
| speed 10 | all messages p50 | 1,628,340 | 30.0 ns | 32.0 ns | +6.7% | 3 | tie |
| speed 10 | all messages p99 | 1,628,340 | 60.0 ns | 65.0 ns | +8.3% | 3 | tie |
| speed 10 | all messages p99.9 | 1,628,340 | 115.5 ns | 120.2 ns | +4.1% | 3 | overlap |
| speed 10 | sweep 1 mean | 54,920 | 42.8 ns | 46.4 ns | +8.6% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 54,920 | 89.5 ns | 97.1 ns | +8.5% | 3 | tie |
| speed 10 | sweep 2-3 mean | 19,000 | 53.4 ns | 50.6 ns | -5.2% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 19,000 | 96.1 ns | 97.5 ns | +1.5% | 3 | tie |
| speed 10 | sweep 4-7 mean | 4,638 | 67.5 ns | 60.3 ns | -10.7% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 4,638 | 125.9 ns | 130.7 ns | +3.8% | 3 | tie |
| speed 10 | sweep 8-15 mean | 935 | 88.4 ns | 74.2 ns | -16.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 935 | 172.8 ns | 147.2 ns | -14.8% | 3 | overlap |
| speed 10 | sweep 16-31 mean | 132 | 154.8 ns | 122.1 ns | -21.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 132 | 307.8 ns | 242.9 ns | -21.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 mean | 26 | 254.2 ns | 175.3 ns | -31.0% | 3 | small sample |
| speed 10 | sweep 32-63 p99 | 26 | 341.8 ns | 274.1 ns | -19.8% | 3 | small sample |
| speed 10 | sweep 64+ mean | 6 | 821.0 ns | 473.5 ns | -42.3% | 3 | small sample |
| speed 10 | sweep 64+ p99 | 6 | 953.1 ns | 562.0 ns | -41.0% | 3 | small sample |
| speed 10 | behind sweep (time) p99 | 103 | 482.9 ns | 318.2 ns | -34.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | behind sweep (next 64) p99 | 10,050 | 74.3 ns | 92.3 ns | +24.2% | 3 | rt16 higher in every pass: holds |
| back to back | all messages p50 | 1,628,340 | 16.0 ns | 18.0 ns | +12.5% | 3 | tie |
| back to back | all messages p99 | 1,628,340 | 40.0 ns | 48.0 ns | +20.0% | 3 | tie |
| back to back | all messages p99.9 | 1,628,340 | 92.0 ns | 91.0 ns | -1.1% | 3 | tie |
| back to back | sweep 1 mean | 54,920 | 25.8 ns | 30.8 ns | +19.2% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 54,920 | 41.2 ns | 47.4 ns | +15.0% | 3 | tie |
| back to back | sweep 2-3 mean | 19,000 | 36.3 ns | 34.8 ns | -4.0% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 2-3 p99 | 19,000 | 54.0 ns | 54.9 ns | +1.7% | 3 | tie |
| back to back | sweep 4-7 mean | 4,638 | 49.6 ns | 44.0 ns | -11.3% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 4,638 | 74.3 ns | 69.6 ns | -6.4% | 3 | tie |
| back to back | sweep 8-15 mean | 935 | 67.0 ns | 55.6 ns | -17.0% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 8-15 p99 | 935 | 107.0 ns | 91.8 ns | -14.2% | 3 | overlap |
| back to back | sweep 16-31 mean | 132 | 125.3 ns | 101.2 ns | -19.3% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 132 | 193.7 ns | 151.5 ns | -21.8% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 mean | 26 | 226.0 ns | 170.0 ns | -24.8% | 3 | small sample |
| back to back | sweep 32-63 p99 | 26 | 322.4 ns | 227.7 ns | -29.4% | 3 | small sample |
| back to back | sweep 64+ mean | 6 | 752.9 ns | 459.3 ns | -39.0% | 3 | small sample |
| back to back | sweep 64+ p99 | 6 | 845.6 ns | 486.2 ns | -42.5% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 10,050 | 36.9 ns | 46.4 ns | +25.6% | 3 | overlap |
| back to back | back-to-back rate | - | 55.8M/s | 48.7M/s | -12.7% | 3 | rt16 lower in every pass: holds |

### quiet hour, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 197,382 | 32.0 ns | 34.0 ns | +6.2% | 3 | tie |
| speed 1 (real time) | all messages p99 | 197,382 | 55.0 ns | 62.0 ns | +12.7% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 197,382 | 107.7 ns | 77.0 ns | -28.5% | 3 | overlap |
| speed 1 (real time) | sweep 1 mean | 2,354 | 44.5 ns | 48.2 ns | +8.5% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 2,354 | 88.1 ns | 94.7 ns | +7.5% | 3 | tie |
| speed 1 (real time) | sweep 2-3 mean | 666 | 54.0 ns | 52.6 ns | -2.7% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 666 | 101.3 ns | 92.8 ns | -8.4% | 3 | overlap |
| speed 1 (real time) | sweep 4-7 mean | 127 | 73.2 ns | 63.9 ns | -12.7% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 127 | 114.1 ns | 97.1 ns | -14.9% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 mean | 27 | 97.2 ns | 82.0 ns | -15.6% | 3 | small sample |
| speed 1 (real time) | sweep 8-15 p99 | 27 | 134.0 ns | 112.7 ns | -15.9% | 3 | small sample |
| speed 1 (real time) | sweep 16-31 mean | 8 | 142.2 ns | 103.2 ns | -27.4% | 3 | small sample |
| speed 1 (real time) | sweep 16-31 p99 | 8 | 144.9 ns | 121.2 ns | -16.3% | 3 | small sample |
| speed 1 (real time) | behind sweep (next 64) p99 | 494 | 51.6 ns | 59.2 ns | +14.7% | 3 | tie |
| speed 10 | all messages p50 | 197,382 | 30.0 ns | 32.0 ns | +6.7% | 3 | tie |
| speed 10 | all messages p99 | 197,382 | 55.0 ns | 60.0 ns | +9.1% | 3 | tie |
| speed 10 | all messages p99.9 | 197,382 | 75.0 ns | 78.0 ns | +4.0% | 3 | tie |
| speed 10 | sweep 1 mean | 2,354 | 44.0 ns | 46.9 ns | +6.7% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 2,354 | 89.5 ns | 94.2 ns | +5.3% | 3 | tie |
| speed 10 | sweep 2-3 mean | 666 | 53.0 ns | 51.1 ns | -3.6% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 666 | 101.3 ns | 94.2 ns | -7.0% | 3 | tie |
| speed 10 | sweep 4-7 mean | 127 | 72.2 ns | 64.3 ns | -11.0% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 127 | 112.7 ns | 104.6 ns | -7.1% | 3 | overlap |
| speed 10 | sweep 8-15 mean | 27 | 95.5 ns | 83.3 ns | -12.7% | 3 | small sample |
| speed 10 | sweep 8-15 p99 | 27 | 129.3 ns | 116.0 ns | -10.3% | 3 | small sample |
| speed 10 | sweep 16-31 mean | 8 | 125.7 ns | 98.2 ns | -21.9% | 3 | small sample |
| speed 10 | sweep 16-31 p99 | 8 | 143.0 ns | 115.0 ns | -19.5% | 3 | small sample |
| speed 10 | behind sweep (next 64) p99 | 494 | 53.0 ns | 58.2 ns | +9.8% | 3 | tie |
| back to back | all messages p50 | 197,382 | 16.0 ns | 18.0 ns | +12.5% | 3 | tie |
| back to back | all messages p99 | 197,382 | 38.0 ns | 44.0 ns | +15.8% | 3 | tie |
| back to back | all messages p99.9 | 197,382 | 93.0 ns | 86.0 ns | -7.5% | 3 | overlap |
| back to back | sweep 1 mean | 2,354 | 27.3 ns | 31.2 ns | +14.2% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 2,354 | 45.5 ns | 49.2 ns | +8.3% | 3 | tie |
| back to back | sweep 2-3 mean | 666 | 37.2 ns | 36.3 ns | -2.4% | 3 | overlap |
| back to back | sweep 2-3 p99 | 666 | 57.8 ns | 57.8 ns | +0.0% | 3 | tie |
| back to back | sweep 4-7 mean | 127 | 54.7 ns | 49.2 ns | -10.2% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 127 | 71.5 ns | 78.1 ns | +9.3% | 3 | tie |
| back to back | sweep 8-15 mean | 27 | 78.3 ns | 65.5 ns | -16.5% | 3 | small sample |
| back to back | sweep 8-15 p99 | 27 | 114.1 ns | 82.4 ns | -27.8% | 3 | small sample |
| back to back | sweep 16-31 mean | 8 | 110.5 ns | 94.3 ns | -14.7% | 3 | small sample |
| back to back | sweep 16-31 p99 | 8 | 121.7 ns | 106.5 ns | -12.5% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 494 | 36.0 ns | 46.4 ns | +29.0% | 3 | overlap |
| back to back | back-to-back rate | - | 57.2M/s | 51.0M/s | -10.8% | 3 | rt16 lower in every pass: holds |

## Synthetic verdicts

rt16 vs classic, median over passes; "holds" only if the sign of the difference is the same in every pass (ties under 10 ns for percentiles, at least 3 passes, 5 for Aeron, saturated panels excluded).

| set | mix | load | burst | metric | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|---|---|
| A | large | n/a | - | ns/msg | 24.4 ns/msg | 27.9 ns/msg | +14.2% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | add mean | 26.5 ns | 30.4 ns | +14.8% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | cancel mean | 116.4 ns | 108.1 ns | -7.1% | 5 | rt16 lower in every pass: holds |
| A | large | n/a | - | match mean | 102.8 ns | 74.0 ns | -28.0% | 5 | rt16 lower in every pass: holds |
| A | large | n/a | - | amend mean | 121.3 ns | 124.0 ns | +2.2% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | p50 | 33.0 ns | 39.0 ns | +18.2% | 5 | tie |
| A | large | n/a | - | p99 | 325.1 ns | 318.7 ns | -2.0% | 5 | tie |
| A | large | n/a | - | p99.9 | 404.7 ns | 421.2 ns | +4.1% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | ns/msg | 27.4 ns/msg | 30.7 ns/msg | +11.8% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | add mean | 27.3 ns | 30.2 ns | +10.4% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | cancel mean | 120.7 ns | 109.9 ns | -9.0% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | match mean | 166.9 ns | 90.0 ns | -46.0% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | amend mean | 127.8 ns | 126.4 ns | -1.0% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | p50 | 35.0 ns | 39.0 ns | +11.4% | 5 | tie |
| A | mixed | n/a | - | p99 | 331.7 ns | 318.7 ns | -3.9% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | p99.9 | 1.14 us | 438.3 ns | -61.5% | 5 | rt16 lower in every pass: holds |
| B | large | 1M/s | 1 | p50 | 22.2 ns | 26.0 ns | +17.0% | 5 | tie |
| B | large | 1M/s | 1 | p99 | 280.3 ns | 281.2 ns | +0.3% | 5 | tie |
| B | large | 1M/s | 1 | p99.9 | 3.15 us | 3.48 us | +10.7% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p50 | 1.54 us | 1.70 us | +10.1% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99 | 3.34 us | 3.68 us | +10.1% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99.9 | 3.75 us | 4.11 us | +9.7% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 1 | p50 | 21.3 ns | 23.7 ns | +11.1% | 5 | tie |
| B | large | 2M/s | 1 | p99 | 274.1 ns | 260.9 ns | -4.8% | 5 | rt16 lower in every pass: holds |
| B | large | 2M/s | 1 | p99.9 | 384.9 ns | 376.9 ns | -2.1% | 5 | tie |
| B | large | 2M/s | 100 | p50 | 1.54 us | 1.69 us | +9.6% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99 | 3.34 us | 3.66 us | +9.7% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99.9 | 3.73 us | 4.09 us | +9.6% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 1 | p50 | 22.7 ns | 26.0 ns | +14.6% | 5 | tie |
| B | large | 5M/s | 1 | p99 | 501.9 ns | 286.9 ns | -42.8% | 5 | rt16 lower in every pass: holds |
| B | large | 5M/s | 1 | p99.9 | 4.21 us | 1.62 us | -61.5% | 5 | rt16 lower in every pass: holds |
| B | large | 5M/s | 100 | p50 | 1.55 us | 1.70 us | +9.8% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 100 | p99 | 3.46 us | 3.72 us | +7.3% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 100 | p99.9 | 6.80 us | 5.41 us | -20.4% | 5 | rt16 lower in every pass: holds |
| B | large | 10M/s | 1 | p50 | 81.0 ns | 63.0 ns | -22.2% | 5 | saturated |
| B | large | 10M/s | 1 | p99 | 488.2 ns | 476.8 ns | -2.3% | 5 | saturated |
| B | large | 10M/s | 1 | p99.9 | 1.50 us | 707.9 ns | -52.9% | 5 | saturated |
| B | large | 10M/s | 100 | p50 | 1.54 us | 1.70 us | +10.7% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99 | 3.34 us | 3.71 us | +10.9% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99.9 | 3.75 us | 4.14 us | +10.5% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 1 | p50 | 282.7 ns | 257.1 ns | -9.0% | 5 | saturated |
| B | large | 15M/s | 1 | p99 | 781.2 ns | 793.1 ns | +1.5% | 5 | saturated |
| B | large | 15M/s | 1 | p99.9 | 1.03 us | 1.08 us | +5.2% | 5 | saturated |
| B | large | 15M/s | 100 | p50 | 1.54 us | 1.70 us | +10.4% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99 | 3.34 us | 3.70 us | +10.5% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99.9 | 3.75 us | 4.16 us | +10.9% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 1 | p50 | 482.0 ns | 507.1 ns | +5.2% | 5 | saturated |
| B | large | 20M/s | 1 | p99 | 1.01 us | 2.92 us | +187.5% | 5 | saturated |
| B | large | 20M/s | 1 | p99.9 | 1.48 us | 4.98 us | +237.4% | 5 | saturated |
| B | large | 20M/s | 100 | p50 | 1.54 us | 1.70 us | +10.5% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99 | 3.35 us | 3.72 us | +11.2% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99.9 | 3.85 us | 6.21 us | +61.1% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 1 | p50 | 23.7 ns | 25.1 ns | +6.0% | 5 | tie |
| B | mixed | 1M/s | 1 | p99 | 388.7 ns | 294.0 ns | -24.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 1 | p99.9 | 4.30 us | 3.45 us | -19.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p50 | 1.55 us | 1.84 us | +18.6% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 100 | p99 | 7.21 us | 4.24 us | -41.2% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p99.9 | 12.12 us | 5.24 us | -56.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p50 | 22.7 ns | 25.1 ns | +10.4% | 5 | tie |
| B | mixed | 2M/s | 1 | p99 | 384.5 ns | 289.3 ns | -24.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p99.9 | 5.09 us | 587.6 ns | -88.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p50 | 1.55 us | 1.82 us | +17.6% | 5 | rt16 higher in every pass: holds |
| B | mixed | 2M/s | 100 | p99 | 7.27 us | 4.20 us | -42.2% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p99.9 | 12.20 us | 5.23 us | -57.2% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p50 | 25.1 ns | 26.5 ns | +5.7% | 5 | tie |
| B | mixed | 5M/s | 1 | p99 | 3.25 us | 342.8 ns | -89.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p99.9 | 7.30 us | 2.06 us | -71.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p50 | 1.55 us | 1.84 us | +18.5% | 5 | rt16 higher in every pass: holds |
| B | mixed | 5M/s | 100 | p99 | 7.26 us | 4.30 us | -40.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p99.9 | 12.28 us | 5.40 us | -56.0% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 1 | p50 | 102.3 ns | 80.5 ns | -21.3% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99 | 4.39 us | 621.7 ns | -85.8% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99.9 | 9.00 us | 1.43 us | -84.1% | 5 | saturated |
| B | mixed | 10M/s | 100 | p50 | 1.56 us | 1.87 us | +19.7% | 5 | rt16 higher in every pass: holds |
| B | mixed | 10M/s | 100 | p99 | 7.40 us | 4.33 us | -41.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 100 | p99.9 | 12.31 us | 5.39 us | -56.2% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 1 | p50 | 309.7 ns | 309.7 ns | +0.0% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99 | 6.11 us | 1.16 us | -81.1% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99.9 | 10.89 us | 2.19 us | -79.8% | 5 | saturated |
| B | mixed | 15M/s | 100 | p50 | 1.60 us | 1.84 us | +15.0% | 5 | rt16 higher in every pass: holds |
| B | mixed | 15M/s | 100 | p99 | 8.18 us | 4.30 us | -47.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 100 | p99.9 | 13.02 us | 5.45 us | -58.1% | 5 | rt16 lower in every pass: holds |
| B | mixed | 20M/s | 1 | p50 | 530.3 ns | 591.4 ns | +11.5% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99 | 8.42 us | 1.76 us | -79.1% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99.9 | 13.74 us | 18.57 us | +35.1% | 5 | saturated |
| B | mixed | 20M/s | 100 | p50 | 1.71 us | 1.88 us | +10.0% | 5 | rt16 higher in every pass: holds |
| B | mixed | 20M/s | 100 | p99 | 9.93 us | 5.96 us | -40.0% | 5 | rt16 lower in every pass: holds |
| B | mixed | 20M/s | 100 | p99.9 | 15.10 us | 17.09 us | +13.1% | 5 | overlap |
| C | large | 1M/s | 1 | p50 | 88.5 ns | 89.5 ns | +1.1% | 5 | tie |
| C | large | 1M/s | 1 | p99 | 344.7 ns | 339.0 ns | -1.6% | 5 | tie |
| C | large | 1M/s | 1 | p99.9 | 460.7 ns | 455.0 ns | -1.2% | 5 | tie |
| C | large | 1M/s | 100 | p50 | 2.80 us | 3.11 us | +11.0% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99 | 5.32 us | 5.65 us | +6.2% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99.9 | 5.98 us | 6.39 us | +6.8% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p50 | 18.82 us | 20.69 us | +9.9% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99 | 36.72 us | 40.91 us | +11.4% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99.9 | 43.26 us | 49.31 us | +14.0% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1 | p50 | 249.5 ns | 221.1 ns | -11.4% | 5 | rt16 lower in every pass: holds |
| C | large | 10M/s | 1 | p99 | 767.0 ns | 730.6 ns | -4.8% | 5 | overlap |
| C | large | 10M/s | 1 | p99.9 | 1.13 us | 1.10 us | -2.3% | 5 | overlap |
| C | large | 10M/s | 100 | p50 | 2.79 us | 3.08 us | +10.3% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p99 | 5.31 us | 5.65 us | +6.3% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p99.9 | 5.98 us | 6.40 us | +7.1% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p50 | 18.69 us | 20.64 us | +10.5% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99 | 36.77 us | 40.78 us | +10.9% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99.9 | 43.69 us | 48.92 us | +12.0% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 1 | p50 | 91.4 ns | 91.4 ns | +0.0% | 5 | tie |
| C | mixed | 1M/s | 1 | p99 | 406.2 ns | 351.3 ns | -13.5% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1 | p99.9 | 4.11 us | 578.6 ns | -85.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p50 | 2.84 us | 3.27 us | +15.2% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 100 | p99 | 8.95 us | 6.22 us | -30.5% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p99.9 | 14.33 us | 7.41 us | -48.3% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1000 | p50 | 20.34 us | 22.39 us | +10.0% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 1000 | p99 | 45.68 us | 44.48 us | -2.6% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1000 | p99.9 | 54.52 us | 53.43 us | -2.0% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1 | p50 | 275.6 ns | 243.4 ns | -11.7% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1 | p99 | 5.33 us | 965.4 ns | -81.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1 | p99.9 | 10.29 us | 1.97 us | -80.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 100 | p50 | 2.86 us | 3.25 us | +13.6% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 100 | p99 | 9.28 us | 6.20 us | -33.2% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 100 | p99.9 | 14.55 us | 7.47 us | -48.7% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1000 | p50 | 20.19 us | 22.32 us | +10.6% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 1000 | p99 | 45.78 us | 44.60 us | -2.6% | 5 | overlap |
| C | mixed | 10M/s | 1000 | p99.9 | 54.66 us | 53.26 us | -2.6% | 5 | overlap |

## Engine counters (separate untimed run, not a timing)

| counter | rt16blk / large (500 books) | rt16blk / mixed (500 books) |
|---|---|---|
| requests_add | 14239555 | 14771421 |
| requests_ioc | 920372 | 919494 |
| requests_cancel | 8240861 | 7705951 |
| requests_amend | 4599212 | 4603134 |
| requests_stale | 0 | 0 |
| requests_rejected_no_ticket | 0 | 0 |
| requests_rejected_bad_price | 0 | 0 |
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

- **Replay**: Real CME ES order flow (front month, Databento market-by-order data, see Source) fed to each engine message by message at the venue's own timestamps, one ES book per engine, hot in cache. Latency is completion time minus the message's scheduled arrival, so waiting in a queue counts. A match is an add that crosses the book.
- **Source**: CME E-mini S&P 500 futures (ES): the standard-size S&P 500 index future, $50 times the index, tick 0.25 points ($12.50), one of the most traded futures in the world (Micro E-mini, MES, is a tenth the size and not used here). Front month by volume (Databento continuous symbol ES.v.0, in November the December 2026 contract). Market-by-order feed from Databento (dataset GLBX.MDP3, schema mbo). Days: 5 Nov 2026 (a sell-off day) and 24 Nov 2026 (a typical day). scripts/es_to_requests.py turns it into engine requests and changes the feed in these ways: a cancel stamped in the same instant as a trade or crossing add just before it is moved ahead of that trade (self-match prevention shows up after the trade in the feed); an iceberg reload (a modify of an order already used up) becomes a new resting add; an order's hidden quantity is clamped to the size shown (the engine has no hidden size); a modify that restates what we already hold (an echo amend) is dropped; orders outside a 4096-tick price band are dropped.
- **Window**: The slice of the day that is timed. Everything before it is replayed untimed to build the book. Here: busy15 = 5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes; busy15b = 24 Nov 2026 14:30-14:45 UTC, typical day, busiest 15 minutes; quiet1h = 24 Nov 2026 04:00-05:00 UTC, quiet overnight hour.
- **speed / max_gap**: Replay speed divides the gaps between the venue's timestamps: speed 1 is real time, speed 10 is ten times as dense, so queues form. max_gap first caps any single gap (for example 1 ms) so quiet stretches do not stall the run; the cap is applied before the speed divisor. Speed max (back to back) ignores timestamps and measures service time and throughput: nothing queues there.
- **Oracle**: The venue's own fills for every aggressor, from the feed. After a run the harness compares each aggressor's engine fills with the venue's (count, resting order, quantity). Up to 1% of aggressors may differ, because the converter cannot reproduce every detail; aggressors that hit an order the converter dropped (tainted) are not compared. The report also checks that rt16 and classic produce an identical whole-day fill stream: where they agree with each other, a mismatch with the venue comes from the data or the converter, not from one engine.
- **Behind a big sweep**: Non-match messages that follow a match which swept 16 or more orders, counted two ways. By time: the message arrives within 10 us after the sweep. Next 64: it is among the 64 messages after the sweep. They are compared with all other non-match messages. The question is whether a long sweep delays the messages queued behind it. The time version needs timestamps, so it does not exist at speed max.
- **Workload**: One-sided: sells rest on the book; buys arrive as IOC orders that only trade. Cancels and amends (amends are 20% of steps) hit resting sells.
- **Match**: One incoming IOC buy. It trades against resting sells, best price first and oldest first within a price, until it is filled or runs out of price; any rest is cancelled.
- **Sweep**: What one match does: walk the resting sells in time order, trading with each in turn. "A sweep of 8 orders" means one buy traded with 8 resting orders. A sweep can cross several price levels ("levels swept") and, in rt16, several 64-byte nodes of up to 16 orders each ("nodes read"). Classic reads one 32-byte order per order swept; rt16 reads one node per 16 and finds how many it fills with one compare on the running totals, so by design its work per match grows more slowly with sweep length; whether the measured cost does is in the sweep-length charts.
- **Large mix**: Every resting order and every buy is 40-400 lots, so most sweeps touch 1-2 orders.
- **Mixed mix**: Resting sizes are assumed exchange-like: half are 1 lot, 2% are 200-1000 lots. Buys are the sum of two such draws, so one larger buy can sweep dozens of small orders. Not fitted to real data.
- **Single / burst N**: Arrival pattern in the load tests: single = evenly spaced messages; burst N = N messages arriving at the same instant, so p50 includes waiting behind the rest of the burst.
- **Saturated**: The engine cannot keep up with the offered rate, so latency measures the queue, not the engine. Such points are greyed and never get a verdict.
- **noop / noopblk**: The harness with no book: the floor that the machine, the harness and Aeron cost on their own.
- **Floor-subtracted**: An engine's latency percentile minus the floor's (noopblk, above) at the same percentile in the same pass, so it roughly shows what the book adds. Example (made-up numbers): an engine p50 of 37 ns and a floor p50 of 19 ns mean the book adds about 18 ns. Shown p50 to p99.5 only: beyond about p99.5 the floor itself is machine noise. A point is 'within floor noise' when the per-pass differences do not all have the same sign, or one is within 10 ns of zero. At speed 1 and 10 the difference includes queueing behind earlier messages, not only the book's own work. Approximate: percentiles do not subtract exactly (the p99 of a sum is not the sum of the p99s), so it indicates book cost, not an exact figure.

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
