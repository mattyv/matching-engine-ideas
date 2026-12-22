# Layer 6 exact replay

**Exact-replay precision, decide before proving `process()` replays individual calls.**
The third Layer 4 review identified the cases below.

## Fold tag sequence (finding 1)

With one instrument, one price, two nodes, 17 tickets, two generation bits,
merge delay 1 and look-aheads 2 and 1, rest 17 one-lot buys. Cancel tickets 0
through 7 in order, then amend ticket 16 to its current price and size. The due
head holds tickets 8–15 and folds into the tail, where ticket 16 occupies tag 0.
F3 assigns the moved tickets tags 1–8 in order. The current fold relation also
allows tags 2–9 if the rows, ticket locations, free mask and cache agree. Both
states have FIFO order 8–16, one freed node, and the same counters and completion.
Ticket 8's packed location differs (17 or 18), and the next tail placement
selects tag 9 or tag 1, respectively.

For field-exact replay, require the tag for moving slot `j` to be the least
set bit of the old target mask after clearing its `j` lowest set bits. State
this in both fold helpers and carry it through `merge_node` and `MergeEffect`
using the surviving tags preserved by `cancel.rt`. If replay compares abstract
orders and public results, specify that consistent renaming of moved tags is
permitted.

## Exact single-cell writes and blank initial storage (finding 3)

- `NodePool::new(1)` admits a zero-count node with `next = 7`, visible via
  `get(0)`, although F3 initializes it to zero. The engine constructor
  likewise admits an unused row with a nonzero owner or an empty level with
  cache 7.
- After resting two buys in a fresh node, the second rest can write the correct
  tag 1 and also write owner 99 at unused tag 15 in the same row. Its whole-row
  frame allows both writes. On a previous-target fold the frame can also allow
  a stray write to a free cell in the next neighbour's row, even though the
  runtime only changes that neighbour's bypass link.

For field-exact replay, expose replicated blank nodes, rows and levels at
construction, including `wide = 0` in `Node::empty`. Specify a single-cell row
update for rest and allow fold row writes only at the newly assigned target
tags. An initialized level cache is zero. The last drop can leave the cache
stale. If unused storage is abstract, specify which fields replay compares.
