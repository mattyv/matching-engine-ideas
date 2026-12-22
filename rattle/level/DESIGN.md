# Layer 2: one price level (design, 20 Dec 2026; to be revised as the proofs teach)

## Model
Everything is a plain list or number so that contracts never see a `Node` or `Vec`.
- **View of a node** (`specs.NodeView`): `next prev level free_tags count` and the two rows `totals tags`. A ghost field of
  the pool mirrors `Vec<Node>` as `List NodeView`; the pool's accessors say `get i` returns `views[i]`.
  The id rows mirror as `List (List (ticket, owner))` (16 entries per node, by tag).
- **A level's list** `orders_of_level`: the concatenation, over the level's chain of nodes from head to tail, of
  `[(ticket, owner, size)]` per order, oldest first, where for the order in slot s of node n: size = `size_at totals s`,
  tag = `tag_at tags s`, `(ticket, owner) = rows[n][tag]`. This is the one list every operation is stated against.
- **Pools**: node free list (`free_head`, `free_count`, `fresh`) like the ticket table: a chain of free nodes linked
  through `next`, nodes below `fresh` used or free, nodes at or above `fresh` never used.

## `LevelSound level_entry chain` (the witness `chain : List node_index` is existential, as the ticket table's)
1. `chain = []` iff `head = tail = NIL` (then `total = 0`); else `head = chain[0]`, `tail = last chain`.
2. Links: `prev(chain[0]) = NIL`, `next(last) = NIL`, `next(chain[i]) = chain[i+1]`, `prev(chain[i+1]) = chain[i]`.
3. Every node of the chain: `NodeSound`, `level = this level`, in the pool (`< fresh`), no index twice in `chain`.
4. `total = sum of all sizes` of the level's list, and it is below 2^32.
5. Tail cache (only if chain not empty): `cache >> 16 = last_total(tail)` and `cache & 0xFFFF = free_tags(tail)`.
6. Locations: for every order (ticket, owner, size) in node n, tag t: `location(ticket) = n << 4 | t` and the ticket is live
   (from the ticket table's contracts: `LiveTicket`).
Written over `(chain, views, rows, entry)` only, so that a merge (layer 3) can say `orders_of_level` unchanged with a
different chain.

**Whole pool (layer 4 needs it, layer 2 states it):** `PoolSound`: chains of different levels are disjoint, and disjoint
from the free chain. Each level operation requires `PoolSound`, ensures it, and says every node outside this level's chain
and the allocated or freed node is bit-for-bit as before, and every other level entry is untouched.

## Functions (free functions over the fields they need; same operations, same order as `engine.rt`)
| function | from | effect on the list |
|---|---|---|
| `rest_order_in_tail` / `rest_order_new_node` (the two placement halves of `rest_order`, after the ticket and room checks) | rest_order | append `(ticket, owner, qty)`; `total += qty`; cache follows; new node taken from the free list or `fresh`; occupancy bit set (the call, not proved here) |
| `drop_node(node)` | drop_node | the node leaves the chain, goes on the free list; the list loses that node's orders (the caller has emptied the node: requires `count = 0` of orders, or `drop_node` after a whole-node match, stated as list loses the first node's orders) |
| `cancel_located(node, tag)` without the merge trigger | cancel_located | remove exactly the order at (node, tag); if the node had one order, `drop_node`; `total -= size`; cache follows |
| `reduce_in_place(node, tag, diff)` (the amend shrink) | amend | shrink one order; its place and everything else is as before; cache follows |
| `match_whole_node` / `match_part_node` (front node of a match: whole fills, then the part fill) | match_orders | drop the first node's orders / drop the first k orders and shrink the next; `total` and cache follow; fills reported are exactly the dropped orders and the shrunk one's part |
All preserve `LevelSound` (for the whole-node case also: head moves to `next`).
Merging is left to layer 3: `LevelSound` quantifies over `chain` and states nothing of how orders are grouped.

## Also in this step
`Node::empty` contract (`NodeView` all zero; not `NodeSound`: a free node). `sound_after_drop` (k orders) in
`node/proofs/Sound.antt`.

## Code changes expected in engine.rt (list kept in `level/CHANGES.md`)
`NodePool`, `RowPool`, `LevelEntry`, `RowEntry`, `IdRow` move into the `level` crate unchanged; `drop_node`,
`cancel_located`, `rest_order`'s placement, `match_orders`' front-node code become `#[inline]` free functions taking
`nodes, rows, level_entry, free list, tickets` instead of `&mut self`, because the struct invariant does not hold between
their writes. Same reads and writes in the same order. `total_lots` and `occ` (layer 4) are written by the caller, not by
these functions, or passed in explicitly where the order of writes matters.

## Open questions I will test first
1. Whether a ghost `view` field on `Node` (mirror of the fields) is enough to state pool contracts over `List NodeView`.
2. Whether `Vec<Node>` accessors can carry a ghost list (as FlashRadixTree's `Blocks` does).

## Additions agreed with the coordinator (20 Dec)
1. `PoolSound`: every node on the free list has `count = 0` (drop_node sets it); `merge_waiting_node` relies on it because the
   pending ring may hold a node since dropped, or dropped and reused by another level, and `count != 0` is its only test.
2. Tickets: distinct across a level's list and across levels. The location map holds both ways: each order's ticket points at
   its (node, tag), and each live, located ticket names a node in use and a tag in use there. Stated for the whole pool; each
   operation carries it. (`cancel` needs the second direction.)
3. `total < 2^32`: source is at most MAX_LIVE (2^20) orders, distinct tickets, at most 4,095 lots each. Layer 2 only
   `requires` it on the append (`total + qty < 2^32`); layer 4 proves it from the ticket count. Noted for layer 4.
4. Match: each reported fill is stated in full (ticket, owner, size filled, leaves), in order; each wholly filled order's
   ticket is released exactly once, and no other.
5. `rest_order` with `reuse`: the append contract must cover a ticket just released or recycled but not yet located
   (its location is stale or a free link until `set_location`). So the append does not require the ticket's old location.
6. Rows at free tags (and lanes past `count`) are unspecified; nothing later may rely on them.

## Status at the end of the first session (20 Dec; superseded by CHANGES.md items 5-12 and the statements pass)
- Open questions answered: specs and contracts can take `List Node` (the code's `Node` record, `Rattle.node.types`), and a
  free function over `&mut Vec<Node>` states its effect on `nodes.old`/`nodes.new` with `set` (the pool is written by `set`).
  So no ghost field and no change to running code is needed for the model.
- `LevelShape` (clauses 1 to 5 of the invariant above, without the location map and ticket distinctness) is in
  `specs/Lib.antt`; `reduce_in_place` is proved (shape kept; four planted bugs refused).
- Not started: rest_order (two placements), drop_node, cancel_located, the two match cases; the location map (clause 6),
  ticket distinctness, `PoolSound` (free list, free nodes have count 0), and the fills and releases statements (item 4).
