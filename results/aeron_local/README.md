# rt16blk vs classicblk through Aeron IPC (9 Dec 2026)

Commit 8d059bf. `aeron_e2e 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=1..5`, 5 passes,
variant order alternated (`run.sh`). CPUs 1-3,13-15 isolated with tuna (matcher 2, producer 3;
6 GPU driver threads of gnome-shell/claude-desktop stayed allowed), aeronmd on 5, performance
profile, AC. All 60 runs OK.

Percentiles in ns, median of 5 passes (min/max in the summary script output in the session):

| mix | rate | burst | p50 rt16/classic | p99 rt16/classic | p99.9 | p99.99 |
|---|---|---|---|---|---|---|
| large | 1M | 1 | 92 / 86 | 505 / 511 | 3725 / 3130 | 16045 / 15790 |
| large | 10M | 1 | 461 / 321 | 1573 / 1322 | 14326 / 9537 | 29803 / 25105 |
| large | 10M | 100 | 3025 / 2815 | 6021 / 5400 | 13494 / 13995 | 25375 / 32037 |
| large | 10M | 1000 | 23492 / 21217 | 47244 / 42565 | 55319 / 53735 | 63744 / 66497 |
| mixed | 1M | 1 | 88 / 86 | 529 / 757 | 3496 / 8235 | 17704 / 19062 |
| mixed | 10M | 1 | 571 / 381 | 2234 / 8355 | 12893 / 16419 | 26256 / 28670 |
| mixed | 10M | 100 | 3226 / 2965 | 7033 / 12161 | 19725 / 20356 | 39250 / 33579 |
| mixed | 10M | 1000 | 25956 / 23371 | 52143 / 53616 | 61399 / 65807 | 73691 / 83147 |

Holding in every pass: rt16 p50 is higher at 10M single (large 431-481 vs 311-341; mixed 551-631
vs 381-401) and in bursts (about 8-10%). rt16 p99 is lower on mixed at 1M and 10M single and
bursts of 100 (10M single: 2064-4157 vs 8265-8866). Large p99 and every p99.9+ overlap.

Far tail: at 1M single both engines show p99.9 2-12 us, p99.99 10-21 us, max 25-56 us. Same for
both, so it is outside the book code; not yet split between Aeron, producer and machine
(aeron_e2e has no no-book variant).

Cause of the p50 gap: rt16 is now slower per message in process (lob_bench throughput, same day,
results/wide_local: large 36.9 vs 31.3 ns, mixed 40.8 vs 36.8; cancel +11, amend +26 ns), after
classic got 5-20% faster on 8 Dec (results/gen_local, untraced). The CLAUDE.md figures (p99
0.22-0.24x at 10M single) predate that.

Correction (found 10 Dec): `run.sh` alternated the variant order per pass (`only=classicblk,rt16blk`
or the reverse), but `aeron_e2e` at the time built its engines in a fixed order in code and ignored
the order in `only=`. Every one of these 9 Dec runs therefore had rt16blk first inside each
(rate, burst) group, classicblk second. The order was never alternated, so a first-place or
second-place effect is not averaged out of these numbers. `aeron_e2e` now honours the `only=` order
and writes a `turn` column (position within the group) to its csv.
