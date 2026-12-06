# Results

All from the same 2-vCPU Intel Xeon 2.3 GHz VM (AVX-512, 260 MB L3, huge pages not granted).
See `docs/findings.md` for what each run showed and how far to trust it.

| Run | Source | What it tested |
|---|---|---|
| `run1` | `bench/history/lob_bench1.cpp` | Single book, classic vs original bitmap. Flawed harness. |
| `run2` | `bench/history/lob_bench2.cpp` | Many books, serialised latency, three bitmap layouts. |
| `run3` | `bench/history/lob_bench3.cpp` | Adds running totals, unit-16 and unit-256 bitmaps. |
| `run4` | `bench/history/lob_bench4.cpp` | 128-byte node versions with identities inline. |
| `run5` | `bench/history/lob_bench5.cpp` | Tail cache for running totals. |

`bench/lob_bench.cpp` is run 5's code with every variant selectable through `only=`.

CSV columns (runs 2 to 5): `books, live, mix, variant, thr_min, thr_med, thr_max` (ns per message,
back to back, 5 interleaved runs), `lat_mean`, `add_p50, cancel_p50, match_p50`,
`add_p99, cancel_p99, match_p99` (ns, serialised), `slots` (pool high-water mark), `mb`, `ok`
(1 = matched the reference model).

The `.txt` files are the raw console output, including the VM noise calibration at the end
(`noise cpu`, `noise mem`).
