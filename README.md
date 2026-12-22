# matching-engine-ideas

A header-only exchange matching engine for x86 (`include/lob/rt/engine.hpp`, C++26): order
queues stored as running totals in 64-byte nodes, fed blocks of requests over Aeron IPC.
`include/lob/classic/engine.hpp` is a linked-list engine with the same contract, kept as the
baseline.

Against that baseline, on the Dell perf box (Core i7-13700, 22 Dec 2026, everything the engines touch on reserved 2 MiB
pages, no failed runs):

| | rt | classic |
|---|---|---|
| Real ES futures data, typical message (p50) | 31 ns | 30 ns |
| Real ES, p99 | 67 ns | 62 ns |
| Real ES, sweeps of 32-63 orders (mean) | 179 ns | 261 ns |
| Real ES, flat out | 49-51M/s | 56-57M/s |
| Over Aeron, 10M/s, mixed sizes, typical message | 243 ns | 276 ns |
| The same, p99 | 0.97 us | 5.33 us |
| The same, worst message in five runs | 5.7 us | 21.1 us |
| Order storage in use, 500 books, 5M orders | 90 MB | 160 MB |
| Memory reserved at startup for that | 1.98 GB | 0.21 GB |

So classic is slightly faster on a typical ES message, and rt is steadier: long sweeps cost less and the tail under mixed load
is shorter. With large orders in bursts, classic is 6-11% ahead at p99. rt reserves far more memory because it guarantees room
for every order even if each one ends up alone in a node.

**Rattle.** A port of the rt engine in Rattle, with proofs (`results/rattle_local/README.md`), against the C++ engines in one
harness. ns per message flat out, median of five interleaved passes, same results from all three:

| | Rattle | rt | classic |
|---|---|---|---|
| Real ES, a whole day | 15.1 | 18.1 | 15.3 |
| 500 books | 31.5 | 33.3 | 22.8 |

Rattle is compiled by LLVM and the C++ by GCC, so part of the gap may be the compiler. This is a different test from the first
table; don't compare across them.

**Two things huge pages taught us.** Taking all memory from a reserved pool at startup lets the box run with the kernel's own
huge-page scanner off: no message in 54 ES replays took more than 8.4 us, against pauses of up to 609 us with the scanner on. And
huge pages alone made 500 books *slower*: 4,096-price tables are exactly 64 KiB apart, so every book's busy prices fought over the
same few cache sets. Four spare prices per table (4,100) cut the time by 26-36% in C++ and 28% in Rattle, and cost 0.1-0.3 ns on a
single market. Details in `results/dell_local/README.md`.

- `CLAUDE.md`: the brief, layout of the repo, build and run.
- `toolchain.mk`: the compilers (GCC 16.2 and Clang 22) and how to override them.
- `docs/decisions.md`: why things are the way they are.
- `archive/`: the research phase that chose this design.
