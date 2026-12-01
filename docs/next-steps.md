# Next steps

## 1. Bare-metal run with hardware counters (the main one)

The sandbox VM cannot separate designs within 30% when cold and has no counters. A real x86 Linux
server answers the open questions.

**Machine**: any bare-metal x86 with AVX-512. Options looked at on 1 Dec 2026 (check prices):
AWS `c7i.metal-24xl` (about $4.28/h on demand), Latitude.sh hourly metal, Hetzner monthly
dedicated. Vast.ai is a poor fit (shared GPU hosts, containers). Matt's Mac is an M2, which
cannot run this code and has 128-byte cache lines anyway. He expects an x86 Linux box in about a
week.

**Before running**

```
grep -o -w -E "avx512bw|avx512_vbmi2|bmi2" /proc/cpuinfo | sort -u
perf stat -e cache-misses true
```

**Run**

```
g++ -O2 -march=native -std=c++20 bench/lob_bench.cpp -o lob_bench
./lob_bench 1 100 500 csv=bare_metal.csv
scripts/run_perf.sh ./lob_bench 100 500
```

`scripts/run_perf.sh` has not been run on real hardware yet. Expect to adjust event names for
the CPU. Note that `perf stat` counts the whole process, including workload generation and
warm-up, so the script also runs `noop` alone as a baseline to subtract.

**Set up for a fair run**: pin to one core (`taskset -c N`), isolate it if possible, set the
governor to performance, and enable huge pages (`echo always > /sys/kernel/mm/transparent_hugepage/enabled`,
or reserve 1 GB pages). Record the CPU model and cache sizes with the results.

**What to look for**

- Does the smaller footprint cut LLC misses at 100 to 500 books?
- Does the cold match-latency advantage of running totals hold?
- Cold cancel latency, which the VM could not rank.
- Whether huge pages change the ordering.

## 2. Simulated cache test (can be done anywhere)

Instrument the benchmark to record every cache line each operation touches and feed that through
a small cache model with realistic sizes (say 48 KB L1, 2 MB L2, 30 MB L3). Reports lines touched
and modelled misses per add, cancel and match. Noise-free and repeatable. It is a model, not the
CPU, but it would say whether the bare-metal run is worth paying for. Valgrind's cachegrind cannot
be used because it does not support AVX-512.

## 3. AVX2 fallback for running totals

So the design runs on machines without AVX-512. The compare, subtract and tag search have AVX2
forms; the "close the gap" step needs a shuffle table in place of `VPCOMPRESSB`/`VPCOMPRESSW`.
Measure what it costs.

## 4. Ideas worth a variant

Roughly in order of expected value.

1. **Prefetch from the inbound queue.** Decode the next few messages early and start their one
   stalled read in advance. Probably worth more than any layout change, and it helps classic too,
   so test both.
2. **One-line node with IDs replacing tags** (8 orders per line). Tests whether one line per
   operation beats density.
3. **Tombstones with clean-up** against tags plus compress, on a cancel-heavy mix. Measure slot
   waste first.
4. **Home node inside the level line.**
5. **Digits instead of tallies** for the bitmap family.
6. **Neighbour-first node allocation.**

## 5. A better workload

The public Flash One harness (see `docs/references.md`) has a drifting mid-price, power-law
depth, and a mix of cancels, IOC orders and modifies, plus 34 edge-case tests and a book audit.
Engines plug in as a shared library behind a C interface. Running classic and `rt16t` through it
gives an outside yardstick. Modifies matter: they are what breaks "order ID as address".

A drifting mid-price is also needed before the ladder ideas (ring, mirrored mapping, re-basing)
can be tested at all.

## 6. Known gaps in the benchmark

- Identity is 4 bytes; a real one is 8 to 12.
- One side of the book only; no modifies, no IOC.
- No market-data output path.
- Orders larger than a node's cap exit with an error in `rt16` (over 65,535) and `bm*`.

## Questions for Matt that were never answered

- Which setting matters most: a single-product matcher, a multi-product partition, or firm-side
  book building? Running totals answer "how much is ahead of my order" in one step, which is a
  firm-side queue-position feature the classic list lacks.
- Is the goal something fast, or something new? The bitmap is the more original idea; running
  totals are the more likely win.
