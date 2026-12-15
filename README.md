# matching-engine-ideas

A header-only exchange matching engine for x86 (`include/lob/rt16/engine.hpp`, C++26): order
queues stored as running totals in 64-byte nodes, fed blocks of requests over Aeron IPC.
`include/lob/classic/engine.hpp` is a linked-list engine with the same contract, kept as the
baseline.

Against that baseline (500 books, mixed sizes): equal median latency, 0.22 to 0.95 times the p99
under load, a quarter of the latency on matches that sweep 8 or more orders, about 55% of the
memory. Details in `results/classicblk_local/README.md`.

- `CLAUDE.md`: the brief, layout of the repo, build and run.
- `toolchain.mk`: the compilers (GCC 16.2 and Clang 22) and how to override them.
- `docs/decisions.md`: why things are the way they are.
- `archive/`: the research phase that chose this design.
