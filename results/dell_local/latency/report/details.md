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
| busy 15 min, 5 Nov | rt16 | 49.9M/s / 50.5M/s / 51.4M/s | x19 (median) |
| busy 15 min, 5 Nov | classic | 57.7M/s / 57.7M/s / 58.6M/s | x21 (median) |
| busy 15 min, 24 Nov | rt16 | 49.0M/s / 49.2M/s / 49.6M/s | x18 (median) |
| busy 15 min, 24 Nov | classic | 55.6M/s / 55.6M/s / 57.0M/s | x21 (median) |
| quiet hour, 24 Nov | rt16 | 49.9M/s / 50.8M/s / 51.4M/s | x19 (median) |
| quiet hour, 24 Nov | classic | 57.7M/s / 58.0M/s / 59.3M/s | x21 (median) |

## Replay verdicts

rt16 against classic on each metric: median over passes. "holds" only if rt16 is lower in every pass, or higher in every pass (paired by pass); otherwise "overlap". Percentile differences under 10 ns count as ties. Fewer than 3 passes: "too few passes". A group with under 50 samples is "small sample" and never "holds". Runs where the engine was late for more than half of its schedule are "saturated". Metrics: p50, p99 and p99.9 of all messages; mean and p99 per sweep size; p99 of the messages behind a big sweep by both definitions; back-to-back rate. Speed 10 and 1 measure latency with queueing from the real arrival pattern; back to back measures service time.

### busy 15 min, 5 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 1,829,015 | 29.0 ns | 31.0 ns | +6.9% | 3 | tie |
| speed 1 (real time) | all messages p99 | 1,829,015 | 58.0 ns | 65.0 ns | +12.1% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 1,829,015 | 141.0 ns | 138.2 ns | -2.0% | 3 | overlap |
| speed 1 (real time) | sweep 1 mean | 54,065 | 44.3 ns | 50.1 ns | +13.2% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 54,065 | 91.4 ns | 101.8 ns | +11.4% | 3 | overlap |
| speed 1 (real time) | sweep 2-3 mean | 22,333 | 51.2 ns | 53.4 ns | +4.3% | 3 | overlap |
| speed 1 (real time) | sweep 2-3 p99 | 22,333 | 85.2 ns | 91.8 ns | +7.8% | 3 | tie |
| speed 1 (real time) | sweep 4-7 mean | 8,812 | 63.8 ns | 60.5 ns | -5.1% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 8,812 | 112.7 ns | 117.0 ns | +3.8% | 3 | tie |
| speed 1 (real time) | sweep 8-15 mean | 1,941 | 88.4 ns | 77.2 ns | -12.6% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 1,941 | 195.1 ns | 161.9 ns | -17.0% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 mean | 307 | 139.1 ns | 113.8 ns | -18.1% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 307 | 247.6 ns | 212.1 ns | -14.3% | 3 | overlap |
| speed 1 (real time) | sweep 32-63 mean | 107 | 250.4 ns | 175.6 ns | -29.9% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 p99 | 107 | 450.7 ns | 410.5 ns | -8.9% | 3 | overlap |
| speed 1 (real time) | sweep 64+ mean | 28 | 686.6 ns | 399.1 ns | -41.9% | 3 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 28 | 1.85 us | 1.09 us | -41.1% | 3 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 167 | 913.3 ns | 593.7 ns | -35.0% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | behind sweep (next 64) p99 | 26,479 | 53.0 ns | 59.7 ns | +12.5% | 3 | tie |
| speed 10 | all messages p50 | 1,829,015 | 29.0 ns | 31.0 ns | +6.9% | 3 | tie |
| speed 10 | all messages p99 | 1,829,015 | 61.0 ns | 66.0 ns | +8.2% | 3 | tie |
| speed 10 | all messages p99.9 | 1,829,015 | 149.6 ns | 145.2 ns | -2.9% | 3 | overlap |
| speed 10 | sweep 1 mean | 54,065 | 43.6 ns | 48.6 ns | +11.5% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 54,065 | 101.3 ns | 110.8 ns | +9.3% | 3 | overlap |
| speed 10 | sweep 2-3 mean | 22,333 | 52.6 ns | 52.0 ns | -1.2% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 22,333 | 88.1 ns | 95.6 ns | +8.6% | 3 | tie |
| speed 10 | sweep 4-7 mean | 8,812 | 65.4 ns | 59.4 ns | -9.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 8,812 | 117.9 ns | 122.6 ns | +4.0% | 3 | tie |
| speed 10 | sweep 8-15 mean | 1,941 | 89.0 ns | 76.8 ns | -13.8% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 1,941 | 188.0 ns | 174.7 ns | -7.0% | 3 | overlap |
| speed 10 | sweep 16-31 mean | 307 | 143.1 ns | 112.6 ns | -21.3% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 307 | 244.8 ns | 194.6 ns | -20.5% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 mean | 107 | 252.4 ns | 176.7 ns | -30.0% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 p99 | 107 | 459.7 ns | 411.9 ns | -10.4% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 64+ mean | 28 | 650.6 ns | 393.0 ns | -39.6% | 3 | small sample |
| speed 10 | sweep 64+ p99 | 28 | 1.44 us | 1.10 us | -23.7% | 3 | small sample |
| speed 10 | behind sweep (time) p99 | 493 | 518.9 ns | 404.3 ns | -22.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | behind sweep (next 64) p99 | 26,479 | 69.6 ns | 81.0 ns | +16.3% | 3 | overlap |
| back to back | all messages p50 | 1,829,015 | 16.0 ns | 18.0 ns | +12.5% | 3 | tie |
| back to back | all messages p99 | 1,829,015 | 39.0 ns | 46.0 ns | +17.9% | 3 | tie |
| back to back | all messages p99.9 | 1,829,015 | 62.0 ns | 66.0 ns | +6.5% | 3 | tie |
| back to back | sweep 1 mean | 54,065 | 26.1 ns | 31.7 ns | +21.4% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 54,065 | 40.7 ns | 49.2 ns | +20.9% | 3 | tie |
| back to back | sweep 2-3 mean | 22,333 | 35.3 ns | 36.8 ns | +4.3% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 22,333 | 52.1 ns | 56.8 ns | +9.1% | 3 | tie |
| back to back | sweep 4-7 mean | 8,812 | 44.5 ns | 42.0 ns | -5.7% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 8,812 | 66.3 ns | 65.8 ns | -0.7% | 3 | tie |
| back to back | sweep 8-15 mean | 1,941 | 61.9 ns | 54.6 ns | -11.8% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 8-15 p99 | 1,941 | 105.1 ns | 87.1 ns | -17.1% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 mean | 307 | 114.4 ns | 92.9 ns | -18.8% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 307 | 172.3 ns | 127.4 ns | -26.1% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 mean | 107 | 214.4 ns | 147.3 ns | -31.3% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 p99 | 107 | 309.6 ns | 205.5 ns | -33.6% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 64+ mean | 28 | 563.1 ns | 334.2 ns | -40.6% | 3 | small sample |
| back to back | sweep 64+ p99 | 28 | 1.32 us | 673.3 ns | -49.0% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 26,479 | 33.6 ns | 43.1 ns | +28.2% | 3 | tie |
| back to back | back-to-back rate | - | 57.7M/s | 50.5M/s | -12.4% | 3 | rt16 lower in every pass: holds |

### busy 15 min, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 1,628,340 | 29.0 ns | 33.0 ns | +13.8% | 3 | tie |
| speed 1 (real time) | all messages p99 | 1,628,340 | 57.0 ns | 65.0 ns | +14.0% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 1,628,340 | 119.0 ns | 120.2 ns | +1.0% | 3 | tie |
| speed 1 (real time) | sweep 1 mean | 54,920 | 42.0 ns | 48.5 ns | +15.5% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 54,920 | 81.4 ns | 94.7 ns | +16.3% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 2-3 mean | 19,000 | 51.6 ns | 53.3 ns | +3.3% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 2-3 p99 | 19,000 | 90.9 ns | 98.5 ns | +8.3% | 3 | overlap |
| speed 1 (real time) | sweep 4-7 mean | 4,638 | 67.3 ns | 61.6 ns | -8.4% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 4,638 | 129.3 ns | 129.7 ns | +0.4% | 3 | tie |
| speed 1 (real time) | sweep 8-15 mean | 935 | 89.0 ns | 75.8 ns | -14.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 8-15 p99 | 935 | 156.7 ns | 143.0 ns | -8.8% | 3 | overlap |
| speed 1 (real time) | sweep 16-31 mean | 132 | 153.2 ns | 121.5 ns | -20.7% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 16-31 p99 | 132 | 309.6 ns | 267.0 ns | -13.8% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 32-63 mean | 26 | 245.4 ns | 181.9 ns | -25.9% | 3 | small sample |
| speed 1 (real time) | sweep 32-63 p99 | 26 | 324.8 ns | 277.0 ns | -14.7% | 3 | small sample |
| speed 1 (real time) | sweep 64+ mean | 6 | 782.4 ns | 475.2 ns | -39.3% | 3 | small sample |
| speed 1 (real time) | sweep 64+ p99 | 6 | 903.8 ns | 542.1 ns | -40.0% | 3 | small sample |
| speed 1 (real time) | behind sweep (time) p99 | 29 | 444.6 ns | 353.7 ns | -20.4% | 3 | small sample |
| speed 1 (real time) | behind sweep (next 64) p99 | 10,050 | 54.5 ns | 62.0 ns | +13.9% | 3 | tie |
| speed 10 | all messages p50 | 1,628,340 | 29.0 ns | 31.0 ns | +6.9% | 3 | tie |
| speed 10 | all messages p99 | 1,628,340 | 59.0 ns | 66.0 ns | +11.9% | 3 | tie |
| speed 10 | all messages p99.9 | 1,628,340 | 116.7 ns | 128.9 ns | +10.5% | 3 | overlap |
| speed 10 | sweep 1 mean | 54,920 | 41.6 ns | 45.7 ns | +9.9% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 54,920 | 89.5 ns | 99.4 ns | +11.1% | 3 | overlap |
| speed 10 | sweep 2-3 mean | 19,000 | 51.9 ns | 50.8 ns | -2.1% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 2-3 p99 | 19,000 | 95.6 ns | 102.3 ns | +6.9% | 3 | tie |
| speed 10 | sweep 4-7 mean | 4,638 | 67.2 ns | 60.0 ns | -10.6% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 4,638 | 125.9 ns | 127.8 ns | +1.5% | 3 | tie |
| speed 10 | sweep 8-15 mean | 935 | 89.3 ns | 74.7 ns | -16.3% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 8-15 p99 | 935 | 154.8 ns | 152.0 ns | -1.8% | 3 | overlap |
| speed 10 | sweep 16-31 mean | 132 | 152.0 ns | 120.9 ns | -20.4% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 16-31 p99 | 132 | 292.6 ns | 261.4 ns | -10.7% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 32-63 mean | 26 | 245.3 ns | 170.9 ns | -30.3% | 3 | small sample |
| speed 10 | sweep 32-63 p99 | 26 | 342.8 ns | 256.1 ns | -25.3% | 3 | small sample |
| speed 10 | sweep 64+ mean | 6 | 787.7 ns | 466.1 ns | -40.8% | 3 | small sample |
| speed 10 | sweep 64+ p99 | 6 | 919.0 ns | 535.5 ns | -41.7% | 3 | small sample |
| speed 10 | behind sweep (time) p99 | 103 | 428.0 ns | 303.0 ns | -29.2% | 3 | rt16 lower in every pass: holds |
| speed 10 | behind sweep (next 64) p99 | 10,050 | 79.5 ns | 93.8 ns | +17.9% | 3 | rt16 higher in every pass: holds |
| back to back | all messages p50 | 1,628,340 | 17.0 ns | 18.0 ns | +5.9% | 3 | tie |
| back to back | all messages p99 | 1,628,340 | 39.0 ns | 46.0 ns | +17.9% | 3 | tie |
| back to back | all messages p99.9 | 1,628,340 | 59.0 ns | 62.0 ns | +5.1% | 3 | tie |
| back to back | sweep 1 mean | 54,920 | 25.6 ns | 30.5 ns | +19.3% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 54,920 | 39.8 ns | 46.9 ns | +17.9% | 3 | tie |
| back to back | sweep 2-3 mean | 19,000 | 35.2 ns | 35.6 ns | +1.3% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 19,000 | 52.1 ns | 54.9 ns | +5.5% | 3 | tie |
| back to back | sweep 4-7 mean | 4,638 | 48.3 ns | 43.4 ns | -10.1% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 4,638 | 71.5 ns | 67.7 ns | -5.3% | 3 | tie |
| back to back | sweep 8-15 mean | 935 | 66.8 ns | 55.2 ns | -17.4% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 8-15 p99 | 935 | 103.2 ns | 89.0 ns | -13.8% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 mean | 132 | 120.7 ns | 97.3 ns | -19.4% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 16-31 p99 | 132 | 175.2 ns | 130.2 ns | -25.7% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 32-63 mean | 26 | 216.5 ns | 163.1 ns | -24.7% | 3 | small sample |
| back to back | sweep 32-63 p99 | 26 | 305.4 ns | 235.3 ns | -22.9% | 3 | small sample |
| back to back | sweep 64+ mean | 6 | 735.1 ns | 416.2 ns | -43.4% | 3 | small sample |
| back to back | sweep 64+ p99 | 6 | 837.6 ns | 449.8 ns | -46.3% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 10,050 | 35.5 ns | 44.5 ns | +25.3% | 3 | tie |
| back to back | back-to-back rate | - | 55.6M/s | 49.2M/s | -11.6% | 3 | rt16 lower in every pass: holds |

### quiet hour, 24 Nov

| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|
| speed 1 (real time) | all messages p50 | 197,382 | 31.0 ns | 32.0 ns | +3.2% | 3 | tie |
| speed 1 (real time) | all messages p99 | 197,382 | 54.0 ns | 60.0 ns | +11.1% | 3 | tie |
| speed 1 (real time) | all messages p99.9 | 197,382 | 74.0 ns | 78.0 ns | +5.4% | 3 | overlap |
| speed 1 (real time) | sweep 1 mean | 2,354 | 43.9 ns | 47.8 ns | +8.8% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 1 p99 | 2,354 | 83.8 ns | 94.2 ns | +12.4% | 3 | rt16 higher in every pass: holds |
| speed 1 (real time) | sweep 2-3 mean | 666 | 52.0 ns | 52.9 ns | +1.7% | 3 | overlap |
| speed 1 (real time) | sweep 2-3 p99 | 666 | 96.6 ns | 98.5 ns | +2.0% | 3 | tie |
| speed 1 (real time) | sweep 4-7 mean | 127 | 69.9 ns | 61.7 ns | -11.7% | 3 | rt16 lower in every pass: holds |
| speed 1 (real time) | sweep 4-7 p99 | 127 | 114.1 ns | 104.6 ns | -8.3% | 3 | overlap |
| speed 1 (real time) | sweep 8-15 mean | 27 | 96.6 ns | 78.0 ns | -19.2% | 3 | small sample |
| speed 1 (real time) | sweep 8-15 p99 | 27 | 138.7 ns | 114.6 ns | -17.4% | 3 | small sample |
| speed 1 (real time) | sweep 16-31 mean | 8 | 127.0 ns | 117.3 ns | -7.6% | 3 | small sample |
| speed 1 (real time) | sweep 16-31 p99 | 8 | 145.8 ns | 121.7 ns | -16.6% | 3 | small sample |
| speed 1 (real time) | behind sweep (next 64) p99 | 494 | 52.1 ns | 57.3 ns | +10.0% | 3 | tie |
| speed 10 | all messages p50 | 197,382 | 29.0 ns | 31.0 ns | +6.9% | 3 | tie |
| speed 10 | all messages p99 | 197,382 | 53.0 ns | 60.0 ns | +13.2% | 3 | tie |
| speed 10 | all messages p99.9 | 197,382 | 75.0 ns | 79.0 ns | +5.3% | 3 | tie |
| speed 10 | sweep 1 mean | 2,354 | 44.0 ns | 46.0 ns | +4.4% | 3 | rt16 higher in every pass: holds |
| speed 10 | sweep 1 p99 | 2,354 | 94.2 ns | 96.1 ns | +2.0% | 3 | tie |
| speed 10 | sweep 2-3 mean | 666 | 52.1 ns | 52.0 ns | -0.2% | 3 | overlap |
| speed 10 | sweep 2-3 p99 | 666 | 99.0 ns | 98.0 ns | -0.9% | 3 | tie |
| speed 10 | sweep 4-7 mean | 127 | 66.1 ns | 63.5 ns | -3.9% | 3 | rt16 lower in every pass: holds |
| speed 10 | sweep 4-7 p99 | 127 | 116.0 ns | 105.6 ns | -9.0% | 3 | overlap |
| speed 10 | sweep 8-15 mean | 27 | 91.4 ns | 75.9 ns | -17.0% | 3 | small sample |
| speed 10 | sweep 8-15 p99 | 27 | 127.8 ns | 120.3 ns | -5.9% | 3 | small sample |
| speed 10 | sweep 16-31 mean | 8 | 130.6 ns | 106.1 ns | -18.8% | 3 | small sample |
| speed 10 | sweep 16-31 p99 | 8 | 169.0 ns | 130.2 ns | -23.0% | 3 | small sample |
| speed 10 | behind sweep (next 64) p99 | 494 | 51.6 ns | 59.2 ns | +14.7% | 3 | tie |
| back to back | all messages p50 | 197,382 | 16.0 ns | 18.0 ns | +12.5% | 3 | tie |
| back to back | all messages p99 | 197,382 | 36.0 ns | 44.0 ns | +22.2% | 3 | tie |
| back to back | all messages p99.9 | 197,382 | 51.0 ns | 112.1 ns | +119.8% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 mean | 2,354 | 26.5 ns | 30.9 ns | +16.6% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 1 p99 | 2,354 | 41.7 ns | 50.2 ns | +20.4% | 3 | overlap |
| back to back | sweep 2-3 mean | 666 | 35.8 ns | 36.8 ns | +2.9% | 3 | rt16 higher in every pass: holds |
| back to back | sweep 2-3 p99 | 666 | 54.9 ns | 58.7 ns | +6.9% | 3 | tie |
| back to back | sweep 4-7 mean | 127 | 52.3 ns | 48.1 ns | -7.9% | 3 | rt16 lower in every pass: holds |
| back to back | sweep 4-7 p99 | 127 | 70.5 ns | 72.4 ns | +2.7% | 3 | tie |
| back to back | sweep 8-15 mean | 27 | 76.8 ns | 62.1 ns | -19.1% | 3 | small sample |
| back to back | sweep 8-15 p99 | 27 | 103.2 ns | 75.3 ns | -27.1% | 3 | small sample |
| back to back | sweep 16-31 mean | 8 | 104.5 ns | 89.1 ns | -14.7% | 3 | small sample |
| back to back | sweep 16-31 p99 | 8 | 112.7 ns | 101.3 ns | -10.1% | 3 | small sample |
| back to back | behind sweep (next 64) p99 | 494 | 35.5 ns | 44.5 ns | +25.3% | 3 | tie |
| back to back | back-to-back rate | - | 58.0M/s | 50.8M/s | -12.4% | 3 | rt16 lower in every pass: holds |

## Synthetic verdicts

rt16 vs classic, median over passes; "holds" only if the sign of the difference is the same in every pass (ties under 10 ns for percentiles, at least 3 passes, 5 for Aeron, saturated panels excluded).

| set | mix | load | burst | metric | classic | rt16 | rt16 vs classic | passes | verdict |
|---|---|---|---|---|---|---|---|---|---|
| A | large | n/a | - | ns/msg | 24.3 ns/msg | 27.8 ns/msg | +14.3% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | add mean | 27.8 ns | 32.2 ns | +15.7% | 5 | rt16 higher in every pass: holds |
| A | large | n/a | - | cancel mean | 120.7 ns | 109.5 ns | -9.3% | 5 | rt16 lower in every pass: holds |
| A | large | n/a | - | match mean | 110.8 ns | 74.2 ns | -33.0% | 5 | rt16 lower in every pass: holds |
| A | large | n/a | - | amend mean | 125.6 ns | 125.6 ns | +0.0% | 5 | overlap |
| A | large | n/a | - | p50 | 34.0 ns | 40.0 ns | +17.6% | 5 | tie |
| A | large | n/a | - | p99 | 328.4 ns | 321.9 ns | -2.0% | 5 | tie |
| A | large | n/a | - | p99.9 | 408.8 ns | 425.4 ns | +4.1% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | ns/msg | 27.3 ns/msg | 30.3 ns/msg | +11.1% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | add mean | 27.1 ns | 30.8 ns | +13.5% | 5 | rt16 higher in every pass: holds |
| A | mixed | n/a | - | cancel mean | 122.3 ns | 109.4 ns | -10.5% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | match mean | 171.1 ns | 86.8 ns | -49.3% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | amend mean | 129.5 ns | 125.7 ns | -2.9% | 5 | rt16 lower in every pass: holds |
| A | mixed | n/a | - | p50 | 35.0 ns | 37.0 ns | +5.7% | 5 | tie |
| A | mixed | n/a | - | p99 | 331.7 ns | 318.7 ns | -3.9% | 5 | overlap |
| A | mixed | n/a | - | p99.9 | 1.16 us | 442.6 ns | -61.9% | 5 | rt16 lower in every pass: holds |
| B | large | 1M/s | 1 | p50 | 21.8 ns | 24.6 ns | +13.0% | 5 | tie |
| B | large | 1M/s | 1 | p99 | 280.8 ns | 279.8 ns | -0.3% | 5 | tie |
| B | large | 1M/s | 1 | p99.9 | 3.15 us | 3.47 us | +10.1% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p50 | 1.54 us | 1.73 us | +12.8% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99 | 3.34 us | 3.75 us | +12.5% | 5 | rt16 higher in every pass: holds |
| B | large | 1M/s | 100 | p99.9 | 3.75 us | 4.21 us | +12.5% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 1 | p50 | 20.8 ns | 23.7 ns | +13.6% | 5 | tie |
| B | large | 2M/s | 1 | p99 | 274.6 ns | 260.9 ns | -5.0% | 5 | rt16 lower in every pass: holds |
| B | large | 2M/s | 1 | p99.9 | 386.4 ns | 377.4 ns | -2.3% | 5 | tie |
| B | large | 2M/s | 100 | p50 | 1.53 us | 1.73 us | +12.8% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99 | 3.33 us | 3.74 us | +12.4% | 5 | rt16 higher in every pass: holds |
| B | large | 2M/s | 100 | p99.9 | 3.73 us | 4.18 us | +12.1% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 1 | p50 | 22.2 ns | 24.6 ns | +10.7% | 5 | tie |
| B | large | 5M/s | 1 | p99 | 457.9 ns | 290.7 ns | -36.5% | 5 | rt16 lower in every pass: holds |
| B | large | 5M/s | 1 | p99.9 | 4.17 us | 2.46 us | -41.0% | 5 | rt16 lower in every pass: holds |
| B | large | 5M/s | 100 | p50 | 1.54 us | 1.71 us | +11.1% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 100 | p99 | 3.45 us | 3.77 us | +9.2% | 5 | rt16 higher in every pass: holds |
| B | large | 5M/s | 100 | p99.9 | 6.71 us | 6.47 us | -3.6% | 5 | overlap |
| B | large | 10M/s | 1 | p50 | 83.8 ns | 66.8 ns | -20.3% | 5 | saturated |
| B | large | 10M/s | 1 | p99 | 495.7 ns | 480.1 ns | -3.2% | 5 | saturated |
| B | large | 10M/s | 1 | p99.9 | 2.36 us | 718.8 ns | -69.5% | 5 | saturated |
| B | large | 10M/s | 100 | p50 | 1.54 us | 1.70 us | +10.5% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99 | 3.33 us | 3.69 us | +10.6% | 5 | rt16 higher in every pass: holds |
| B | large | 10M/s | 100 | p99.9 | 3.75 us | 4.17 us | +11.3% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 1 | p50 | 283.6 ns | 259.0 ns | -8.7% | 5 | saturated |
| B | large | 15M/s | 1 | p99 | 786.5 ns | 797.3 ns | +1.4% | 5 | saturated |
| B | large | 15M/s | 1 | p99.9 | 1.04 us | 1.17 us | +11.7% | 5 | saturated |
| B | large | 15M/s | 100 | p50 | 1.54 us | 1.71 us | +11.0% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99 | 3.34 us | 3.71 us | +11.2% | 5 | rt16 higher in every pass: holds |
| B | large | 15M/s | 100 | p99.9 | 3.77 us | 4.23 us | +12.1% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 1 | p50 | 477.7 ns | 512.3 ns | +7.2% | 5 | saturated |
| B | large | 20M/s | 1 | p99 | 1.01 us | 1.83 us | +81.3% | 5 | saturated |
| B | large | 20M/s | 1 | p99.9 | 1.68 us | 9.41 us | +458.5% | 5 | saturated |
| B | large | 20M/s | 100 | p50 | 1.54 us | 1.70 us | +10.8% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99 | 3.35 us | 3.75 us | +12.1% | 5 | rt16 higher in every pass: holds |
| B | large | 20M/s | 100 | p99.9 | 3.89 us | 8.70 us | +123.5% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 1 | p50 | 22.7 ns | 25.1 ns | +10.4% | 5 | tie |
| B | mixed | 1M/s | 1 | p99 | 390.6 ns | 294.0 ns | -24.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 1 | p99.9 | 4.32 us | 3.43 us | -20.8% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p50 | 1.55 us | 1.87 us | +20.8% | 5 | rt16 higher in every pass: holds |
| B | mixed | 1M/s | 100 | p99 | 7.22 us | 4.31 us | -40.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 1M/s | 100 | p99.9 | 12.33 us | 5.34 us | -56.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p50 | 21.8 ns | 24.6 ns | +13.0% | 5 | tie |
| B | mixed | 2M/s | 1 | p99 | 383.5 ns | 286.5 ns | -25.3% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 1 | p99.9 | 5.12 us | 568.2 ns | -88.9% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p50 | 1.55 us | 1.87 us | +20.5% | 5 | rt16 higher in every pass: holds |
| B | mixed | 2M/s | 100 | p99 | 7.21 us | 4.29 us | -40.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 2M/s | 100 | p99.9 | 12.24 us | 5.31 us | -56.6% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p50 | 24.1 ns | 26.5 ns | +9.8% | 5 | tie |
| B | mixed | 5M/s | 1 | p99 | 3.24 us | 341.9 ns | -89.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 1 | p99.9 | 7.40 us | 2.27 us | -69.3% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p50 | 1.56 us | 1.85 us | +19.0% | 5 | rt16 higher in every pass: holds |
| B | mixed | 5M/s | 100 | p99 | 7.31 us | 4.28 us | -41.4% | 5 | rt16 lower in every pass: holds |
| B | mixed | 5M/s | 100 | p99.9 | 12.17 us | 5.33 us | -56.2% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 1 | p50 | 103.2 ns | 81.9 ns | -20.6% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99 | 4.34 us | 611.3 ns | -85.9% | 5 | saturated |
| B | mixed | 10M/s | 1 | p99.9 | 9.06 us | 1.39 us | -84.6% | 5 | saturated |
| B | mixed | 10M/s | 100 | p50 | 1.56 us | 1.84 us | +17.9% | 5 | rt16 higher in every pass: holds |
| B | mixed | 10M/s | 100 | p99 | 7.37 us | 4.28 us | -41.9% | 5 | rt16 lower in every pass: holds |
| B | mixed | 10M/s | 100 | p99.9 | 12.45 us | 5.32 us | -57.3% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 1 | p50 | 309.7 ns | 311.6 ns | +0.6% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99 | 6.08 us | 1.10 us | -81.8% | 5 | saturated |
| B | mixed | 15M/s | 1 | p99.9 | 10.83 us | 2.21 us | -79.6% | 5 | saturated |
| B | mixed | 15M/s | 100 | p50 | 1.60 us | 1.84 us | +14.9% | 5 | rt16 higher in every pass: holds |
| B | mixed | 15M/s | 100 | p99 | 8.21 us | 4.28 us | -47.9% | 5 | rt16 lower in every pass: holds |
| B | mixed | 15M/s | 100 | p99.9 | 13.19 us | 5.47 us | -58.5% | 5 | rt16 lower in every pass: holds |
| B | mixed | 20M/s | 1 | p50 | 527.0 ns | 590.9 ns | +12.1% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99 | 8.43 us | 1.90 us | -77.5% | 5 | saturated |
| B | mixed | 20M/s | 1 | p99.9 | 13.57 us | 20.09 us | +48.1% | 5 | saturated |
| B | mixed | 20M/s | 100 | p50 | 1.72 us | 1.97 us | +14.6% | 5 | rt16 higher in every pass: holds |
| B | mixed | 20M/s | 100 | p99 | 10.04 us | 4.65 us | -53.7% | 5 | rt16 lower in every pass: holds |
| B | mixed | 20M/s | 100 | p99.9 | 15.26 us | 23.08 us | +51.2% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1 | p50 | 87.6 ns | 88.5 ns | +1.1% | 5 | tie |
| C | large | 1M/s | 1 | p99 | 344.2 ns | 338.0 ns | -1.8% | 5 | tie |
| C | large | 1M/s | 1 | p99.9 | 462.1 ns | 453.6 ns | -1.8% | 5 | overlap |
| C | large | 1M/s | 100 | p50 | 2.88 us | 3.07 us | +6.7% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99 | 5.31 us | 5.66 us | +6.7% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 100 | p99.9 | 5.99 us | 6.38 us | +6.5% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p50 | 18.69 us | 20.55 us | +9.9% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99 | 36.59 us | 40.64 us | +11.1% | 5 | rt16 higher in every pass: holds |
| C | large | 1M/s | 1000 | p99.9 | 43.05 us | 49.42 us | +14.8% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1 | p50 | 258.5 ns | 229.2 ns | -11.3% | 5 | rt16 lower in every pass: holds |
| C | large | 10M/s | 1 | p99 | 785.0 ns | 786.4 ns | +0.2% | 5 | overlap |
| C | large | 10M/s | 1 | p99.9 | 1.10 us | 1.22 us | +11.3% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p50 | 2.88 us | 3.05 us | +6.0% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p99 | 5.31 us | 5.66 us | +6.5% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 100 | p99.9 | 5.97 us | 6.40 us | +7.2% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p50 | 18.67 us | 20.48 us | +9.7% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99 | 36.45 us | 40.42 us | +10.9% | 5 | rt16 higher in every pass: holds |
| C | large | 10M/s | 1000 | p99.9 | 43.78 us | 49.25 us | +12.5% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 1 | p50 | 89.5 ns | 90.4 ns | +1.1% | 5 | tie |
| C | mixed | 1M/s | 1 | p99 | 400.1 ns | 349.4 ns | -12.7% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1 | p99.9 | 4.12 us | 576.7 ns | -86.0% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p50 | 2.91 us | 3.22 us | +10.5% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 100 | p99 | 9.01 us | 6.17 us | -31.6% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 100 | p99.9 | 14.10 us | 7.32 us | -48.1% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1000 | p50 | 20.12 us | 22.35 us | +11.1% | 5 | rt16 higher in every pass: holds |
| C | mixed | 1M/s | 1000 | p99 | 45.40 us | 44.58 us | -1.8% | 5 | rt16 lower in every pass: holds |
| C | mixed | 1M/s | 1000 | p99.9 | 54.50 us | 53.04 us | -2.7% | 5 | overlap |
| C | mixed | 10M/s | 1 | p50 | 275.6 ns | 261.3 ns | -5.2% | 5 | overlap |
| C | mixed | 10M/s | 1 | p99 | 5.27 us | 1.04 us | -80.3% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1 | p99.9 | 10.28 us | 2.06 us | -79.9% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 100 | p50 | 2.91 us | 3.22 us | +10.5% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 100 | p99 | 9.34 us | 6.16 us | -34.0% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 100 | p99.9 | 14.66 us | 7.39 us | -49.6% | 5 | rt16 lower in every pass: holds |
| C | mixed | 10M/s | 1000 | p50 | 20.12 us | 22.10 us | +9.8% | 5 | rt16 higher in every pass: holds |
| C | mixed | 10M/s | 1000 | p99 | 45.43 us | 44.10 us | -2.9% | 5 | overlap |
| C | mixed | 10M/s | 1000 | p99.9 | 54.54 us | 53.12 us | -2.6% | 5 | rt16 lower in every pass: holds |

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
