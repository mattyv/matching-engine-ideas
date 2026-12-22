# Layer 4 totality obligations

The Layer 4 statement covers returning calls throughout the engine crate.
Ticket and occupancy already request totality and have checked proofs.

## Node and level callees

The measures below are for loop back edges. Every listed function also needs
a proof that it cannot panic under its existing preconditions. The leaf
functions have no loops.

| Crate | Function | Termination measure or calls to discharge |
|---|---|---|
| node | `Node::empty` | Loop-free |
| node | `Node::last_total` | Loop-free |
| node | `Node::slot_qty` | Loop-free |
| node | `Node::find_tag_slot` | Loop-free |
| node | `Node::reduce_totals_slot` | Loop-free |
| node | `Node::remove_tag_slot` | Loop-free, calls `shift_down_one_u8` |
| node | `Node::remove_totals_slot` | Loop-free, calls `shift_down_one_u16` |
| node | `Node::count_at_or_below` | Loop-free |
| node | `Node::drop_first_k_slots` | Loop-free, calls `slide_down_u16` |
| node | `shift_down_one_u8` | Loop-free |
| node | `shift_down_one_u16` | Loop-free |
| node | `slide_down_u16` | Loop-free |
| level | `pack_location` | Loop-free |
| level | `pack_tail_cache` | Loop-free |
| level | `reduce_in_place` | Loop-free, calls `Node::reduce_totals_slot` and `pack_tail_cache` |
| level | `drop_node` | Loop-free, may call `Node::last_total` and `pack_tail_cache` |
| level | `cancel_located_core` | Loop-free, calls `Node::find_tag_slot`, `Node::slot_qty`, `Node::remove_totals_slot`, `Node::remove_tag_slot`, `pack_tail_cache` and possibly `drop_node` |
| level | `alloc_node` | Loop-free |
| level | `rest_in_tail` | Loop-free, calls `pack_tail_cache` and `pack_location` |
| level | `rest_in_new_node` | Loop-free, calls `alloc_node`, `pack_tail_cache`, `pack_location` and occupancy |
| level | `match_whole_node` | `count - slot`, then `drop_node`. Each iteration calls the concrete sink and the ticket release operation |
| level | `match_part_node` | `whole_slots - slot`. It calls `Node::count_at_or_below`, `Node::drop_first_k_slots`, `pack_tail_cache`, the concrete sink and ticket release |
| level | `fold_into_previous` | `count_moving - slot`. Each iteration calls `pack_location` and updates a ticket location |
| level | `fold_into_next` | `slot` in the reverse slide, then `count_moving - slot` while filling the prefix. Calls `Node::last_total`, `pack_location` and updates ticket locations |
| level | `merge_node` | Loop-free, calls `Node::last_total`, the chosen fold and `drop_node`. The next-target branch can also call `pack_tail_cache` |

## Engine

| Functions | Measures |
|---|---|
| `NodePool::new`, `RowPool::new` | `count - at` |
| `Engine::new` | `level_count - at`, then `MERGE_DELAY - slot` |
| `process` | `block_size - at` in each of its three passes. Bound look-ahead arithmetic separately |
| `match_orders` | `remaining`. A whole node consumes its positive total, a partial node sets remaining to zero, and a missing or out-of-range best level exits |
| `verify` | `book_count - book`, `LEVELS - ladder`, `NODE_CAPACITY - steps` in a live-chain walk and `count - slot` inside each node. The free-chain walk uses `NODE_CAPACITY - free_length`. Both capped walks return before taking another back edge if the cap is exceeded. The last loop uses `issued - ticket` |

Discharge the loop-free engine calls and prefetch helpers as well, including
bounds and checked arithmetic. A total generic call requires totality and
panic guarantees of the concrete `FillSink::fill` and `Sink::done` methods.
The example recorder supplies the returning log guarantees through `Vec::push`.
Its allocations and those in the pool constructors need separate treatment in
a totality theorem.

## 21 Dec: engine #![total] removed for now
Layer 4 is proved return-only first, like level: with #![total] every call into the return-only level and node
crates left an unprovable -ends/-allowed goal. Order for the termination pass: node, then level (incl. merge),
then put `#![total]` back on the engine crate and prove its loops using the measures above.
