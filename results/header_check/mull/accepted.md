# Accepted Mull survivors

One line each, with the reason. Line numbers are include/lob/rt16_engine.hpp as of 9 Dec 2026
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
request.hpp, which mull.yml does not include. The hint ring survivors left with the ring.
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
