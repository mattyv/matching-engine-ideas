# Unproved Rattle engine against the C++ engines, ES replay flat out (perf box, 20 Dec 2026)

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
