# How the engine will be proved: bottom up

The way FlashRadixTree's Rattle port was proved (`../../FlashRadixTree/rattle/NOTES.md`): in layers, each using only the
contracts of the layers below, never their insides, and each finished (no holes, no axioms) before the next relies on
it. Memory safety and shape come before behaviour, as they did there.

| Layer | What | Says | State (20 Dec 2026) |
|---|---|---|---|
| 1 | `ticket/`, `node/`, `engine/src/occupancy.rt` | each alone: a table of live handles, a node as a list of (tag, size), a set of occupied levels | `ticket` and `node` proved, and the engine is built from them; `occupancy` under way. Not proved: that the two loops in `ticket` end |
| 2 | One level: its chain of nodes, tail cache and id rows | a level is one list of orders, oldest first; add at the tail, remove by (node, tag), drop a node | not started |
| 3 | Merging | leaves every level's list as it was, and every moved order's location right | not started |
| 4 | The whole engine's shape | levels, pools, tickets and bitmap agree; every function is memory safe, cannot overflow and keeps this | not started |
| 5 | Behaviour | `add`, `cancel`, `amend` do what `book`'s `step` does, and choose only tickets `Allowed` permits | not started; needs the specification agreed |
| 6 | `process()` | the same as the requests one at a time; prefetch changes nothing | not started |

`book`'s theorems (priority, conservation, never crossed and the rest) then hold for the engine by layer 5.

Known gap to bridge in layer 5: `book` keeps one list across all price levels, oldest first; the engine keeps a list per
level and no arrival numbers. So the proof needs ghost arrival numbers, or the statement that the levels' lists are the
book's list filtered by level.

Each layer is tested by planting bugs: the build must refuse them because the statement is false, not only because a
name in the proof changed.

## Lessons carried over from FlashRadixTree

- **Helpers that run mid-update must not take `&mut self`.** The struct's invariant is asked for at every such call, and
  between two writes it does not hold. There, helpers became free functions over the fields they need, with the same
  operations in the same order. Expect this for `drop_node`, `merge_node`, `merge_waiting_node`, `rest_order` and
  `cancel_located`. Such a change must leave the checks, the hashes and the timing as they were.
- **A shape proof alone misses real bugs.** A word linked in the wrong place passed layer 5 there; only the behaviour
  contract caught it. The like here: a merge that keeps the chain sound but swaps two orders.
- **A planted bug is often refused only because names in the proof changed.** To see the statement itself fail, adapt the
  other answers to the bug and leave only the goal under test (`tools/mutations/replay_order.py` there).
- **Bounded by existing facts, not by new checks**: ghost claims (`prove!`) state what holds between two writes, at no run
  time cost.
