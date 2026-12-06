# Accepted Mull survivors

One line each, with the reason. Line numbers are include/lob/rt16_engine.hpp as of 6 Dec 2026
(after process() and the client-id row); a later header edit shifts them. Mull builds
RelWithDebInfo with ASan+UBSan (scripts/mutate_header.sh), so NDEBUG is on and asserts are off,
but an out-of-bounds read kills the mutant. Run: 94%, 12 survivors, all below.

The huge-page rounding survivors (old lines 59, 74 x2) left with the memory resource for
request.hpp, which mull.yml does not include. The hint ring survivors left with the ring.
best_level()'s `<` to `<=` (old 908) is now killed by ASan.

- 221 (`<` to `<=` in amend()'s wide-node in-place reduce): differs only when
  `new_qty == current_qty`, which the `if` just above already returns on. Unreachable.
- 246: the same equal-qty-returns-earlier shape in amend()'s ordinary in-place reduce.
- 309 (`<` to `<=` in process()'s level_ahead price clamp): differs only for a cancel whose unused
  price is exactly `levels_per_book`; the look-ahead then reads the next book's level 0 (or, on
  the last book, one entry past `levels_`, which sits in a huge-page pmr allocation ASan does not
  bound). The value only picks a prefetch address. Out-of-range junk prices are now fuzzed and
  kill the `>=` mutant.
- 334 (`!=` to `==` choosing node 0 for an empty level in node_ahead): changes only the prefetch
  address; `_mm_prefetch` never faults.
- 339 x2 (`*` to `/` in node_ahead's id-row address): prefetch address only.
- 348 (`+` to `-` in the table look-ahead loop bound): `i - lookahead_table` wraps, so the loop
  never runs and every request goes through the node-only look-ahead loop. Speed, not results.
- 720 (`<=` to `<` in rest_order()'s tail-fit gate, `qty <= max_node_total`): differs only at
  qty == 65535, but a tail node always holds at least one lot, so the total check that follows
  refuses the fit either way.
- 836 (`>` to `>=` in cancel_located()'s branch-free `is_tail`, the `count > 1` term): the cache
  is written here only on a node about to be dropped either way (`count == 1`, handled by the
  `if` right after); drop_node() refreshes it before anything reads it.
- 856, 860 (`!=` to `==` guarding the merge-trigger prefetches of `node.next`/`node.prev`):
  prefetch-only guards; `_mm_prefetch` of `nil`'s node slot never faults.
- 998 (`<` to `<=` in a wide node's partial fill, `remaining < wq ? remaining : wq`): equal
  operands of a min.
