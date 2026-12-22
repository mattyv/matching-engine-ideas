# Engine proof plan

The way FlashRadixTree's Rattle port was proved (`../../FlashRadixTree/rattle/NOTES.md`): in layers, each using only the
contracts of the layers below, never their insides, and each finished (no holes, no axioms) before the next relies on
it. Memory safety and shape come before behaviour, as they did there.

| Layer | What | Says | State (21 Dec 2026) |
|---|---|---|---|
| 1 | `ticket/`, `node/`, `occupancy/` | a table of live handles, a node as a list of (tag, size), and a set of occupied levels with the first occupied level cached | **proved**. Ticket and occupancy include totality |
| 2 | A price level in `level/` | the node chain and id rows represent one oldest-first queue. Rest appends, cancel removes the located order, shrink keeps its place, and matching takes from the front. The tail cache, totals, ticket locations and node free list stay consistent | **proved for returning calls** |
| 3 | Merging in `level/` | folding into either neighbour preserves the orders and their order in every queue, corrects moved ticket locations, and returns the emptied node to the free list. The merge counters record the chosen fold | **proved for returning calls** |
| 4 | The engine in `engine/` | the levels, node and ticket pools, occupancy bitmap and lot totals agree. Merge ring entries are empty markers or valid pool indices. The checker discharges memory and arithmetic safety obligations under the contracts. The request methods preserve that shape and describe their changes, fills and results in engine terms | **proved for returning calls**. `//engine:with_proofs` checks all five crates |
| 5 | Behaviour | `add`, `cancel` and `amend` refine `book`'s `step` and choose only tickets `Allowed` permits | deferred. The refinement needs to relate the engine's per-level queues to the book's single arrival-ordered list |
| 6 | `process()` | block processing is equivalent to individual calls, and prefetch has no observable effect | deferred. Layer 4 already proves ordered request effects and fill and completion logs. Exact replay still needs an equality choice for tag assignment and unused storage |

`book`'s theorems (priority, conservation, never crossed and the rest) then hold for the engine by layer 5.

For layer 5, ghost arrival numbers or filtering the book's list by level can relate the two representations. The
refinement also needs the gateway and node-capacity assumptions described in the README.

Whole-engine termination and non-panicking behavior are deferred. Total engine code needs total callees, so the
remaining work starts with node operations, then level and merge helpers, and finally the engine and its concrete
sinks. [Totality obligations](TOTALITY_TODO.md)

The remaining block equivalence work depends on whether replay compares public outcomes and abstract queues or
requires exact internal fields. [Replay proof obligations](LAYER6_TODO.md)

Each layer is tested by planting bugs: the build must refuse them because the statement is false, not only because a
name in the proof changed.

## Lessons carried over from FlashRadixTree

- **Helpers that run mid-update must not take `&mut self`.** The struct's invariant is asked for at every such call, and
  between two writes it does not hold. There, helpers became free functions over the fields they need, with the same
  operations in the same order. The level and engine update helpers use that approach.
- **A shape proof alone misses real bugs.** A word linked in the wrong place passed layer 5 there; only the behaviour
  contract caught it. The like here: a merge that keeps the chain sound but swaps two orders.
- **A planted bug is often refused only because names in the proof changed.** To see the statement itself fail, adapt the
  other answers to the bug and leave only the goal under test (`tools/mutations/replay_order.py` there).
- **Bounded by existing facts, not by new checks**: ghost claims (`prove!`) state what holds between two writes, at no run
  time cost.
