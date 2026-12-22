# matching-engine-ideas

Matt's exchange matching engine, built on x86. The research phase (Nov to Dec 2026) compared about
65 order-book layouts and chose **`rt16`**: running totals in 64-byte nodes, with a tail cache, a
ticket table and deferred merging. That work is in `archive/` (start at `archive/README.md`;
read `archive/docs/findings.md` before re-proposing an old idea). **The engine now moves forward
header-only in `include/lob/`.**

## Where things are

| Path | What |
|---|---|
| `include/lob/rt/engine.hpp` | The engine, `rt_engine<Policy>` (one class for both widths; the aliases `rt16_engine<>` and `rt32_engine<>` pick the width's default policy). Add/cancel/amend with matching internal, for a set of instruments, each with a buy and a sell side, sharing one node pool and one ticket table. `process(block, fill, done)` applies a block of 32-byte `lob::request` records in order, prefetching ahead within the block (handle path: ticket → node; price path: level → tail node and id row). The handle (the exchange order id) is `generation << 32 | ticket`: tickets are reused LIFO (up to `max_live_orders`), each reuse bumps the generation, and a cancel or amend with a handle that names no live order is refused (`cancel` returns false, `amend`/`process()` give `result::stale`) for any 64-bit value. The client's own account/trader id (`owner`, u32) is stored with the ticket in the node's id row (128 bytes at 16 bits, 64 at 32; indexed by tag, not slot) and reported in fills with the ticket. Every fill reports `leaves`; an order that finds no room to rest gives `result::rejected`, not an assert. So does a price outside the book (nothing changed; an amended order stays live and `resting` is its handle). One policy type sets levels per side, merge delay (a power of two; the tail cache and deferred merging are always on), look-ahead distances, `node_capacity`, `max_live_orders`, `generation_bits`, `allow_wide_orders` (default true; false compiles the wide-node paths out of a 16-bit book, and then an order that may rest must be at most 65,535 lots, a debug-build precondition, with a release build storing a wrong size; immediate-or-cancel orders may be any size; no effect at 32 bits), and `total_bits` (16, the default and primary, or 32; `rt32_default_policy` and the alias `rt32_engine<>` are the 32-bit experiment: 8 orders per node, a u64 tail cache, a 32-byte level entry, no wide nodes, but a node's total is still overflow-checked as a subtraction so an order that does not fit opens a new node; built and checked, not timed). `collect_stats` (policy, off by default, compiled away) gives `stats()` counters (requests, rejects by cause, placements, merges by position and outcome, sweeps, levels, block sizes); `census()` walks the books on demand. **C++26**; checks are the macros in `contract.hpp` (off with `-DNDEBUG`); every table (best prices, bitmap, levels, tickets, pools) is a `std::pmr` vector in one block (`detail::table_block`, `common/request.hpp`) taken from the constructor's memory resource, huge pages by default. Wide books should use `lob::staggered_levels(n)` (`common/price_ladder.hpp`). |
| `include/lob/rt/node.hpp` | The 64-byte node (`detail::rt_node<Total>`; `rt16_node` is the 16-bit one, `rt32_node` the 32-bit one) and its row operations, includable on its own; its top comment explains how a level is stored (nodes, running totals, tags, wide nodes). Two bodies per operation, chosen at compile time: AVX-512 (BW+VL+VBMI2: mask and compress) or AVX2 fallback (vector masks, slide-and-blend, byte shuffle); `LOB_RT_FORCE_AVX2` forces AVX2 on an AVX-512 machine; neither gives an `#error`. Each operation has a 16-bit and a 32-bit version in both bodies. Both bodies stay compiled where AVX-512 exists so `bench/node_ops_check.cpp` can compare them byte for byte. |
| `include/lob/rt/stats.hpp` | `rt_stats` counters and `rt_census` result types, with `for_each_counter()`. Plain data; the engine fills them. |
| `include/lob/classic/engine.hpp` | The baseline: price ladder plus an intrusive doubly linked list of 32-byte orders, with exactly `rt_engine`'s contract (tickets, crossing check, results, rejects, `process()` look-ahead). Every claim about the `rt` engine is made against this. |
| `include/lob/common/request.hpp` | Shared by both: `request`, `request_type`, `side`, `time_in_force`, `opposite()`, `strided_requests` (views an Aeron block in place), the huge-page memory resource. |
| `include/lob/common/ticket_table.hpp` | Shared by both: `handle`, `result`, and the ticket table (free list, generations, live check, `can_alloc()` for the atomic reject). |
| `include/lob/common/price_ladder.hpp` | Shared by both: the price-ladder mapping, book and level index arithmetic, and the per-book occupancy: a layered bitmap (one summary bit per 64-level word, a third layer above 4,096 levels) plus a remembered best level per book, so the crossing check is one load and the search after a level empties is one step per layer. `-DLOB_LADDER_SEARCH_SCAN` builds the old scan-from-position-0 instead, for timing old against new (`make ladder-both`). A price at or above `levels_per_book` gives `result::rejected`, nothing changed, handle still live (a stale handle is reported as stale first; both engines; `requests_rejected_bad_price` in rt stats). `staggered_levels(n, entry_bytes)` gives the level count to use for wide books, so instruments' level tables do not fall in the same cache sets (4096 -> 4100). |
| `include/lob/common/contract.hpp`, `book_contracts.hpp` | Preconditions and postconditions, checked in debug builds only. `contract.hpp`: `LOB_PRE` (the caller's obligation), `LOB_POST`, `LOB_INVARIANT`, plus `LOB_CAPTURE` (a value taken before an operation) and `LOB_CONTRACT_CALL` (a call that exists only for checks). A failure prints `lob contract failed: <kind>: <condition> (file:line)` and aborts. Under `-DNDEBUG` conditions sit inside `sizeof` (never evaluated) and the debug-only calls vanish. Native C++26 contracts are not an option: Clang 22 doesn't support them and the standard feature isn't settled. `book_contracts.hpp`: the postconditions, written once for both engines. Lots: filled + rested + discarded == qty; a refusal changes nothing, except that an rt amend refused for want of a node has already removed its order; the resting handle is live; an emptied order's ticket is free or held by the incoming order's remainder (the first four are checked); a cancel removes exactly the order's lots; `process()` calls `done` once per request, in order. Fair trading (rules 1-16, with worked examples in the file's header): (1) no fill is worse than the limit price; (2) the first fill is at the best opposing price (the remembered best level, taken before the call) and later fills never return to a better one; (3) fills at one price follow arrival order and the first is the oldest order at the best price; (4) every fill but the last of a call empties its order; (5) after an add or a re-adding amend, a remainder that rests (or an IOC remainder dropped) leaves nothing tradeable opposite, and a re-add refused for room must have crossed nothing; (6) an in-place reduction (or an unchanged or price-refused amend) keeps the order's arrival number, a re-add gets a new, bigger one; (7) each fill's price and owner match what the resting order was placed with, and its leaves match the size last recorded for it (updated by each reduction and fill); (8) after a call that filled, the best opposing price left is no better than the last fill's (exactly it, with the same oldest order, if the last fill left lots), and if the last fill emptied its order and that price is still the best, its oldest order is now a newer one; (9) the queue is in arrival order, checked locally after each change (rt, both widths: the changed node's slots and its two neighbour nodes; classic: an order against the two it sits between, also after an in-place reduction); (10) after an add or a re-adding amend that rests, the order's actual level, owner and size equal what was asked for (the price asked, the owner passed in or held before, the remainder); (11) a level that holds orders is marked in the occupancy bitmap that every best-price fact comes from, a level with no orders totals 0 and is not marked, and a level of one node (rt) or one order (classic) totals what it holds; classic also checks that a cancel frees the pool slot of the order it was asked to cancel (rt does it with rule 16). Rules 1-4 and 7 are judged per fill inside the tally's wrapper; the tally records the new size in the debug record, and changes nothing else. The ticket table keeps debug-only members: a live-order count, `is_free(ticket)`, and a record per ticket (`record_placed`, `arrival_of`, `records()`: arrival number, ladder position, owner and size), stamped when an order is placed to rest. Not checked: the total of a level of more than one node or order, and the opposing level's total after a trade against the fills (each needs a walk or a before-total for every level touched), and the owner in an engine's row against the record except when an order comes to rest and on a fill. rt also checks one node, after each change to it, including a wide node after a part fill or an in-place shrink (rules 12-14: running totals strictly increase over `count`, and a wide node's size is at least 1; tags in use are distinct and `free_tags` is exactly the rest; the level's tail cache equals its last node's last total and free tags, and for a wide last node only the free-tags half is specified, 0: the total half is 0 if the node was added last, or the low 16 bits of its size at the time the node after it left, which can go stale; rule 15: every slot's ticket is live and its location entry points back to that node and tag, so the engine writes a ticket's location before checking the node it joined, and both merge folds rewrite moved locations first); (16) a cancel removes the order it was asked to: right after the removal, if the named order's node still exists, its tag is free and in no slot (rt, both widths; also the take-out of a re-adding amend, and before it the id row at the named location must hold the named ticket; a cancel of the neighbouring order of equal size passed every other rule, and rule 15 alone caught it only by accident); classic checks an order's links with its two neighbours and its level's ends. None of it adds anything to a release build: the object code of `lob_bench`, `replay_bench` and `rt_engine_check` (compiled with `-c`, no LTO, GCC 16.2, `-DNDEBUG`) is instruction for instruction identical to the commit before at -O2 and -O3, `-march=native` and `x86-64-v3` (12 comparisons, 16 Dec 2026, before the look-ahead change of that evening); `aeron_e2e` and the LTO links were not compared. Public `add`/`cancel`/`amend`/`process` are thin wrappers over private `*_unchecked` bodies, each with a Requires / Ensures / On refusal comment. **The engine refuses at runtime only for a price outside the book, no node or order slot, no ticket, or a stale handle.** Field validity (instrument below the count, valid side and time in force, qty of at least 1, no u32 overflow of a level's total, a known request type, `level_total()` with an in-range instrument and price) is the caller's precondition, checked only in debug builds: a future gateway enforces it (`docs/gateway.md`). No whole-book walks. The fuzz test is built with `-UNDEBUG` so these run in it. |
| `rattle/` | A Rattle/AnTT version of the engine, meant to be fully proved. `rattle/book` is the specification (a flat list of orders, oldest first) and its proved theorems; start at `rattle/README.md`. `rattle/engine` is an unproved port of rt16 that gives the same fills, results and merge counts as the C++ on both ES days (`rattle/engine_check/run.sh`); `rattle/replay` times it (`results/rattle_local`: the baseline before verification, close to the C++ built by Clang). Read `book/specs/`, not `book/lemmas/`. Its caps (2^20 live orders, 2^20 nodes, 4,095 lots, no wide orders) are its own, not the C++ defaults. Needs the patched Rattle compiler, built, in `../rattle-prefetch` (branch `prefetch` of the fork `mattyv/rattle`; stock Rattle has no prefetch). |
| `bench/lob_bench.cpp` | In-process harness: workload generator (size mixes, amends, `wide=` orders above 65,535 lots, `seed=`), reference model (prints `OK`/`MISMATCH`), throughput, serialised latency, latency bins by type/size/depth/orders swept (`FILE.bins.csv`), load test (`load=`, `burst=`, `FILE.load.csv`). Variants: `rt16blk`, `classicblk` (default), `rt16hdr` (per-message calls), `noop`, `noopblk` (block-shaped floor). `widerest=0` keeps `wide=` to the IOC sizes (no wide resting adds); building with `-DLOB_RT16_NO_WIDE_ORDERS` (here and in `replay_bench`, `aeron_e2e`) sets `allow_wide_orders = false` for rt16 and makes that the default; `stats=1` prints engine counters (never a clean timing); `hist=1` writes latency histograms. `-DLOB_BENCH_LEVELS=132` builds every engine with spare levels (default 128, the workload's width) to time the staggered width. |
| `bench/aeron_e2e.cpp` | End to end: a producer process publishes requests over Aeron IPC; the matcher drains blocks and calls `process()`. Variants `rt16blk`, `classicblk`, `noop`; `hist=1`; CSV has `turn` and clamped-sample columns. |
| `bench/replay_bench.cpp`, `scripts/es_to_requests.py` | Real CME ES market-by-order replay (Databento `GLBX.MDP3` `mbo`; data and converted files in `~/data/databento`, `~/data/replay`, outside the repo). Converter turns a day into requests + the venue's fills; harness replays a UTC window (`from=`/`to=`) open loop at `speed=1` (real time), `speed=F` (compressed) or `max`, `max_gap=` caps quiet gaps; reports per type, matches by sweep size, and messages behind a 16+ sweep. Oracle: engine fills vs CME fills (0.35-0.67% of aggressors differ, venue fill order; rt16 and classic identical). API key in `~/.config/databento/key`. |
| `bench/instrument_bench.cpp` | What timestamps, HdrHistogram, Quill and XTR add to the matching loop, on the ES replay (`make instrument_bench`, not part of `check`; fetches the libraries into `build/third_party`). Every variant must match the reference checksum; dropped log records are counted. Results: `results/dell_local/instrument`. |
| `bench/rt_engine_check.cpp` | Replays the bench workloads through `rt_engine` (five configs: default, `merge_delay` 1 and 64, tiny look-ahead, 200 levels; each plain and via `process()`) and through rt32 configs (default, `merge_delay` 1, wide book, stats, few nodes, few tickets) against the reference, plus hand-built rt32 scenarios (`rt32_extremes`: level totals up to 0xFFFFFFFF; `rt32_overflow_checks`: a node's total must not wrap, built with NDEBUG on purpose). |
| `bench/rt_stats_check.hpp` | Shared, header-only: the counter consistency checks (`counters_consistent`) and the tallies (`Observed`) of what a caller did, used by `rt_engine_check` and the fuzz test. |
| `bench/node_ops_check.cpp` | Equivalence test of the AVX-512 and AVX2 node operations at both widths (every slot/count, random rows, whole-node byte compare, guard bytes around the rows, a fixed set of nodes with totals at 2^15/2^31 and the largest value), plus a scalar model (loops, no vectors) that each compiled body is checked against on valid nodes, so an AVX2-only build (`check-v3`) has an oracle too; part of `make check`. `make check-avx2`, `check-v3` and the `-scan` variants (`check-scan`, `check-avx2-scan`, `check-v3-scan`; `make check-all` runs all six, and `check-clang` and `check-clang-avx2`, the same checks built by Clang 22) rerun the checks and a short `lob_bench` correctness run with the AVX2 path forced / built for `-march=x86-64-v3`. |
| `bench/classic_engine_check.cpp` | Differential test: identical two-sided streams (marketable limits, IOC, both amend kinds, pool and ticket exhaustion, stale and forged handles, 3-bit and 1-bit generations) through both engines, and through rt32 configs (including orders above 2^31); fills, results (including `stale`) and level totals must match exactly. |
| `tests/rt_fuzz_*.cpp`, `tests/rt_fuzz_common.hpp`, `CMakeLists.txt` | FuzzTest property test of `rt_engine`, split into fourteen files linked into one binary so they compile in parallel (shared models, configs and helpers in `rt_fuzz_common.hpp`, namespace `rt_fuzz`, which also refuses to build with `NDEBUG`; the fuzzed configs are spread over `rt_fuzz_run_a..f.cpp`; `rt_fuzz_rt32.cpp` holds the directed tests of what differs at 32 bits, `rt_fuzz_nowide.cpp` those of `allow_wide_orders = false` (exactly 65,535, big IOC, death tests), and `run_f` fuzzes two no-wide configs and four rt32 configs, one with a small node pool), against a reference model (every config with `collect_stats` on; each sequence ends with `rt_check::counters_consistent` from `bench/rt_stats_check.hpp`, the same counter checks `rt_engine_check` makes) plus directed tests with exact counter values (`Stats*`, `Census*`), the node's two debug row checks on hand-built nodes (`RTNodeRowChecks`, both widths), and the merge's size limit when there are no wide nodes, at exactly the largest total and (16-bit no-wide only; at 32 bits a level's u32 total makes it unbuildable) one lot over (`MergeFoldsAtExactly*`). It generates only requests that meet the contracts' preconditions, plus the engine's four runtime refusals (price outside the book, no node, no ticket, stale handle; `EveryRefusalCauseIsGenerated` fails if one never happens). Each input runs either as single calls or (a fuzzed flag) regrouped into `process()` blocks of varying size; a block is built against the model before it runs, so inside blocks the test leaves out adds and amends whose outcome under a nearly full pool it cannot foresee, and models only two refusals: an add that needs a ticket or a node when none is left (`EveryRefusalCauseIsGenerated` requires blocks to reach both). Amend refusals for lack of a node are fuzzed through single calls only. The postconditions are the engine's own contract checks, so the test is built with `-UNDEBUG` and does not compile with `NDEBUG` (RelWithDebInfo defines it; until 15 Dec the fuzz and mutation builds ran with contracts and asserts off). `RTEngineContractDeathTest` breaks the amend precondition on purpose (death tests). It also explicitly instantiates the engine so that a member no test calls shows in the coverage gate. CMake only because FuzzTest needs it. |
| `scripts/test_header.sh`, `coverage_gate.py`, `mutate_header.sh`, `mull.yml`, `tidy.sh` | Fuzz, coverage gate, Mull mutation test, clang-tidy. Run natively (`make fuzz`, `make mutate`), pinned to the compact cores; Clang 22 (to match mull-22) with GCC 16.2's libstdc++ (`toolchain.mk`). Step 3 of `test_header.sh` runs the fuzz and directed tests twice (normal, and `-DLOB_RT_FORCE_AVX2`), merges line coverage, writes `results/header_check/coverage/` (`uncovered_<header>.txt`, `summary.txt`) and FAILS on any never-executed line not in `coverage/accepted.md` (matched by source text; an entry accepts exactly one line, or exactly `xN` lines: fewer fails too), and on missing input (a header with no instrumented line in some mode, a failed llvm tool). It covers the rt headers, the common headers and the contract headers (`contract.hpp`, `book_contracts.hpp`); `classic/engine.hpp` is left out because the fuzz test does not run it (step 1 runs `bench/classic_engine_check.cpp` with contracts on, without coverage). Steps 1-3 run partly in parallel, each ninja build with `LOB_BUILD_JOBS` compiles (default 1, so at most 3 x jobs + 2 = 5 compiles at once), and a sampler logs the lowest MemAvailable to `out/test_header/memavailable_min_mb.txt` (it kills nothing). Step 1 also runs the rt32 overflow scenarios of `rt_engine_check` (`rt32-overflow`) under ASan/UBSan with `-DNDEBUG`. `LOB_EXTRA_FLAGS=...` adds compiler flags to every build in `test_header.sh` and `mutate_header.sh`; `LOB_ONLY_COVERAGE=1` skips steps 1-2 (0 or unset runs them); `MULL_OUT=dir` redirects the mutation report. `mutate_header.sh` caps its memory the same way: `LOB_BUILD_JOBS` (default 4) and `LOB_MULL_WORKERS` (default 12; one run of the test binary peaks at about 830 MB), and records the lowest MemAvailable in `$MULL_OUT/memavailable_min_mb.txt` (the sampler is `start_memory_sampler` in `scripts/toolchain.sh`). clang-tidy is not installed. |
| `scripts/e2e_run.sh` | Driver for Aeron end-to-end runs. **Still laptop-only**: its cores, tuna isolation and power handling are the laptop's, and it does not use `scripts/machine.sh`. |
| `scripts/power_state.sh` | A helper to source: `power_state LABEL [CPU]` prints one line (time, label, platform profile, mains, boost, and the governor, energy preference and maximum clock of CPU, 2 by default) and a `WARNING: power` line if the profile is not `performance` or mains is not 1. It only reads `/sys`. **Every timing script must log the state immediately before and after each timed run**, never during one (`latency_runset.sh`, `replay_runset.sh` write it to `run.log` through `machine.sh`; `e2e_run.sh` sources it and writes to its output, for `POWER_CPU`). Power is logged by the scripts, never by compiled code. |
| `scripts/machine.sh` | Sourced by `latency_runset.sh` and `replay_runset.sh`: every difference between the two timing machines, so the scripts name no core, power tool or path. Chosen from `/proc/cpuinfo` (`MACHINE=laptop` or `MACHINE=box` overrides; an unknown CPU stops the script; `MACHINE=box DRY_RUN=1` works on the laptop and reads no box-only file). **laptop**: timing core 2, sudo tuna isolation (2,14; Aeron 1-3,13-15), powerswitch and AC checked, driver on 5, spare cores 4-11,16-23, `power_state` log lines. **box** (Dell OptiPlex 7010, i7-13700, AVX2): timing core 4, no isolation (no password-free sudo; CPUs 4-6 are `nohz_full`, and the script refuses to run unless that file reads exactly `4-6`, CPU 4's governor is `performance` and `no_turbo` is 0), Aeron `mcore=4 pcore=5 ccore=9` with the driver on 8 and process mask 0-15, spare cores 8-15, and a `box_state` line (governor, energy preference, no_turbo, nohz_full, CPU 4 thermal-throttle counts, load, SwapFree) before and after each run; compilers from the environment (`GXX=`, `CLANGXX=`, `CLANG=`). It writes the `machine NAME, CPU, core N` line near the top of `run.log`. |
| `scripts/latency_runset.sh`, `scripts/replay_runset.sh`, `scripts/report.py` | The standard latency run set (A in-process, B load sweep, C Aeron, D untimed stats; restores tuna/powerswitch on exit on the laptop) and the ES replay run set, both on either machine through `machine.sh`, and the Plotly report (`.venv`, `requirements.txt`): highlights, terms, percentile spectra, verdict table ("holds" only if every pass agrees). `report.py` reads the `machine` line of `run.log` and names the machine, core, CPU family, the power or governor settings and the clock caveat from it; a run set without the line is taken to be the laptop's (10 Dec 2026). A replay set carries its own machine line (its captions name it, and the caveats name both machines when they differ). Outcome sentences are built from the verdicts, not fixed; with no replay set the replay terms and caveats are left out; the front page shows whether memory was locked in the Aeron runs, the number of `WARNING` lines in `run.log` and whether the box's thermal-throttle counts grew. |
| `results/classicblk_local` | The fair comparison, `rt16blk` vs `classicblk` (6 Dec 2026). |
| `results/dell_local` | Everything measured on the perf box, with a `README.md`; the current report (16 Dec 2026). |
| `results/es_flags_local` | Laptop side of the -O3 slowdown hunt (16 Dec 2026). |
| `results/latency_local` | First full run set (10 Dec 2026): report in `report/index.html`. |
| `results/aeron_local` | rt16blk vs classicblk through Aeron, 5 passes (9 Dec 2026): the current state below. |
| `results/clientrow_local` | Client id in the node row, before/after (now the owner). |
| `results/header_check/` | Mutation-test results and accepted survivors. |
| `results/ladder_local` | New best-price search, AVX2 and GCC 16.2, both engines on the ES replay (15 Dec 2026): `README.md`. |
| `results/timing_attacks_local` | Two security reviews (thinking like a trader) and the timing-attack program with its results (15 Dec 2026). |
| `docs/gateway.md` | What a future gateway must enforce. Request checking belongs there, not in the engine. |
| `docs/decisions.md` | Design decisions, one line each, with the reason. |
| `docs/next-steps.md` | The plan. |
| `docs/references.md`, `reports/`, `research_notes/` | Papers and projects; threading/queue and failover research. |

## Build and run (this machine)

**Every release build is `-O3` since 16 Dec 2026, GCC ones with link-time optimisation (`-flto=4`, Aeron's library included, which is also built with `-march=native`; Clang builds without).** Results recorded before then are `-O2` without LTO, so they do not compare directly with later ones. A benchmark binary's `.compiler` file records the compiler and `-O3 -flto`, and the scripts refuse a binary built with other flags.

Compilers (`toolchain.mk` names them; `scripts/toolchain.sh` reads it for the scripts): **GCC 16.2**
(`~/opt/gcc-16.2`, not on PATH) builds the benchmarks, the checks and `aeron_e2e`; **Clang 22** (with
GCC 16.2's libstdc++, no libc++) builds the fuzz, coverage and mutation tests (Mull 22) and `make
check-clang`. Every binary comes entirely from one compiler: GCC output is under `build/`, Clang's under
`build/clang*`, `build/test_header-<compilers>` and `build/mutate_header-<compilers>`, each with a compiler stamp, and Aeron's C library
lives in `build/aeron-<gcc version>-<hash>`, and `aeron_e2e` in `build/e2e-<same tag>/` (`build/aeron_e2e` links to the last one built, so builds by two compilers sit side by side; `scripts/e2e_run.sh` and `latency_runset.sh` take `E2E_CXX=` to choose one and refuse a binary or driver made by other compilers; benchmark binaries have a `.compiler` file beside them). A missing compiler stops the build (no fallback). Override:
`make CXX_BENCH=g++-16`, `GCC_HOME=...`, `CLANGXX=...`; scripts take `GXX=...`. `make quick` is GCC only.

```
taskset -c 4-11,16-23 make quick               # while editing: normal build, one seed of each main check, under a minute
taskset -c 4-11,16-23 make lob_bench check     # build/lob_bench and the checks (rt and classic engines, node operations, price ladder: must print ALL OK)
taskset -c 4-11,16-23 make aeron               # once
taskset -c 4-11,16-23 make e2e                 # build/aeron_e2e (Aeron's C library built by the same compiler)
taskset -c 2 build/lob_bench 500 amend=0.2 seed=0 csv=out.csv   # after tuna isolate; see ~/.claude/CLAUDE.md
```

Sanitizer build of a check: `~/opt/gcc-16.2/bin/g++-16.2 -O1 -g -march=native -std=c++26 -Iinclude -Wall -Wextra
-fsanitize=address,undefined -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS bench/rt_engine_check.cpp`.
Machine: ThinkPad P14s Gen 6 (Zen 5, AVX-512). Benchmark core 2; two-process tests on 1-3 and
13-15; driver on a compact core. Isolation, perf and timing rules are in `~/.claude/CLAUDE.md`.

## Real market data (10 Dec 2026)

CME E-mini S&P 500 futures (ES: $50 × index, tick 0.25 = $12.50; not the Micro, MES), front month by volume (`ES.v.0`), 24 Nov (typical) and 5 Nov (busy) 2026, Databento MBO:
- 92% of messages are adds, cancels and price-changing modifies; aggressors are 3%. Resting orders: 86-92% are 1 lot, max 1000 (u16 totals never an issue). 11-17 orders per level near the best price.
- Orders swept per aggressor: 1 for 60-67%, mean 1.9-2.2, but a tail: 16+ orders 108-282/hour, 64+ 5-19/hour, max 85, clustered (up to 385 in one minute). Matt's goal is predictable latency, so this tail is rt16's case; the median favours classic.
- Coinbase BTC-USD (one minute, Tardis free day): similar short sweeps; sizes in 1e-8 BTC do not fit u16 totals (95% wide) and prices span 813k ticks.
- Latency run set (`results/latency_local`): rt16 7-15% slower per message; Aeron p99 at 10M/s mixed 2.2 vs 8.1 us (rt16 better), large mix +39% (classic better).

## Current state

**16 Dec 2026, perf box, the numbers to quote** (`results/dell_local`, report in `latency/report/index.html`; -O3 with
LTO, look-ahead fix in, memory locked in the Aeron runs; rt16 against classic):
- **ES replay**: p50 31 against 29 ns, p99 66 against 61 ns; sweeps of 32-63 orders 177 against 252 ns (mean); flat
  out 49-51M/s against 56-58M/s, so classic is still about 12% ahead per message.
- **Aeron, 10M/s single, mixed sizes**: p99 1.04 against 5.27 us, worst message 6.5 against 20.2 us
  over five passes (the median pass's worst: 5.6 against 19.1), p50 level.
  **Large sizes in bursts**: classic 6-11% ahead at p99.
- **Pauses**: none above 150 us in the 360-run Aeron stall test (-O2, memory not locked) or the 180 final Aeron runs, but
  **up to 0.6 ms elsewhere**: the paced ES replay (7 of 18 runs for each engine, 17 of 18 with no book) and 4 of 360 runs of
  the in-process load test. They came from the kernel's background huge-page collapsing (`khugepaged`), not the engines. With
  huge pages set to `madvise` on the box (17 Dec 2026, kept across reboots) the same 54 replay runs had none above 19 us, against 31 of
  54 above 150 us before (`results/dell_local/pauses_madvise`). The load test was not rerun. The maxima in the 16 Dec report are from before the change.
  Since 22 Dec 2026 the box boots with `transparent_hugepage=never hugepages=16384`, and the engines take all their tables from that reserve (worst message in 54 replays 8.4 us).
  **Rarer, not proved gone**: 2 of 182 runs of `instrument_bench` later that day paused for 0.4 ms (cause not shown).
- **The "same source moves 20% between builds" puzzle below is mostly explained**: one test in `process()`'s look-ahead
  became a mispredicted jump in some builds (`docs/decisions.md`, 16 Dec). Fixed in both engines.

Laptop results, before that fix:

**15 Dec 2026, GCC 16.2, ES replay in process** (`results/gcc162_local`): rt16 22.8 ns per message,
classic 18.6. Sweeps of 64+ orders: 337 against 538 ns. The new best-price search took rt16 from 27.9
to 22.7 (`results/ladder_local`). GCC 16.2 makes classic 8% faster than Ubuntu's GCC 16 snapshot did
and leaves rt16 level; unexplained. AVX2 costs nothing measurable.

**16 Dec 2026, rt32 and a warning about small gaps** (`results/rt32_local`, in process): the engine is templated on
the width of its totals; rt16 stays primary. On ES `rt32` is 6-9% slower per message than `rt16`; with 95% of orders
above 65,535 lots its matches take half the time (99 against 187 ns) and an eighth of the memory, though `classic` still
has the best throughput there. **The same engine source moved by 20% between builds of the benchmark** (rt16 on ES:
22.9 and 18.5 ns), because GCC compiles it differently depending on what else is in the program. So treat a gap of about
10% between engines as unsettled, including rt16 against classic per message on ES; the large sweeps are well clear of it.

**15 Dec 2026, through Aeron**, 500 books, 20% amends, 5 passes, everything on GCC 16.2
(`results/gcc162_local`; medians, rt16 against classic):
- **p50**: rt16 behind by about 20% at 10M/s single (was 1.4-1.5x on 9 Dec), 4-10% in bursts, level
  at 1M/s single.
- **p99, mixed sizes**: rt16 well ahead: 2.1 against 8.0 us at 10M/s single, 6.7 against 11.8 us at
  10M/s in bursts of 100 (every pass), 0.72 against 1.06 us at 1M/s single
  (4 of 5 passes). About level at bursts of 1000.
- **p99, large sizes**: classic ahead: 1.44 against 1.12 us at 10M/s single, about 10% in bursts at
  10M/s. Level at 1M/s single.
- **Stalls**: 9 of the 60 runs at 10M/s (5 rt16, 4 classic) stalled for 0.2-0.5 ms, against none on
  9 Dec, and bursts of 1000 at 1M/s stalled in 11 of 20 against 3. Both engines, and
  Aeron built by either GCC. Do not
  trust the maximum, p99.9 or p99.99 at 10M/s from 15 Dec, or anything above p50 in those 1M/s bursts.
  **After a reboot on 16 Dec: 1 stalled run of 240 at 10M/s, against 21 of 264** for the same programs the
  night before (`results/stalls_after_reboot_local`). So the machine's state, not the engine; running out of
  memory is the suspect, not proved. Further work on this, and fine-tuning, waits for the perf box.

Older results that still stand:
- **Matches sweeping 8+ orders**: 487 ns against 1988 (6 Dec). Wide orders (above 65,535 lots):
  matches about 1.8× faster than classic, no cost when absent (`results/wide_local`).
- **Memory**: about 55% of classic's.
- Known gaps: the workload is one-sided (resting sells, IOC buys) with an assumed size mix; the
  checks cover two-sided flow but nothing times it. The in-process harness calls `process()` per
  timed message, so cancels there get no look-ahead (equal for both engines).

## Vocabulary (agreed with Matt, use these words)

- **Node**: one 64-byte block holding a run of orders at one price level. Not a "word".
- **Slot**: an order's position inside a node (1st, 2nd, ...).
- **Row**: an array with one entry per order. The id row (`{ticket, owner}`) sits outside the node.
- **Tag**: a small fixed number an order gets when it joins a node, stored in the tag row. The
  location is (node, tag), so orders shuffle down without their ticket's entry changing.
- **Running totals**: a row holding the cumulative size up to and including each order.
- **Tail cache**: the tail node's state copied into the level entry so an add need not read the node.
- **Ticket**: an index into the ticket table; `loc_[ticket]` holds the order's (node, tag) and the ticket's generation.
- **Generation**: how many times a ticket has been handed out (from 1). The handle is `generation << 32 | ticket`, so a stale handle never matches a reused ticket. A ticket is retired after `2^generation_bits - 1` uses.
- **Owner**: the client's own account/trader id (u32), kept in the row and reported in fills. The engine never sees client order ids; "order id" means the handle.
- **Classic**: the baseline, `classic/engine.hpp`.

## Rules learned the hard way

- Every engine must match the reference (`OK`) and pass `make check` (four programs) before any timing is believed.
  After changing a test, plant a bug in a scratch copy and confirm it is caught.
- Compare against `classicblk`, never a stripped-down baseline: the old bench classic made `rt16`
  look 50% slower because it skipped the contract.
- Interleave variants, at least 3 passes (5 for Aeron), vary `seed=`, report min/median/max;
  trust only differences that hold in every pass.
- A write to a cold line is cheap (the CPU queues it); a read stalls. Count stalled reads, and find
  them with IBS (`ibs_op//`, precise IPs; filter out `SwPf` prefetch ops) before changing layout.
- Branch-free rewrites of the merge trigger (−18–23% at 10M single) and a match-path prefetch were
  measured and rejected (`archive/results/brfree_local`, `matchpf_local`). The type-dispatch
  mispredicts are at the floor for random input and classic pays them too.
- After adding a prefetch, check the disassembly: `_mm_prefetch` works, `__builtin_prefetch`
  compiled to nothing.
- On AMD, RDTSC ticks in about 10 ns steps: use per-type means, not medians, for short operations.
- Results from one CPU did not carry over to another (archive run 12). Check rankings on a second
  machine before calling them properties of the design.
- Code is written by a Sonnet coding agent to a brief and reviewed before commit; it compiles and
  runs on CPUs 4-11,16-23 only, never times anything.
- Say plainly when something is untested or a guess.

## How Matt likes answers

Concise and punchy (TL;DR). He is a C++ / low-latency engineer with about 20 years in trading
systems, so engineering detail is welcome, but explain new encodings with a small worked example
before naming them. When he says "diagram time", draw it.
