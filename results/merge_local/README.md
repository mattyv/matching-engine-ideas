# Deferred merging: what it costs and which triggers earn it (9 Dec 2026)

ThinkPad P14s Gen 6, core 2 isolated with tuna, performance profile, AC. `lob_bench 500 amend=0.2
seed=1..5`, variants interleaved with the order rotated per seed. All runs OK. Each variant is a
scratch copy of `include/lob/rt16_engine.hpp` at 8d059bf (`*.diff` here), built with the Makefile's
bench flags and the copy's include dir first.

## 1. Merge off (`nomerge_first/`, `nomerge.diff`)

Trigger forced false. In-process throughput faster in every seed by 1.8-3.2 ns/msg; memory 89 ->
114-117 MB; mixed match p99 922 -> 1032 ns. Serialised cancel/amend means: no consistent change.
Engine instructions (whole run, seed 1, `noop` subtracted): classic 51.5G, rt16 71.0G, merge off
67.9G. So merging is few instructions but about half of rt16's throughput gap to classic; IBS showed
rt16 issuing about 4x classic's prefetch-to-DRAM traffic.

## 2. Counters (`counters/`, untimed, seeds 1 and 2 agree within 0.2%)

Large mix (mixed within a point). Totals over warm-up and timed messages.

| trigger at | triggers | folds | folds per trigger |
|---|---|---|---|
| 8 orders | 647k | 119k | 18.3% |
| 4 orders | 318k | 17k | 5.5% |
| 2 orders | 306k | 14k | 4.5% |
| all | 1.27M | 150k | 11.8% (12.7% of prefetched lines used) |

Folds fail because the node before is full (1.07M of 1.12M failures). A node that failed at 8 almost
never folds at 4 or 2: its neighbours have not changed.

## 3. Trigger variants (`timing/`)

Throughput ns/msg, min/median/max:

| mix | classic | current | 8 only (`t8`) | 8 only, no next prefetch (`t8p`) | off |
|---|---|---|---|---|---|
| large | 31.0/31.3/31.7 | 36.5/36.9/37.9 | 35.6/36.1/36.7 | 36.9/37.3/38.0 | 33.6/34.2/35.6 |
| mixed | 36.2/36.9/37.5 | 39.7/40.6/41.0 | 38.9/39.5/40.4 | 40.0/40.3/41.5 | 36.8/37.3/37.8 |

`t8` faster than current in all 10 seed/mix pairs (0.3-1.7 ns); memory 89.4 -> 90.0 MB; match p99
unchanged. `t8p` no better than current: the node after is usually the level's tail, which adds
read anyway. Adopted: `t8`. Merge off is still about 2 ns faster than `t8`; that remainder (folds
plus the remaining trigger prefetches) is not yet split.
