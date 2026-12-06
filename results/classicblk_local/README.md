# Fair baseline: classicblk vs rt16blk (6 Dec 2026)

classicblk = include/lob/classic_engine.hpp: linked-list classic with rt16_engine's full contract
(tickets, crossing check, results, leaves, rejects, process() with the same look-ahead).
Differential test bench/classic_engine_check.cpp: exact fills/results/level totals vs rt16_engine,
two-sided incl. marketable limits; 4 planted bugs caught. Both engines OK vs the reference.

Aeron, 500 books, amend=0.2, 5 passes (seed = pass), median p50 / p99 us:
  mixed 10M x1:    classic+pfc 0.14/6.64  classicblk 0.50/8.73  rt16blk 0.49/2.11  (rt16/classicblk p99 0.22-0.24 every pass)
  mixed 10M x100:  2.11/10.10  3.21/12.77  3.16/6.61  (p99 0.51-0.53)
  mixed 1M x100:   2.21/13.90  3.28/14.11  3.35/8.94  (p99 0.57-0.67)
  mixed x1000:     p99 rt16/classicblk 0.86-0.95
  large: rt16blk and classicblk level (p99 ratio ~1.0)
  p50: rt16blk = classicblk within a few % everywhere.

In-process mean ns (median of 3 seeds), mixed: classic+pfc / classicblk / rt16td+pfc / rt16blk
  add 29/40/31/33; cancel 31/145/38/145; amend 37/156/76/161
  match 1: 45/53/58/61; 2-3: 77/86/88/97; 4-7: 176/190/130/146; 8+: 1954/1988/417/487
Note: the blk engines' in-process cancel (145) is the same for both; process() is called per timed
message there, so the look-ahead has nothing to see. Under Aeron blocks it does.
Memory at 500 books in-process: classicblk 160 MB, rt16blk 89 MB.
