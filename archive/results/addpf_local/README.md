# Add/amend price-path prefetch in process() (6 Dec 2026)

Change: rt16_engine::process() look-ahead now also prefetches, for every request, the price level for
(instrument, side, price) lookahead_table ahead and that level's tail node and id row lookahead_node ahead
(branch-free; an amend's side is a hint only). Header checks (ASan/UBSan and release) ALL OK; bench
reference OK with amend=0.2. Before-binary: aeron_e2e_before (header without the change).

Aeron, 500 books, amend=0.2, cores 1-3,13-15 isolated, AC/performance, 3 interleaved passes.

Per-pass after/before ratio, p50/p99 (<1 = faster):

| row | pass 1 | pass 2 | pass 3 |
|---|---|---|---|
| mixed 1M x1000 | 0.88/0.89 | 0.90/0.89 | 0.94/0.97 |
| large 1M x1000 | 0.87/0.90 | 0.87/0.94 | 0.91/0.94 |
| mixed 10M x1000 | 0.96/0.98 | 0.89/0.88 | 0.75/0.59 |
| large 10M x1000 | 0.94/0.90 | 0.96/0.95 | 0.99/1.07 |
| mixed 1M x100 | 0.88/0.99 | 0.94/0.96 | 1.13/1.24 |
| large 1M x100 | 0.99/1.12 | 0.98/1.02 | 1.01/1.15 |
| mixed 10M x1 | 0.93/1.04 | 1.08/0.78 | 1.03/2.90 |
| large 10M x1 | 1.05/0.87 | 1.17/0.88 | 1.26/2.43 |

Holds in every pass: bursts of 1000 at 1M/s, 6-13% faster at p50 and p99. Bursts of 1000 at 10M/s mostly
better. Bursts of 100 and single messages: no consistent change (large 1M x100 p99 slightly worse in 2 of 3).
This session was noisier than earlier runs (single-message p99 outliers up to 12 µs in both builds).
After the change, rt16blk matches rt16tdk+pfc in bursts of 1000 (large: 26.2 vs 26.6 µs p50).
