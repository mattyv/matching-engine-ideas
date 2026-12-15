# Accepted Mull survivors

One line each, with the reason. Line numbers are include/lob/rt16/engine.hpp as of 9 Dec 2026
(after the exact-fill fix to the ticket refusal rule); a later header edit shifts them. Renumbered by content on 9 Dec 2026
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

## 15 Dec, stage 6 (counters checked in the fuzz test): 13 survivors of 303, 96%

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
- `ticket_table.hpp` 248 `ticket < fresh_tickets_` to `<=`: reads the first never-issued entry,
  which is never free-and-retired. `++` to `--` there: with one ticket the loop ends either way; the
  directed test now uses two tickets, which kills it (not yet re-run at the time of writing).
