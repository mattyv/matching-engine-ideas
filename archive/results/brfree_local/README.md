# Branch-free merge trigger in cancel_located() (6 Dec 2026) -- rejected, reverted

Masks + cmov instead of the trigger/neighbour branches (IBS: ~25% of rt16blk's mispredicts). Checks OK.
Aeron, 500 books, amend=0.2, 5 passes, order alternated:
```
not ok: []
brfree / before, per pass p50|p99 ratio; 'all<1' = faster in every pass
large 1M x1     p50 med 1.00 [0.98-1.05] mixed | p99 med 1.00 [0.99-1.01] mixed
large 1M x100   p50 med 1.02 [1.00-1.04] mixed | p99 med 0.97 [0.91-1.10] mixed
large 1M x1000  p50 med 1.03 [0.98-1.05] mixed | p99 med 1.05 [0.98-1.07] mixed
large 10M x1     p50 med 1.23 [1.18-1.31] all>1 | p99 med 1.11 [0.68-1.20] mixed
large 10M x100   p50 med 1.00 [1.00-1.02] all>1 | p99 med 1.03 [0.98-1.04] mixed
large 10M x1000  p50 med 1.01 [1.01-1.05] all>1 | p99 med 1.02 [1.01-1.06] all>1
mixed 1M x1     p50 med 1.00 [0.98-1.00] mixed | p99 med 1.00 [0.99-1.01] mixed
mixed 1M x100   p50 med 1.02 [1.02-1.08] all>1 | p99 med 1.06 [0.98-1.45] mixed
mixed 1M x1000  p50 med 1.01 [1.01-1.03] all>1 | p99 med 1.03 [1.01-1.07] all>1
mixed 10M x1     p50 med 1.18 [1.12-1.23] all>1 | p99 med 1.14 [0.91-1.24] mixed
mixed 10M x100   p50 med 1.02 [1.01-1.03] all>1 | p99 med 1.03 [1.00-1.10] mixed
mixed 10M x1000  p50 med 1.01 [1.00-1.03] mixed | p99 med 1.01 [0.97-1.05] mixed
```
Worse: 10M single p50 +18-23% in every pass; several burst rows +1-3% in every pass. Reverted.
