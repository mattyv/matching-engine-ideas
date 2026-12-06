# rt16blk vs rt16td+pfc through Aeron: where the extra time goes (5 Dec 2026)

Matcher CPU 2, producer CPU 3, driver CPU 5; cores 1-3,13-15 isolated with tuna; AC, performance profile.
Scenario for profiling: 500 books, 1M msg/s, bursts of 1000, both mixes.

## Counters on the matcher core (perf record -C 2, unthrottled, 3 passes), per timed message

| | rt16td+pfc | rt16blk |
|---|---|---|
| work cycles (not polling) | 186-198 | 241-251 |
| L2 fills | 0.70-0.78 | 1.13-1.18 |
| fills from same-CCX core / L3 | 0.91-1.05 | 1.13-1.19 |
| DRAM fills | 0.57-0.68 | 0.61-0.67 |

Earlier sampled runs at 20k-50k periods hit the 50k/s sample-rate cap (13,764 throttle events) and are not used.

## Precise loads (IBS, ldlat >= 128 cycles), timed window

rt16blk: 82-91 slow loads; rt16td+pfc: 51-55. The extra ones are in rt16_engine::match, at
loc_[ticket].client (fill id lookup for each filled resting order) and the free-list push.
rt16td+pfc (bench RT16T) reads the id from the node row and never recycles tickets, so it does neither.

The hypothesis that process() stalls on frames still in the producer's cache is refuted: cross-core fills are equal.

## A/B: fill callback ignores the id (aeron_e2e_noid.cpp, scratch build), mixed sizes, median of 3, µs

| rate | burst | blk p50 | blk-noid p50 | td p50 | blk p99 | blk-noid p99 | td p99 |
|---|---|---|---|---|---|---|---|
| 1M | 1 | 0.08 | 0.08 | 0.08 | 0.49 | 0.48 | 0.48 |
| 1M | 100 | 3.27 | 3.15 | 2.60 | 9.83 | 8.75 | 7.66 |
| 1M | 1000 | 27.95 | 25.85 | 20.67 | 72.97 | 68.02 | 57.74 |
| 10M | 1 | 0.30 | 0.28 | 0.22 | 1.89 | 1.30 | 1.00 |
| 10M | 100 | 3.03 | 2.96 | 2.47 | 6.52 | 5.83 | 4.92 |
| 10M | 1000 | 23.59 | 22.97 | 17.70 | 50.51 | 48.03 | 35.58 |

Dropping the id load closes about two thirds of the 10M single-message p99 gap, and about 30% of the burst gap.
The rest is not yet attributed. Candidates: the ticket free-list stores in loc_ on fill and cancel, and ticket allocation on add.
