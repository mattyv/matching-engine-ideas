# AMEND messages, amend=0.2 (6 Dec 2026)

20% of warm-up and timed steps are amends (`amend=0.2`); adds, cancels and matches share the rest in
their usual proportions. An amend targets a live order picked the way a cancel picks one. 70% cut the
size in place (new size uniform in [1, old-1]). The other 30%, and every 1-lot, move the price 1-3
ticks at the same size. Semantics follow `lob::rt16_engine::amend()`:
- same price, lower size: reduce in place, queue position kept;
- same price, same size: no-op;
- anything else: cancel, then re-add at the back of the new level, with the same handle.

All benchmark orders are sells and matches are IOC buys, so a moved order never crosses.
Every run reports OK against the reference (checksum of client id x filled qty, resting lots).

Cores 1-3,13-15 isolated (0 user threads left); matcher on 2, producer on 3, driver on 5; AC power,
performance profile. 3 interleaved passes, 500 books, `load=1M,10M burst=1,100,1000`.
Full tables: summary.md (`python3 results/amend_local/summarize.py`). Run: results/amend_local/run.sh.

Aeron, mixed sizes, all messages, µs, median [min-max] of 3:

| | classic+pfc | classicm+pfc | rt16td+pfc | rt16tdk+pfc | rt16blk |
|---|---|---|---|---|---|
| 10M single, p99 | 7.18 [6.52-7.81] | 6.96 [6.94-7.29] | 1.27 [1.18-1.63] | 2.29 [1.78-2.54] | 2.45 [2.16-2.92] |
| 10M single, p50 | 0.14 | 0.25 | 0.30 | 0.32 | 0.44 |
| 1M x100, p99 | 14.02 [12.75-14.63] | 14.45 [12.67-14.47] | 7.31 [6.98-8.71] | 9.16 [9.03-9.30] | 10.29 [9.57-10.60] |
| 1M x100, p50 | 2.25 | 2.59 | 2.94 | 3.05 | 3.40 |
| 10M x100, p99 | 10.95 [9.84-11.09] | 10.73 [10.54-10.92] | 5.54 [5.43-5.64] | 6.59 [6.29-7.23] | 7.52 [6.92-7.66] |
| 10M x100, p50 | 2.15 | 2.53 | 2.74 | 2.89 | 3.25 |
| 1M x1000, p99 | 60.2 [57.8-64.9] | 70.0 [66.6-71.1] | 65.4 [63.1-74.3] | 67.0 [65.0-71.3] | 78.9 [75.7-80.2] |
| 1M x1000, p50 | 18.7 | 22.9 | 24.5 | 25.3 | 30.1 |

Amends only, Aeron, mixed sizes, 1M single (a quiet market: service time, little queueing), p50 / p99:
classic+pfc 0.10 / 0.41, classicm+pfc 0.18 / 0.56, rt16td+pfc 0.18 / 0.56, rt16tdk+pfc 0.20 / 0.53,
rt16blk 0.21 / 0.56. Under bursts an amend's latency equals the overall figure (queueing dominates).

Reading:
- The ranking from tk_local holds with amends: in bursts the node designs keep a much shorter p99
  than classic on mixed sizes (about half at 10M single and x100). Classic keeps the best p50, and is
  best everywhere on large sizes.
- rt16td+pfc -> rt16tdk+pfc -> rt16blk keeps the same staircase as tk_local.
- Compared loosely with tk_local (amend=0, same machine, different session, not interleaved), amends
  add about 0.3 µs to rt16td+pfc's 10M single p99 (0.94 -> 1.27) and about 0.8 to rt16blk's
  (1.62 -> 2.45). A price move is a cancel plus an add, so the extra work is expected.
