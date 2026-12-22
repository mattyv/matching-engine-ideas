# Unproved Rattle engine against the C++ engines (perf box, 20 Dec 2026)

## The "before verification" baseline (the numbers to compare the proved engine with)

Patched Rattle (prefetch), memory locked in both languages once the engine is built, i7-13700 CPU 4, 5 interleaved passes,
medians. `locked.txt`, `timed7.sh`, `timed7.log`. All 140 runs gave the same fills and results and took no page fault while timed.
ES is 5 Nov; "500 books" is the synthetic stream described below. Latency is mean / p99 in ns, each request alone (no
look-ahead), about 8 ns of clock included.

| | Rattle | rt16 Clang | classic Clang | rt16 GCC -O3 LTO | classic GCC -O3 LTO |
|---|---|---|---|---|---|
| ES, ns per message | **14.2** | 15.0 | 12.3 | 17.4 | 14.8 |
| 500 books, ns per message | **34.4** | 31.7 | 23.8 | 34.4 | 25.4 |
| ES cancel | 25 / 47 | 24 / 40 | 18 / 31 | 26 / 45 | 22 / 32 |
| ES, 8-15 orders swept | 74 / 108 | 71 / 109 | 68 / 106 | 68 / 106 | 71 / 111 |
| ES, 32-63 | 202 / 297 | 191 / 279 | 207 / 353 | 185 / 273 | 222 / 370 |
| ES, 64+ | 414 / 1335 | 383 / 1231 | 477 / 1669 | 373 / 1194 | 508 / 1760 |
| 500 books, 32-63 | 563 / 971 | 463 / 829 | 805 / 1328 | 452 / 822 | 815 / 1349 |

- **Throughput of the final engine (commit 11c55af), the number to compare with after the proof:** ES 14.77 (14.56-14.87) and
  500 books 34.72 (34.13-34.79), against 14.99 and 32.16 for rt16 by Clang in the same run (`final.txt`, `timed8.sh`, 5 passes).
  Its look-ahead skips a dead ticket's node instead of forming an address past the pool, which a proof could not allow; that
  costs about 4% on ES (14.24 before, same run) and 2% on the 500 books (34.15). The table above and the latency rows are
  from just before that change.
- **With layer 1 proved** (ticket table, node operations, price bitmap; commit b87fa9d), same run, 5 passes: ES 14.84 against 14.85
  for the unproved engine, 500 books 34.78 against 34.78 (`layer1.txt`, `timed9.sh`). No cost so far.
- **Code shape for layer 2** (`level_shape.txt`, `timed11.sh`; 5 passes, medians, 500 books / ES, ns): the level operations were moved
  into functions in a trial copy and timed before being proved. Current engine 34.15 / 14.57; all functions moved 38.22 / 14.86. One
  function caused all of it: `rest_in_new_node`, with the occupancy bit set after the call. With that function back inline (`v_c1`)
  33.99 / 14.56. Setting the bit inside the function, at its original place, compiles to the same program as `v_c1`, so that is
  the shape being proved. Why the position costs 4 ns is not known. `v_b` is byte-identical to the full level shape: a control.
- **Code shape for merging** (`merge_shape.txt`, `timed12.sh`; 5 passes, medians, 500 books / ES, ns), timed before being proved:
  layer 2 shape (`c1`) 34.62 / 14.83; merging as free functions (`m1`) 34.63 / 14.75; the same without the occupancy clear that a
  merge can never need (`m2`) 34.65 / 14.67. `m2` is the shape being proved: no cost on books, 1% faster on ES in every pass.
- **Code shape for the whole engine** (`engine_shape.txt`, `timed13.sh`; 5 passes, medians, 500 books / ES, ns), timed before being
  proved: `m2` 34.71 / 14.76; matching, resting and cancelling as free functions (`f2`) 34.64 / 14.65, although it runs 0.7-1.0%
  more instructions. No cost. A noisier run than the others: every version had one slow pass on books (37-44 ns).
- **Layers 1–4 proved.** With the original host image, the integrated replay matches every executable and allocated
  section of the timed `rattle_f2`. The 20 Dec medians of **14.65 ns/message on ES** and **34.64 ns/message on 500 books**
  apply to the proved engine. [Five-pass results](engine_shape.txt)
- Rattle's latency rows are a little high: its call to the shared clock costs about 17 instructions more than the C++ one.
- The longest single message is about 4.4 us in nearly every variant, so it is the machine's, not an engine's.
- **Newer numbers (22 Dec):** all memory on reserved huge pages and 4,100 price levels, 15.1 ns on ES and 31.5 on 500 books
  (`results/dell_local/README.md`, "Everything on reserved huge pages"). The engine is unchanged; its replay program moves the memory.
- On 20 Dec Rattle had no huge pages; the C++ did. **Chunked pools were tried and rejected** (`rattle_chunked`): they get huge pages
  but cost 46% on ES (20.7) and 26% on the 500 books (43.5), because every access goes through a chunk table.
- A branch-free tail-cache update in cancel (`rattle_mask`) was tried and not adopted: 1% slower on ES, 3% faster on the
  500 books, cancel p99 unchanged on ES.

# Earlier runs the same day (memory not locked)

## First comparison, ES flat out

i7-13700, CPU 4, performance governor, AVX2, blocks of 64, interleaved, one process per run; every run gave the same
fills and results hash. The time includes the hashing of fills and results, the same in both languages. ns per message,
min / median / max. No latency percentiles were taken. The Rattle engine does no prefetching and gets no huge pages;
the C++ engines have both.

| 24 Nov, 5 passes (`compilers.txt`) | min | median | max |
|---|---|---|---|
| classic, Clang 22 -O3 | 12.68 | 12.70 | 12.79 |
| **Rattle (LLVM), unproved** | 13.60 | 13.61 | 13.65 |
| rt16, Clang 22 -O3 | 15.17 | 15.20 | 15.22 |
| classic, GCC 16.2 -O2 | 15.19 | 15.21 | 15.25 |
| classic, GCC 16.2 -O3 LTO (the release flags) | 15.47 | 15.49 | 15.53 |
| rt16, GCC 16.2 -O2 | 17.42 | 17.45 | 17.49 |
| rt16, GCC 16.2 -O3 LTO (the release flags) | 18.76 | 18.89 | 18.95 |

`both_days.txt`: 7 passes on each of two days with the GCC -O3 LTO build only. Rattle 13.47 and 13.04 (medians, 24 and
5 Nov), rt16 18.76 and 18.20, classic 15.36 and 14.87.

The C++ is `rattle/replay/cpp/replay_twin.cpp`, with `allow_wide_orders = false`. An agent's compiler build on CPUs
8-15 was paused during both sets. The Clang binary was built on the laptop (`-march=raptorlake`, GCC 16.2's libstdc++
linked in, no LTO), the GCC ones on the box (`-march=native`).

## Like for like: the look-ahead (added later the same day)

The table above is **not** like for like: Rattle's look-ahead compiles to nothing (its prefetch is an empty function), while
the C++ look-ahead ran. ES uses under 3,000 nodes, all in cache, so there the look-ahead is pure cost. With it switched off in the
C++ (distances larger than the block of 64), 24 Nov, 5 passes, `lookahead.txt`, `timed3.sh`, medians:

| | look-ahead on | look-ahead off |
|---|---|---|
| **Rattle** | not available | **13.66** |
| rt16, Clang 22 | 15.31 | 13.58 |
| classic, Clang 22 | 12.67 | 11.09 |
| rt16, GCC -O3 LTO | 18.74 | 16.83 |
| classic, GCC -O3 LTO | 15.26 | 13.98 |

So Rattle and C++ run the same design at the same speed (0.6% apart). This says nothing about books too big for the
cache, which is what the look-ahead is for.

## Prefetch, huge pages, and a book too big for the cache

Same box, core and rules; 5 passes, medians, ns per message. ES is 24 Nov. "500 books" is made by
`rattle/replay/cpp/gen_books.cpp` (seed 1): about 500,000 resting orders, 46 MB touched, against 30 MB of L3. It is built
to miss the cache, not to look like a market. `rattle_prefetch` needs `rattle/patches/prefetch.patch`.
Files: `prefetch_es.txt`, `prefetch_books.txt`, `timed4.sh`.

| | ES | 500 books |
|---|---|---|
| Rattle, stock compiler (no look-ahead, no huge pages) | 13.62 | 51.45 |
| **Rattle with prefetch** (no huge pages) | 14.53 | **34.40** |
| rt16 Clang, huge pages off | 15.28 | **34.16** |
| rt16 Clang | 15.23 | 31.51 |
| rt16 Clang, look-ahead off | 13.59 | 39.91 |
| rt16 Clang, look-ahead and huge pages off | 13.67 | 45.45 |
| classic Clang | 12.64 | 22.88 |
| classic Clang, huge pages off | 12.69 | 26.10 |
| rt16 GCC -O3 LTO | 17.72 | 34.20 |
| classic GCC -O3 LTO | 15.43 | 24.45 |

## Latency by sweep size

`latency2.txt`, `timed6.sh`: each request timed alone (so no look-ahead), the same C clock object (`lfence; rdtsc`) called
by both languages, 5 passes, medians in ns. ES is 5 Nov. The clock's own cost (about 8 ns, every variant) is included.
C++ built by Clang 22. Rattle is the stock compiler and gets no huge pages, so "rt16, no huge pages" is its fair partner.
Memory was not locked in these runs. Rattle's clock call goes through an adapter of about 17 instructions.

| mean / p99 | Rattle | rt16, no huge pages | rt16 | classic |
|---|---|---|---|---|
| ES cancel | 26 / 51 | 24 / 42 | 24 / 41 | 18 / 31 |
| ES, 1 order swept | 36 / 50 | 38 / 53 | 38 / 52 | 33 / 44 |
| ES, 8-15 | 71 / 108 | 73 / 111 | 72 / 108 | 68 / 106 |
| ES, 32-63 | 200 / 296 | 197 / 295 | 192 / 285 | 206 / 350 |
| ES, 64+ | 411 / 1325 | 398 / 1284 | 386 / 1245 | 475 / 1659 |
| 500 books, cancel | 92 / 258 | 88 / 252 | 72 / 227 | 61 / 173 |
| 500 books, 8-15 | 222 / 483 | 206 / 437 | 177 / 397 | 240 / 453 |
| 500 books, 32-63 | 571 / 1010 | 535 / 955 | 462 / 832 | 825 / 1358 |

`latency.txt` (`timed5.sh`) is an earlier run with a different clock in each language. Do not use its Rattle rows.
