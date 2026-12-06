# Client id in the node row (6 Dec 2026) -- kept

rt16_engine with the ID table: a row entry is now {ticket, client} (8 bytes, 128-byte row),
so a fill reads the client from the node's own row instead of a dependent read of
loc_[ticket].client (IBS: both were DRAM misses, in series). loc_ shrinks to the location only.
Checks: sanitizer + release ALL OK; lob_bench reference OK.

In-process rt16blk, 500 books, amend=0.2, per-type means (ns), seeds 0-2, before | after:
- mixed match, 8+ orders swept: 709 751 745 | 490 488 476 (0.64-0.69)
- mixed match, 2-3 / 4-7: 0.69-0.81 / 0.63-0.75; large 2-3 and 4-7: 0.58-0.66
- add: +2-8% (32-33 -> 33-35 ns); cancel and amend: level

Aeron, 5 passes, after/before: mixed 10M single p99 0.80-0.94 (all passes), 10M x100 p99
0.95-0.98 (all); burst p50 rows +1-4% in every pass (the add cost). Others mixed.
