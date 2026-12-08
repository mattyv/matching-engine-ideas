# Accepted Mull survivors

One line each, with the reason. Line numbers are include/lob/rt16_engine.hpp as of 8 Dec 2026
(after ticket generations and the owner row); a later header edit shifts them. Mull builds
RelWithDebInfo with ASan+UBSan (scripts/mutate_header.sh), so NDEBUG is on and asserts are off,
but an out-of-bounds read kills the mutant. Run: 94%, 12 survivors, all below.

The huge-page rounding survivors (old lines 59, 74 x2) left with the memory resource for
request.hpp, which mull.yml does not include. The hint ring survivors left with the ring.
best_level()'s `<` to `<=` (old 908) is now killed by ASan. The generation change briefly added 9
survivors (look-ahead ticket clamp, memory_bytes() arithmetic); directed tests now kill them.

- 245 (`<` to `<=` in amend()'s wide-node in-place reduce): differs only when
  `new_qty == current_qty`, which the `if` just above already returns on. Unreachable.
- 270: the same equal-qty-returns-earlier shape in amend()'s ordinary in-place reduce.
- 335 (`<` to `<=` in process()'s level_ahead price clamp): differs only for a cancel whose unused
  price is exactly `levels_per_book`; the look-ahead then reads the next book's level 0 (or, on
  the last book, one entry past `levels_`, which sits in a huge-page pmr allocation ASan does not
  bound). The value only picks a prefetch address. Out-of-range junk prices are now fuzzed and
  kill the `>=` mutant.
- 362 (`!=` to `==` choosing node 0 for an empty level in node_ahead): changes only the prefetch
  address; `_mm_prefetch` never faults.
- 367 x2 (`*` to `/` in node_ahead's id-row address): prefetch address only.
- 375 (`+` to `-` in the table look-ahead loop bound): `i - lookahead_table` wraps, so the loop
  never runs and every request goes through the node-only look-ahead loop. Speed, not results.
- 770 (`<=` to `<` in rest_order()'s tail-fit gate, `qty <= max_node_total`): differs only at
  qty == 65535, but a tail node always holds at least one lot, so the total check that follows
  refuses the fit either way.
- 880 (`>` to `>=` in cancel_located()'s branch-free `is_tail`, the `count > 1` term): the cache
  is written here only on a node about to be dropped either way (`count == 1`, handled by the
  `if` right after); drop_node() refreshes it before anything reads it.
- 900, 904 (`!=` to `==` guarding the merge-trigger prefetches of `node.next`/`node.prev`):
  prefetch-only guards; `_mm_prefetch` of `nil`'s node slot never faults.
- 1038 (`<` to `<=` in a wide node's partial fill, `remaining < wq ? remaining : wq`): equal
  operands of a min.
