# Five engines side by side (23 Dec 2026)

rt16 and rt32, in C++ and in Rattle, against classic, on the perf box (core 4, 5 interleaved passes, kernel
6.12.0-264.29.1, CPU mitigations off, everything on reserved huge pages). The charts are in
`../huge_pages/latency/report/index.html`; this folder holds the raw files.

| Folder | What |
|---|---|
| `mfence/` | **The run the report uses.** Each latency sample ends when the request's writes have reached the cache. |
| `lfence/` | The same run with the older clock, which stops when the instructions are done. |
| `mitigations/` | An earlier build of the test programs with CPU mitigations on and off, one boot each. |
| `slow_es.txt` | ES messages above 2 us, rt16 and classic, 4 passes. |
| `REVISION`, `queue.sh`, `all.sh` | The code and the commands. |

- Workloads: the ES day (24 Nov), 500 synthetic books, and the same 500 books with every quantity times 70,000. Rattle rt16
  takes at most 4,095 lots, so it is not in the last one.
- **Rattle rt32 is not proved**, only tested: same fills, results and merge counts as the C++.
- Why two clocks: with one engine per program, GCC compiled the C++ add so that the old clock also waited for its writes, and
  Rattle's did not. That added about 14 ns to C++ adds on 500 books only. With `mfence` every engine is charged for them.
- Do not compare these with the replay or Aeron charts: it is a different test program.
