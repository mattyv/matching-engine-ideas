# matching-engine-ideas

Experiments with order-book queue layouts for an exchange matching engine on x86: a unary
bitmap queue, bitmap-plus-leftover encodings, and SIMD running totals, benchmarked against a
classic linked-list book.

- Start with [`CLAUDE.md`](CLAUDE.md) for the brief and vocabulary.
- [`docs/design.md`](docs/design.md) describes each layout.
- [`docs/findings.md`](docs/findings.md) has the results so far.
- [`docs/next-steps.md`](docs/next-steps.md) is the plan.

```
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench
./lob_bench 1 100 500 csv=out.csv
```

Short version of the results: the classic book is hard to beat. It wins a hot book by 20 to 40%.
The best node design (running totals with a tail cache) draws level when the book is cold and
uses under half the memory. All timings so far come from a noisy 2-vCPU VM and need confirming
on bare metal.
