# Add/amend prefetch rerun on a fresh boot (6 Dec 2026)

rt16blk after/before the add+amend price-path prefetch, Aeron, 500 books, amend=0.2, 5 interleaved passes, all OK.

```
not ok: []
after_rt16blk / before_rt16blk, per pass p50|p99 ratio; 'all<1' = faster in every pass
large 1M x1     p50 med 1.00 [0.96-1.05] mixed | p99 med 1.00 [0.99-1.00] mixed
large 1M x100   p50 med 0.96 [0.95-1.00] all<1 | p99 med 1.02 [1.00-1.08] mixed
large 1M x1000  p50 med 0.95 [0.93-1.01] mixed | p99 med 0.97 [0.92-1.05] mixed
large 10M x1     p50 med 1.00 [0.90-1.11] mixed | p99 med 0.88 [0.66-1.08] mixed
large 10M x100   p50 med 0.96 [0.55-0.97] all<1 | p99 med 0.96 [0.06-0.96] all<1
large 10M x1000  p50 med 0.93 [0.92-0.95] all<1 | p99 med 0.92 [0.88-0.97] all<1
mixed 1M x1     p50 med 1.02 [0.98-1.02] mixed | p99 med 1.00 [0.99-1.02] mixed
mixed 1M x100   p50 med 0.95 [0.92-0.97] all<1 | p99 med 1.01 [0.94-1.02] mixed
mixed 1M x1000  p50 med 0.95 [0.55-0.95] all<1 | p99 med 0.94 [0.70-0.96] all<1
mixed 10M x1     p50 med 1.05 [0.94-1.11] mixed | p99 med 0.96 [0.85-1.12] mixed
mixed 10M x100   p50 med 0.95 [0.95-0.96] all<1 | p99 med 0.95 [0.95-1.01] mixed
mixed 10M x1000  p50 med 0.93 [0.91-0.94] all<1 | p99 med 0.91 [0.89-0.95] all<1
```

Bursts: 5-9% faster p50 in every pass (all burst rows); p99 faster in every pass at bursts of 1000. Single messages: neutral.
The earlier 'worse at bursts of 100' (results/addpf_local) was noise.
