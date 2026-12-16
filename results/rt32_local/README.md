# rt32 against rt16 and classic (16 Dec 2026)

In process, CPU 2 isolated with Tuna, performance profile, mains power, GCC 16.2, 5 passes, one process per
engine, order rotated (`run.sh`). All 45 runs OK. All figures: `summary.txt`. The engine change was not yet
reviewed or committed when this was run; the engine code for rt16 was the same as in the commit. Power state: logged at the start, then every 10 s from pass 3 (`power.log`).

Median of 5 passes, ns unless stated:

| | rt16 | rt32 | classic | Holds in every pass |
|---|---|---|---|---|
| **ES replay**, mean per message | 18.2 | 19.9 | 18.8 | rt32 slower than rt16 |
| ES, sweep of 64+ orders (28 a run) | 330 | 406 | 551 | rt32 slower than rt16, faster than classic |
| **Generated, 95% wide, mixed**, mean match | 187 | 99 | 119 | rt32 faster than rt16 |
| same, per message back to back | 43.8 | 36.7 | 32.1 | rt16 slowest, classic fastest |
| same, memory (MB) | 958 | 114 | 160 | yes |
| **Generated, usual sizes, mixed**, mean match | 110 | 125 | 214 | rt32 slower than rt16, faster than classic |
| same, memory (MB) | 90 | 114 | 160 | yes |

- Small orders: rt16 is the better of the two.
- Orders too large for 16 bits: rt32 beats rt16 on matches and memory. Classic still has the best throughput.
- Not timed: Aeron, AVX2, or real BTC data.

## The same source can differ by 20% between builds

`build_effect/`: the ES replay, three builds of the benchmark, 5 interleaved passes. Median mean, ns per message:

| Build | rt16 | rt32 | classic |
|---|---|---|---|
| `before`: commit c1cdc7b, no rt32 in the program | 22.6 | - | 18.8 |
| `timed`: the build used above | 18.4 | 19.5 | 20.5 |
| `fixed`: the same plus power logging | 18.9 | 20.6 | 18.7 |

rt16 compiled on its own gives the same machine code from the old and new headers (the coding agent's check), so the
engine did not get faster. GCC compiles the engine into the benchmark's timed loop, and what else is in
that program changes how it does so. So:

- A gap of about 10% between engines is within what a rebuild can move. rt16 against classic on ES per message
  is not settled, including the 22.8 against 18.6 reported on 15 Dec (`results/gcc162_local`).
- rt32 slower than rt16 on ES held in both builds that contain it (6% and 9%).
- The large gaps (long sweeps, wide orders, memory) are well outside it.

A first version of the power logging marked its functions `gnu::cold`. GCC then treated `main()` as cold and
built the whole benchmark for size, which cost rt16 about 20%. It is gone from the programs: the run scripts
log the power state around each run instead (`scripts/power_state.sh`).

## Before and after: did templating change rt16? (`before_after/`)

The last commit's benchmarks (c1cdc7b) against this one's, 5 passes, order alternated, power state logged around each of
the 40 runs (always performance, mains). Figures: `before_after/summary.txt`. rt16, median change:

- ES replay: 22.9 to 18.5 ns per message, faster in every pass and every sweep size. This is the build effect above, not
  a faster engine: compiled on its own, rt16 (and classic) is the same instruction for instruction.
- Generated orders: between 4% faster and 3% slower, no slowdown holding in every pass. Memory unchanged.
