# Accepted Mull survivors

One line each, with the reason. Line numbers are rt16_engine.hpp as committed
at 99e92ea; a later header edit shifts them. Mull runs a RelWithDebInfo
build, so NDEBUG is on and asserts are off during mutation -- checked against
the code, not assumed.

- 59 (`+` for `-` in the huge-page rounding of the allocation size): over- or
  under-rounds by less than one page; `do_is_equal`'s pool is never resized
  after construction, so the leak or extra munmap range is not observable.
- 74 x2 (`-`/`+` in the matching munmap rounding): same rounding, deallocate
  side. Changes the exact byte range freed, not any behaviour the tests can
  see.
- 263 (`<` to `<=` in amend()'s wide-node in-place reduce): only differs when
  `new_qty == current_qty`, which the `if` immediately above already returns
  on. Unreachable.
- 288: the same equal-qty-returns-earlier shape in amend()'s ordinary
  in-place reduce.
- 603 (`++` to `--` on `hint_cursor_` in `tick_hint_ring()`): the ring cursor
  only selects which prefetch fires when; reversing its direction changes
  prefetch *timing*, not any functional result the tests observe.
- 607 x2 (`<` to `>=`/`<=` guarding `node_idx < node_capacity` before the
  ring's node prefetch): guards a prefetch of a possibly-stale location
  against reading past the node pool. `_mm_prefetch` never faults, so a wrong
  guard only changes which address is prefetched, not correctness.
- 785 (`>` to `>=` in cancel_located()'s branch-free `is_tail` calculation,
  the `count > 1` term): the cache is written here only on a node that is
  about to be dropped either way (`count == 1`, handled by the `if` right
  after); the dropped node's cache entry is refreshed again by `drop_node()`
  before anything reads it.
- 805, 809 (`!=` to `==` guarding the merge-trigger prefetches of
  `node.next`/`node.prev`): prefetch-only guards; `_mm_prefetch` of `nil`'s
  node slot never faults.
- 908 (`<` to `<=` in `best_level()`'s word loop): lets the loop read one
  `occ_` word past the current book -- the next book's first word, except on
  the last book, where `base + words_per_book_` is an out-of-bounds read of
  `occ_` (real UB, worth flagging even though not observed to change output
  under the allocator layouts tested). Either way the bogus level index it
  can produce falls outside `levels_per_book`, so both `add_impl()`'s and
  `match()`'s own limit-ladder guards discard it before it is used.
- 944 (`<` to `<=` in a wide node's partial fill, `remaining < wq ? remaining
  : wq`): equal operands of a min; `remaining == wq` takes the same `taken`
  value either way.

Added after the hint_cancel change (line numbers in the header as of 4 Dec
2026, where the 99e92ea lines above sit 8 higher from 603 on):

- 327 x2 (`+`/`-` in hint_cancel()'s slot index): moves which tick fires the
  node prefetch; timing only.
- 685 (`<=` to `<` in rest_order()'s tail-fit gate, `qty <= max_node_total`):
  only differs at qty == 65535, but a tail node always holds at least one
  lot, so the total check that follows refuses the fit either way.
