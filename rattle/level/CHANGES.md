# Changes the level proofs need in engine.rt (not applied; the repo is untouched)

Applied so far in the trial copy only, for `reduce_in_place`.

1. **New crate `level`** holds `LevelEntry` (same fields, `#[derive(Copy, Clone)] #[repr(C)]`) and `pack_tail_cache`
   (same body; it gained `ensures { result ≡ specs.packed last_total free_tags }`, contract only). In the engine these two
   would be imported from the crate.
2. **`amend`, the in-place shrink**, `self.levels[i].total -= diff; self.total_lots -= diff; node.reduce_totals_slot(slot, diff);
   <tail cache update>` becomes `reduce_in_place(nodes, &mut self.levels[i], node_index, slot, diff); self.total_lots -= diff;`.
   Reason: the level entry and the node pool are two of the fields the struct's invariant covers; between the writes the level
   does not hold. Same reads and writes, with ONE reordering: the store to `total_lots` (a field outside the level) moves from
   before the node write to after the call. It touches a different field, so no result changes; the generated code may
   differ in scheduling only. Check hashes and timing as for the other changes.
   `reduce_in_place` takes `&mut Vec<Node>`: `NodePool.nodes` must be reachable (make the field `pub` or pass the pool and
   let the function call `get_mut`; the second changes the signature, not the operations).
3. **Contract-only additions** in `node`: `Node::empty` (all fields 0, rows zero), a fifth `ensures` on `reduce_totals_slot`
   (each total after the change in closed form), two spec modules (`Totals`, `Sound`) moved from `node/proofs` to
   `node/specs` so that the level crate can use them. No executable line changed.
4. The function requires `node_index < NIL` (NIL = u32::MAX). Layer 4 must supply it (nodes are below `fresh` <= 2^27).

## Statements pass (20 Dec, evening): all layer-2 functions written, `reduce_in_place` proved

Every change below is to the SHAPE of the code (what a function takes, where a helper sits), never to the operations or their order,
except the two marked ORDER.

5. **`FreeNodes { head, count, fresh }`** replaces the engine's three fields `free_head`, `free_count`, `fresh` (same types, same
   uses). Reason: `alloc_node` and `drop_node` change all three together; one record is one `&mut`.
6. **`FillSink`**: a trait with the engine's `fill(...)` and a ghost list `fills`. The engine's `Sink` needs `fill` declared there
   or as a supertrait. Contract only (ghost), no executable line.
7. **`total_lots` passed as `&mut u64`** to `reduce_in_place`, `rest_in_tail`, `rest_in_new_node`, `cancel_located_core`, the match
   functions, so its update stays inside the function at the same place. (Replaces item 2's ORDER remark: the store is back
   where the engine has it.)
8. **Left to the caller** (not inside the extracted functions): `occ.set` and `occ.clear` (the occupancy bitmap, layer 1's
   `price_bitmap` proves them), `pending_cursor`, and the merge trigger. Each moves from "in the middle of the function" to
   "right after the call", with the same operands. ORDER: the occupancy store now follows the node and pool writes of the same
   function; they touch different arrays.
9. **`rows` and `tickets` are shared references** where the function only reads them (`&Vec<IdRow>`, `&TicketTable`); the
   engine's field accesses become the arguments. `levels` is `&mut Vec<LevelEntry>` plus a `level_index`, in place of one entry
   (so the function can say every other entry is unchanged).
10. **`pack_location` and `pack_tail_cache` are `pub`** with contracts (`result ≡ specs.location_of ..`, `result ≡ specs.packed ..`).
    Bodies unchanged. `pack_location` is proved (`proofs/Location.antt`).
11. **New requires for layer 4 to supply**: `in_pool` (`level_index < length levels`), `named` (`node_index < NIL`), the
    pool's `length nodes <= 2^27` (so `node * 16 + tag` fits a location), and `diff <= total_lots` in `reduce_in_place`.
12. **Contract bundle**: `WholeAs nodes rows tickets free levels exempt chains free_chain` (pool frame, every level's shape, the
    location map both ways with one exempt ticket, tickets distinct). `exempt` is `no_ticket` except in an amend's re-add.

Status: `reduce_in_place` is proved against its full contract. `rest.rt`, `cancel.rt`, `matching.rt` (`rest_in_tail`,
`alloc_node`, `rest_in_new_node`, `drop_node`, `cancel_located_core`, `match_whole_node`, `match_part_node`) have their
contracts and bodies written and scope/type-checked, and are listed in `unproved = [...]` in `level/BUILD.bazel`. That list is
TEMPORARY: each proof agent deletes its module from it when its proofs land; the final build has no `unproved`.

## Contract review fixes (20 Dec, night) -- contracts only, no running code changed

13. `PoolFrame` gains a last component: every node below `fresh` is on the free chain or in the chain of the level its `level`
    field names (that level is below `length levels`). No orphan nodes. `WholeAs` gains a fifth component `length rows ≡ length nodes`.
    `TotalsOnly` (proofs) gains "every node's `level` is unchanged".
14. `alloc_node` requires a witness (`listed`: a free chain, `count ≡ its length`, `fresh ≤ length nodes`, a `FreeChainOf`) and
    `length nodes ≤ 2^27`. `rest_in_new_node` requires `level_index < length levels` (a chain of `[]` does not imply it; for `rest_in_tail`
    it follows from the non-empty chain, so it is not required there). Both rest functions require `total_lots + qty < 2^64`.
    `cancel_located_core` requires the cancelled lots <= `total_lots`; the two match functions require the traded lots <= `total_lots`.
    (The traded lots <= the level's total is derivable from the shape and is not required.)
15. `cancel_located_core` also promises `NotPlaced` of the removed ticket in the new pool, and `free.new` exactly (the record
    of `drop_node` if it returns true, `free.old` if false). `match_whole_node` promises `freed` (the same record). Comment example fixed.
16. Non-vacuity, proved in `proofs/Inhabited.antt`: `empty_whole` (any number of blank levels, no nodes, no tickets) and `small_whole`
    (two levels, level 0 with two nodes, level 1 with one, three tickets, literal values). A mistake in either breaks the build (checked).
17. `proofs/Shared.antt`: statements as types, proved where marked (see its header). Not proved: `FreeChainPush`, `FreeChainPop`,
    `LocatedPlaced`, `DistinctPlaced`, `LocatedRemoved`, `DistinctRemoved`. Left to another agent: the `trade_front` lemmas.
18. `reduce_in_place` is re-proved against the changed invariant (it needed only the new `level` clause in `TotalsOnly`).

19. **Shared lemmas (`proofs/Shared.antt`) fixed and all proved.** No holes; `unproved = ["rest","cancel","matching"]` in BUILD is still the only exception and each proof agent removes its own entry.
    - `SameOrders` (count, totals, tags, row) and `SameSlots` (count, tags) replace "the node is equal" for the nodes a change did not aim at. The order lemmas (`OrdersSameOnRows`, `OrdersGrown`, `OrdersRemoved`, `OrdersWithout`) use `SameOrders`; the location lemmas use `SameSlots`. Callers derive them once from node equality (`same_orders_of_equal`, `same_slots_of_equal`), so a changed `next`, `prev` or `level` of a neighbour no longer blocks them.
    - `LocatedPlaced` / `DistinctPlaced` (rest): need `tag < 16` (from the free-tag choice), `ticket < length tab.entries` (from the table's `Sound`: `fresh <= max = length entries`, plus `ticket < fresh` from `Outside`), `location_of node tag < 2^31` (from `node < 2^27`), `NotPlaced nodes rows ticket` (the rest contract's `unplaced`), and the old `Located` with the new ticket as the exempt one. Result: `Located` with `no_ticket` exempt.
    - `LocatedRemoved` / `DistinctRemoved` (cancel): also need `tab.fresh <= 2^31 - 1` (table `Sound`), so `no_ticket` is not a live ticket. Result also says the removed ticket is now `NotPlaced`.
    - `LocatedMatched` / `DistinctMatched` (match): the first `k` orders of a node leave and their tickets are released in order (`released_all`), `k <= count`, with `count' + k = count`; `k = count` gives count 0. Need `tab.fresh <= length entries`, `fresh <= 2^31 - 1`, `free_head < 2^31` (table `Sound`). A released ticket's entry keeps the free bit (`released_all_hit`) and every other ticket's entry is untouched (`released_all_other`).
    - `located_reindex` / `distinct_reindex`: one lemma each for "the new orders are some of the old ones moved to other slots"; both cancel and match go through them.
    - `FreeChainPush`, `FreeChainPop` proved (`free_chain_members` is the common step: members only need equal count and next).
    - New: `PoolFrameAppended` (alloc_node then append to a chain, `rest_in_new_node`), `PoolFrameDropped` (a node leaves a chain for the front of the free chain, `drop_node`; needs `member node (before ++ after) = false`, which is `Distinct` of the chain), `AllShapedSet` (a level's chain is replaced; the touched nodes are in no other level's chain). All proved.
