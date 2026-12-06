# Match-path prefetch in process() (6 Dec 2026) -- rejected, reverted

Tried: for immediate-or-cancel adds, prefetch the best opposite level 8 ahead, its head node and id row
4 ahead, and the ticket entries (loc_) of that node's orders 2 ahead. Header checks and bench reference OK.

A/B against the add-prefetch version (rt16blk, Aeron, 500 books, amend=0.2, 5 passes, order alternated):
no row improves in every pass; p50 is 1-4% slower in every pass in 5 of 12 rows (e.g. mixed 10M single,
mixed 1M x100). Match-type latency at mixed 10M single: p50 451 -> 491 ns, p99 2.95 -> 3.14 µs.
Ratios: python3 results/addpf_rerun/ratios.py results/matchpf_local 5 matchpf addpf (CSVs kept here).

Reverted; the header is back to the add-prefetch version (binary identical to the one measured).
