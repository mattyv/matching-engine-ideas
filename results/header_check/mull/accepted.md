# Accepted Mull survivors

One line each, with the reason. **The line numbers in this top half are from 9 Dec 2026 and no longer
point at the right lines** (the headers were split and edited since); find each survivor by the code
quoted in its entry. Only the 15 Dec sections below carry current numbers, and a later edit shifts
those too. Renumbered by content on 9 Dec 2026
after the merge trigger was cut to half only (no entry pointed at the removed quarter and eighth
trigger code; the 1167 and 1171 guards are the half trigger's prefetches, now under a single
`node.count == merge_trigger_half` test). Mull has not been re-run on this version. Mull
builds RelWithDebInfo with ASan+UBSan (scripts/mutate_header.sh), so NDEBUG is on and asserts are
off, but an out-of-bounds read kills the mutant. The 8 Dec run was 94% with 12 survivors; the
latest run (9 Dec 2026, after the fixes below) is 95%, 10 survivors of 227, all listed here. The first 9 Dec run
(93%, 15 survivors) also showed four survivors that are not accepted but fixed by tests: the
instrument clamp in process() (two mutants, old line 407), the refusal rule's `>=` (old 761, a
real bug: an exact fill was refused) and the tail cache after a partial fill (old 1202).

The huge-page rounding survivors (old lines 59, 74 x2) left with the memory resource for
common/request.hpp, which mull.yml does not include. The hint ring survivors left with the ring.
best_level()'s `<` to `<=` (old 908) is now killed by ASan. The generation change briefly added 9
survivors (look-ahead ticket clamp, memory_bytes() arithmetic); directed tests now kill them.

- 393 (`<` to `<=` in amend()'s in-place reduce, `new_qty < current_qty`): differs only when
  `new_qty == current_qty`, which the `if` just above already returns on. Unreachable. Old 245
  (the wide-node reduce) and old 270 (the ordinary reduce) are now this one line, because amend()
  was folded so that both kinds share one test.
- 520 (old 362; `!=` to `==` choosing node 0 for an empty level in node_ahead): changes only the prefetch
  address; `_mm_prefetch` never faults.
- 527 x2 (old 367; `*` to `/` in node_ahead's id-row address): prefetch address only.
- 537 (old 375; `+` to `-` in the table look-ahead loop bound): `i - lookahead_table` wraps, so the loop
  never runs and every request goes through the node-only look-ahead loop. Speed, not results.
- 1048 (old 770; `<=` to `<` in rest_order()'s tail-fit gate, `qty <= max_node_total`): differs only at
  qty == 65535, but a tail node always holds at least one lot, so the total check that follows
  refuses the fit either way.
- 1147 (old 880; `>` to `>=` in cancel_located()'s branch-free `is_tail`, the `count > 1` term): the cache
  is written here only on a node about to be dropped either way (`count == 1`, handled by the
  `if` right after); drop_node() refreshes it before anything reads it.
- 1167, 1171 (old 900, 904; `!=` to `==` guarding the merge-trigger prefetches of `node.next`/`node.prev`):
  prefetch-only guards; `_mm_prefetch` of `nil`'s node slot never faults.
- 1296 (old 1038; `<` to `<=` in a wide node's partial fill, `remaining < wq ? remaining : wq`): equal
  operands of a min.
- Killed on 9 Dec 2026 by new tests, no longer accepted: 405 (`<` to `<=` in the price clamp;
  a cancel priced one above the top level on the last book read one entry past the level table).

## 15 Dec 2026 run (after the AVX2 fallback, the header split and the coverage work)

Run on the split headers (rt16/engine.hpp, rt16/node.hpp, rt16/stats.hpp, common/ticket_table.hpp,
common/price_ladder.hpp via mull.yml), normal build (AVX-512 node operations): **73%, 81 survivors of 303**,
against 95% and 10 of 227 on 9 Dec. Line numbers below are rt16/engine.hpp as of this run.

All 10 of the 9 Dec survivors are still the only survivors outside counter code: they sit at 421
(old 393), 570 (old 520), 577 x2 (old 527), 587 (old 537), 1042 (old 1048), 1172 (old 1147), 1198
and 1202 (old 1167, 1171) and 1380 (old 1296), and each keeps the reason given above. Nothing in
rt16/node.hpp (either version of the node operations) survived.

The other 71 survivors are new, and every one is inside code that runs only when `collect_stats`
is true: the `++stats_.x` / `++counts.x` increments (`++` to `--`), the counters' own
classification (`position_of`, the block-size bucket in process(), the `nodes_read`,
`levels_visited` and `orders_traded` tallies in match(), the refusal reason chosen in merge_node(),
the `add_new_node_*` cause chain in rest_order()). They appear now, not before, because step 3's
coverage gate made me turn the counters on in the directed test configs (so those lines run at all);
mull only mutates lines the tests execute. Nothing asserts a counter value except
`MergeRefusedWhenOnlyNeighbourIsWide`, and the fuzz test checks only that the counters leave engine
behaviour unchanged. So these are accepted as one class: **counter values are not checked by any
automatic test**; `lob_bench stats=1` prints them for a human. Killing them would take a test per
counter group with exact expected counts. That is the open item if counter correctness starts to
matter.

Forced AVX2 (`LOB_EXTRA_FLAGS=-DLOB_RT16_FORCE_AVX2 MULL_OUT=results/header_check/mull_avx2
scripts/mutate_header.sh`, same day): **73%, 81 survivors of 306**, the same 81 survivors in
rt16/engine.hpp as the normal build (10 old, 71 counter-only). The three extra mutants are in
rt16/node.hpp's AVX2 operations; none survived there. Both builds killed every mutant in the node
operations. Report: results/header_check/mull_avx2/mull_runner.txt (the SQLite file is left out).

## 15 Dec, stage 6 (counters checked in the fuzz test): 13 survivors of 366, 96%

(An earlier version of this heading said 303, the mutant count of the run before stage 6. The
stage 6 runner output, saved as mull_normal_after_s6b/mull_runner.txt, says 13 of 366.)

Before: 73% (81 survivors). The counters are now checked by the random tests
(`bench/rt16_stats_check.hpp`, run at the end of every sequence) and by exact
directed tests (`Stats*`, `Census*` in `tests/rt16_engine_fuzz.cpp`). Every survivor left is one
of these kinds, none of them a behaviour a caller can see:

- Prefetch hints only (the result is the same whatever address is loaded): `rt16/engine.hpp`
  `tail != nil ? tail : 0U` (582), the two `*` in the tail-node address (589), the look-ahead loop
  bound `req_index + lookahead_table < block_size` (599), `node.next != nil` and
  `node.prev != nil` before a prefetch (1210, 1214).
- Equivalent mutants (no input tells the two apart): `new_qty < current_qty` (431; equal quantity
  is handled as "unchanged" earlier); `count > 1` in the tail-cache mask (1184; with one order the
  node is freed and the cache is refilled, and an empty level's cache is never read);
  `remaining < order_qty ? remaining : order_qty` (1392; equal values); `level_index < best_[book]`
  (223; setting the same level again); `layer < layers` in `occupancy::clear` (234; the extra
  round only clears bit 0 of word 0 when the book is already empty).
- `ticket_table.hpp` 248 `ticket < fresh_tickets_` to `<=` (in `retired()`): the result is the same,
  because the extra entry it reads is never a free-and-retired one. But when every ticket has been
  issued that extra entry is one past the end of the table, an out-of-bounds read that ASan does
  not report here (the table lives in memory ASan does not track). So this survivor is harmless to
  the result, not to memory safety; it is in `retired()` only, which is for reports.
- `ticket_table.hpp` 248 `++` to `--` (the loop counter in `retired()`): with only ticket 0
  examined the loop ends either way, so the engine is unaffected, but `census().tickets_retired`
  would be wrong for a table with two or more tickets issued and no test notices. A two-ticket
  directed test was written to kill it; the 15 Dec run below confirms it is killed (it no longer survives).

## 15 Dec 2026: contracts in the mutation build

The fuzz test (and so the mutation build) now runs with the contracts on: `RelWithDebInfo` defines
`NDEBUG`, which made every contract compile to nothing until `CMakeLists.txt` added `-UNDEBUG` to
the test target. Earlier mutation runs therefore ran with asserts and contracts off, as the 9 Dec
paragraph above says. The mutants of `contract_*` helpers in the engines are new in the next run.

## 15 Dec 2026 run: contracts on, one mutation run (normal build, AVX-512)

`make mutate`, 35 minutes (the build of the one test file is most of it): **93%, 28 survivors of 405**
(the Mull runner took 7m36s). Before: 13 of 366. Line numbers are for rt16/engine.hpp,
common/price_ladder.hpp and common/ticket_table.hpp as of this run.

Still accepted (13 mutants, reasons in the sections above, one new): rt16/engine.hpp 541
(`new_qty < current_qty`), 716 (`tail != nil ? tail : 0U`, prefetch address), 723 x2 (`*`,
prefetch address), 733 (look-ahead loop bound), 1335 (`count > 1`), 1361 and 1365
(`node.next`/`node.prev != nil`, prefetch guards), 1543 (`remaining < order_qty ? ...`);
common/price_ladder.hpp 238 (`level_index < best_[book]`) and 249 (`layer < layers`);
common/ticket_table.hpp 292 (`retired()`, the `<` to `<=` on `fresh_tickets_`, see the 248 entry
above: the extra entry is never a free-and-retired one). The `++` to `--` survivor of `retired()`
is gone (killed by the two-ticket test). New: ticket_table.hpp 222 (`is_free()`, contracts only,
the same `<` to `<=` bound): the entry one past the issued tickets has no free bit, so the answer
is the same, and it is a read past the table only when every ticket has been issued.

New, and what was done:

- **Fixed (5 mutants)**: the amend precondition helper `contract_amend_fits` (rt16/engine.hpp
  1782 `==` to `!=` and `<=` to `>`, 1788 `==` to `!=`, 1789 `<=` to `<` and `-` to `+`). The
  random tests never break the precondition, so nothing noticed the check being weaker. New
  `RT16EngineContractDeathTest` tests: an amend that moves into a level it would overflow and an
  amend that grows past 32 bits in place (both must die with "precondition: contract_amend_fits",
  not with the later invariant in rest_order(), which would catch the same overflow), and two amends
  that fit exactly to 0xFFFFFFFF (must be accepted). Checked by planting each of the five mutants in
  a scratch copy and running the same three scenarios: all five fail the tests (a Mull re-run was not
  done, so the Mull count above still lists them).
- **Equivalent**: 1782 `<=` to `<` (same price, equal quantity: the check falls through to the
  total test, which also passes), 1818 `<` to `<=` (`tally.emptied < remembered`: a min of equal
  operands).
- **Contract helpers that only change the answer when the engine has a bug (2)**: 1810
  (`best buy < best sell` to `<=`: a book with equal best prices is crossed, which the engine
  cannot reach) and 1821 (`++index` to `--index`: checks only the first emptied order; needs a
  sweep that leaves a later filled order's ticket live). The planted-bug runs (p1 to p5) are what
  exercise these checks; a test of the check itself would need a deliberately broken engine.
- **Compile-time only (5)**: common/price_ladder.hpp 207 to 211, `make_shape()`. The layer table is
  computed by the compiler (`static constexpr shape = make_shape()`), so the mutated copy of the
  function in the object file is never called. A wrong shape would show at once in every test, but
  as a different compile-time constant, not through the mutant. The same reason the coverage gate
  accepts these lines.

- **The 28th survivor, rt16/engine.hpp 1539** (`++orders_traded` to `--` in match()'s wide-node branch),
  was missing from the list above (13 + 5 + 2 + 2 + 5 = 27). The only check then was
  `orders_traded >= matches` (`bench/rt16_stats_check.hpp`), which a random input kills or not by
  luck, so the score was not reproducible. The fuzz test now counts every fill callback in
  `Observed` and the check requires `stats.orders_traded` to equal it exactly. Killing the mutant is
  checked by planting it in a scratch copy (see the 15 Dec review run), not by a Mull re-run.
