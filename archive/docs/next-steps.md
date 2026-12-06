# Next steps

## Development programme (agreed 2 Dec 2026)

Matt's direction: develop `rt16`, `bm256` and `rt8t` further, as research and development rather
than a search for a quick winner. Classic with the cancel prefetch is the baseline every stage is
compared against, in the same build.

Each stage states what it is testing, the change, the gate it has to pass, and when to drop it.

| Stage | Question | Change | Gate | Drop it if |
|---|---|---|---|---|
| 0. Measure the right thing | Does classic's sweep tail hurt under load? | Load test: fixed arrival rate with bursts, time from arrival to completion, p99, p99.9 and max. Order-ID lookup in the timed path. Modifies at about 5%. Heavier size tail. Executions at 1 to 4%. | Numbers repeat within 5% between passes. | Never; everything else is judged with it. |
| 1. Add path | Can a node add be a pure write without costing throughput? | Branch-free tail cache on `rt16` (`rt16tb`, written, untested) and `bm256`. | Add mean within 1 ns of classic at 500 books, throughput no worse than without the cache. | The cache still costs more than 5% throughput. |
| 2. Any order size | Can they take 32-bit quantities? | An oversize path: an order too big for a node's row gets a node to itself with a wide quantity. Time that path. | Correct on a power-law size mix; no slowdown on ordinary orders. | Oversize orders are common enough to dominate. |
| 3. Modifies | Do they support real order handling? | Quantity-down in place (keeps priority). Anything else as remove and re-append under the same ID. | Matches the reference model with modifies in the mix. | Not optional. |
| 4. Churn (run 8: merging tried and rejected, see below) | Can fill stay high all day? | Three candidates, compared for fill in `bench/fill_sim.cpp` (25% today; 68% merging at half; 65% gapped zones; 82% slot reuse): merge sparse neighbours and re-point the moved orders' ID-map entries; gapped zones, where the handle is the arrival number and merges need no table (see `docs/design.md`); or reuse freed slots and keep arrival order in a stamp. Build each small and compare speed and tail. | Orders per node holds at `churn=50`; cold lead over classic no smaller than at default churn; no message slower than a sweep. | Both cost the tail what they save in footprint. |
| 5. Hot path | How close to classic on one book? | Cut instructions and branch misses at node boundaries, guided by the Google Benchmark counters. | Within 20% of classic on a hot book. | Open-ended; stop when a week adds nothing. |
| 6. Portability | Does it run without AVX-512? | AVX2 versions of the row operations. | Correct, and within 15% of the AVX-512 version. | Never required for research; required to ship. |

**After run 14.** The clock explanation is confirmed. Next, in order:

1. **Cut instructions in `rt16` and `bm256`** (stage 5). This is now the one change that would make
   them win at any clock speed. Start with a per-message instruction and branch-miss breakdown by
   message type (Google Benchmark front end or `perf record`), then the merge and table paths.
2. **More realistic arrivals**, several passes and seeds for the load test.
3. **Modifies** (stage 3).

**After run 13.** The load test exists and shows the tail advantage is real on the AMD machine.
Next, in order:

1. **Run the load test on the slow-clock Intel machine.** Throughput flipped there; the tail may not.
2. **Cut instructions in `rt16` and `bm256`** (from run 12).
3. **More realistic arrivals** (random gaps, bursts of varying size) and more than one pass and seed.
4. **Modifies** (stage 3).

**After run 12.** On a 2.0 GHz Intel Xeon classic wins or ties on throughput. Next, in order:

1. **Cut instructions in `rt16` and `bm256`** (stage 5, now first). Start from the Intel counters:
   26 to 30 billion instructions against classic's 13, and `rt16td`'s 168 million branch misses.
2. **Confirm the clock explanation** on a fast-clock Intel part with AVX-512 (Sapphire Rapids or
   later, or an 11th-generation Core), or by capping the Threadripper's frequency.
3. **Stage 0 load test**: the match tail is the advantage that survived the move to Intel.

**After run 10.** The cancel gap was the merge work; with the table, node designs lead classic by
21 to 24% unmerged and about 10% with deferred merging (mixed sizes). Next, in order:

1. **Stage 0 load test.** Everything so far is back-to-back throughput and serialised latency.
2. **Decide how much churn is real**, since merging is now purely memory against about 3 ns.
3. **Cheaper merges**: the merged designs lose their lead on the large mix. Look at what a merge
   costs there (orders moved per merge, table entries rewritten).
4. **Modifies and the ID lookup for price changes** (stage 3).

**After run 9.** Matt's point that every engine needs an ID table changed the comparison: with the
table and the cancel prefetch, classic and the merged node designs tie on throughput (see
`docs/findings.md`). Next, in order:

1. **Fill the gaps in run 9**: `bm256i+pfc` and `rt16i+pfc` (left out of the script), the tail cache
   with deferred merging, and two or three passes so the tie can be ranked.
2. **Close the cancel gap** (classic 17 ns, merged nodes 24, p99 120 against 200 to 240). Candidates:
   keep the table slot with the order so a merge does not look it up; merge only into a neighbour
   already known to have room; prefetch the table entry and the node in two stages for the node
   designs as `+pf` does.
3. **Stage 0 load test.** A tie on throughput with a much shorter match tail is exactly the case
   where latency under load decides it.
4. Slot reuse in place and gapped zones matter less now that the table is assumed; keep them as
   options, not next.

**After run 8.** Merging with an ID table holds fill but loses on speed, because every cancel
reads the table first. What is left for stage 4, in order:

1. **Reuse freed slots in place** (no order ever moves, so no table). `bench/fill_sim.cpp` puts it
   at 82% full. Physical queue order is lost, so matching needs a stamp per order.
2. **A realistic table.** Size it to live orders (about 20 MB at 500 books, not 68) and retest
   `classicm` and the `q` variants. If the table is cheap at that size, merging is back in play.
3. **Gapped zones** (`docs/design.md`): arrival-number handles, so nodes can merge with no table.
4. **Remember failed merge attempts** if merging survives step 2.

Order matters: stage 0 first, because the reason to prefer these designs is the tail and the tail
has not been measured under load. Stages 1 to 3 are small. Stage 4 is the real research.

`rt8t` is carried mainly as the source of the one-line layout and the branch-free tail cache. If
stage 4's slot reuse works, it applies to `rt8t` most naturally.

Working method: develop on a rented AVX-512 box in blocks of a few hours, since the Mac can
neither link nor run this code. Every stage gets a row in `docs/findings.md` whether it works or
not.

## 1. Bare-metal run with hardware counters - done (run 6, 1 Dec 2026)

Results are in `docs/findings.md` under Run 6 and in `results/run6/`. To repeat it:

```
scripts/prep_bare_metal.sh out/machine          # as root on the server; prints CORE=N
scripts/run_bare_metal.sh out N                 # build, correctness pass, two passes + counters
scripts/run_bare_metal_exp.sh out/exp N         # the rt8 and prefetch variants
```

What renting taught us (Cherry Servers):

- Two orders for the last unit in stock of a plan never deployed (one sat 87 minutes, then
  "failed deployment"). A plan with several units in the region came up in 10 minutes.
- The API refuses an order unless the balance covers some hours at the plan's rate. $10 was
  accepted for $0.92/h and refused for $1.96/h; $15 was refused for $1.96/h; $22 was accepted.
  So the minimum is between 7.6 and 11.2 hours of cover. Not documented.
- Billed in whole hours: 92 minutes at $1.9609/h cost $3.92. Nothing is charged while an order
  is still provisioning.
- Vultr Bare Metal (EPYC 4245P at about $0.41/h) was the cheaper alternative found on the day.
  Not tried.
- AMD has no `LLC-load-misses`; `scripts/run_perf.sh` now picks AMD event names by vendor.
- Throttle the RAID resync that runs on a fresh box (`/proc/sys/dev/raid/speed_limit_max`).

Not done on that box, worth doing on the next one: `isolcpus` on the benchmark core, a second
busy core sharing the L3, an Intel machine, and 1 GB pages.

## 2. Simulated cache test (can be done anywhere)

Instrument the benchmark to record every cache line each operation touches and feed that through
a small cache model with realistic sizes (say 48 KB L1, 2 MB L2, 30 MB L3). Reports lines touched
and modelled misses per add, cancel and match. Noise-free and repeatable. It is a model, not the
CPU. Run 6 has now answered the question it was meant to answer, so this is only worth building
as a way to try layouts without renting a machine. Valgrind's cachegrind cannot
be used because it does not support AVX-512.

## 3. AVX2 fallback for running totals

So the design runs on machines without AVX-512. The compare, subtract and tag search have AVX2
forms; the "close the gap" step needs a shuffle table in place of `VPCOMPRESSB`/`VPCOMPRESSW`.
Measure what it costs.

## 3a. What the benchmark needs next (after run 7 and the research in `docs/references.md`)

1. **A load test.** Fixed arrival rate with bursts, timing arrival to completion, reporting p99,
   p99.9 and max. Venues are judged on variability, and so far every message is timed alone or
   flat out.
2. **An order-ID lookup in the timed path**, for every design, and prefetch tested with it.
3. **Modifies** at about 5% of messages: quantity-down in place, anything else as remove and
   re-append under the same ID. Iceberg refresh is the same re-append.
4. **Thousands of books with heavily skewed activity**, not 500. One core runs a whole exchange.
5. **A heavier size tail** (power law near exponent 1), with the oversize path timed.
6. **Executions at 1 to 4%** of messages rather than 5%.
7. **Churn to a real steady state.** Run 7 tried one level (five times the default).

`bench/lob_gbench.cpp` is the place for throughput and counters from now on. The latency pass,
the bins and the correctness check stay in `lob_bench.cpp`.

## 4. Ideas worth a variant

Runs 6 and 7 changed the order. Run 7 moved slot reuse or node packing to the top: without it
the node designs lose about half their cold lead at five times the churn. Roughly by expected
value:

0. **Done in run 7 at one level; see above.** Original note: churn every book to a steady state first. Node fill falls with churn: `rt16` holds 8.9
   live orders per node at 500 books but 3.8 on the single book, where its hot bytes per order
   equal `classic16`'s. The cold-book lead measured in run 6 may be partly an artefact of books
   that were barely churned. Add a churn option, report live orders per node, and rerun.
1. **Pack the nodes.** `rt16` holds 3.8 live orders per 16-slot node once a book is fully churned
   (8.9 at 500 books as measured), and `rt8` 2.1 of 8 (3.4 at 500 books). The
   sweep says the winner is whoever's hot lines fit in the L3, and `rt16` falls out of it at about
   300 books. Merging neighbouring sparse nodes could halve its hot footprint or better. It moves
   orders between nodes, so the handle needs an indirection (or the ID map is rewritten on a
   merge). Measure what that indirection costs against what the packing saves.
2. **Cut branch misses at node boundaries.** Classic wins a hot book with 33 instructions and
   0.13 branch misses per message against 53 and 0.36 for `rt8`. The misses are "start a new node"
   on add and "free this node" on cancel. No fix is known yet.
3. **Take the branch out of `rt16t`'s tail-cache update**, as was done for `rt8t` (worth about
   2 ns per message there).
4. **Prefetch against a real feed.** `+pfc` gave 25 to 30% cold, but the benchmark knows every
   future handle. In a real engine the handle comes from an ID lookup, which is its own cold read.
   Test with the lookup in the path. Also sweep the distance; only 8 messages ahead was tried.
5. **Batch by book.** Messages for different books are independent, so a small batch can be
   grouped by book before it is executed, turning scattered misses into runs on warm lines.
   Trades latency for throughput. Not built.
6. **Orders stored contiguously per level**, in arrival order, with tombstones and no links, so a
   match walks sequential memory. Not built.
7. **Home node inside the level line.**
8. **Digits instead of tallies** for the bitmap family.

Done in run 6: prefetch from the inbound queue (`+pfc`, `+pf`), the one-line node (`rt8`),
tombstones (`rt8`), and a 16-byte classic order (`classic16`).

## 5. A better workload

The public Flash One harness (see `docs/references.md`) has a drifting mid-price, power-law
depth, and a mix of cancels, IOC orders and modifies, plus 34 edge-case tests and a book audit.
Engines plug in as a shared library behind a C interface. Running classic and `rt16t` through it
gives an outside yardstick. After run 6 the entrants should be classic, `classic16`, `rt16` and
`rt8t`, each with and without `+pfc`. Modifies matter: they are what breaks "order ID as address".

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
