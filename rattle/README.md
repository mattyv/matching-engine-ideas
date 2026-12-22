# A formal specification of the order book, in Rattle/AnTT

A specification of an exchange order book (add, cancel, amend, with matching inside), and machine-checked proofs that
it trades fairly. The Rattle port of C++ `rt16` has checked proofs of its data structures, merging, and engine invariants
for returning calls. Tests compare the implementations. The refinement from the engine to this specification is layer 5.

## What to read to trust it

Only `book/specs/` (about 1,100 lines). The proofs in `book/lemmas/` (about 3,100 lines) are checked by the compiler.

| File | What |
|---|---|
| `Types.antt` | orders, requests, fills, results, the config (read the comment on `default_config`: its caps are this spec's own) |
| `Matching.antt` | `best` (the order that is traded with), `trade` (a fuel-bounded loop) |
| `Step.antt` | `step config state request ticket`: what each request does; the ticket is the one open thing |
| `Rules.antt` | `Valid` (the gateway's duty), `Allowed` (what the ticket table may offer), `Reachable`, `run` |
| `Terms.antt` | the words the claims use, including `PlainTrades` and `Place` (plain fields, `<`, `≤`, no use of `best`) |
| `Claims.antt` | the theorems, as statements |
| `Examples.antt` | worked examples checked by computation (`refl`) |
| `Refuted.antt` | nineteen bugs written out as wrong outcomes on small legal books, each with a proof that the named claim is false of it |

## What is proved (every statement in `Claims.antt`; the proof is the like-named value in `book/lemmas/`)

1 limit; 2 priority (plain fields: same instrument, opposite side, price within the limit, nobody better, nobody
equal and earlier), rests as asked (a Rest remainder rests exactly as asked, an Ioc remainder never rests), for adds
and re-adding amends; 3 finish; 4 conservation; 5 never crossed; 6 place kept and the exact edits (live cancel,
no-change amend, in-place shrink); 7 truthful fills; 8 handles (distinct, issued, new ones fresh, dead stay dead, over
one step and over a whole run; issued never forgets); 9 refusals change nothing (an amend of a live order at a legal
price is never refused); 10 room; 11 no overflow in the default config; 12 no interference between instruments;
13 early refusals (stated with `CanTrade` on plain fields); 14 refusal exactly (`RefusedExactly`: an add is rejected
if and only if its price is outside the book or it is a Rest order with no ticket; a live amend if and only if its price is
outside; a cancel and a stale amend never); 15 results exactly (`ResultsExact`: all five result fields for a refused
add, a stale or live cancel, a stale amend, a bad-price amend, a no-change or in-place amend); 16 `IssuedExact`; orders are sane (1 <= qty <= max_qty, price and instrument in range) and fills are at least 1 lot;
the fuel of `trade` suffices; legal runs stay reachable. No axioms, no `unproved`, no holes.

## What is not proved, and what is trusted

- **Specification refinement.** Layer 5 will connect the engine's request effects to `book/` and carry its fairness
  theorems to the Rattle engine. C++ equivalence is checked by tests.
- **The ticket table is open.** `Allowed` says what offers a table may make; every theorem holds for every allowed
  offer. **Before `generations` handles have been issued the refusal rule is exact**: an add is refused exactly when
  its price is outside the book, or it is a Rest order and no ticket is offered, and a `None` offer is allowed only
  when the table is full (`EarlyRefusal`). After that, the specification allows refusals on a bound (handles issued
  divided by `generations`), whether or not a ticket really retired. `Allowed` was checked against
  `include/lob/rt/engine.hpp` by reading.
- **Assumption for refinement:** it needs `node_capacity >= max_live`. The C++ default policy (2^20 nodes, 2^22
  tickets) does not meet it (a non-crossing add can be refused, and an amend can lose its order, for want of a node).
- **The gateway's duty** (`Valid`): quantity at least 1, instrument in range, resting and amend sizes at most
  `max_qty`, Ioc sizes below 2^32. The specification does not check these.
- The default caps (`2^20` live, `4095` lots) are this specification's choice, not the C++ defaults.
- Rattle's own trust base (the checker, its standard library) is trusted. `rattle/` here is built against the
  checkout at `../../rattle/rattle`.

## Build

```
cd rattle && taskset -c 4-11,16-23 bazel build --jobs=8 //book
```

Fast loop while editing: `bazel run //book:book.dev` (about a second, says "book passes its trial").

## The engine (layers 1–4 proved)

- `ticket/`, `node/`, `occupancy/` implement the ticket table, node row operations and price bitmap. `level/` proves
  queue edits, matching at one level and merging. `engine/` proves that the whole structure stays consistent and
  relates returning calls to fills, results and queue changes.
- Build `//engine:with_proofs` to check all five crates. The replay is a separate O3 whole-program build. Layer 4
  applies under its contracts, including the gateway and sink obligations. The remaining termination, refinement and
  exact block replay work is in the [proof plan](PROOF_PLAN.md).
- `engine_check/run.sh`: random streams against a plain model, in that build and in one with every check on, then
  fills, results and merge counts against the C++ on both ES days and two stress streams (the ticket table runs out; the node pool does not).
- `replay/run.sh`: the ES replay benchmark. Its header says which variants may be compared. Never time on the laptop.

**Decision (Matt, 20 Dec 2026): this project uses the patched Rattle compiler only.** Stock Rattle has no prefetch that
source code can call. `patches/prefetch.patch` (48 added lines in the compiler and core library, on Rattle 3237c1496) adds
`std::hint::prefetch`. The patched tree is
expected at `../rattle-prefetch` beside this repo: a checkout of Matt's fork (`github.com/mattyv/rattle`), branch `prefetch`, commit `7e11d23b9`.
On that commit the compiler's own proofs and tests (840), its reference tests and the core and std proofs all pass.
The patched compiler is part of the proof's trust base.

## Performance runs

The layer 4 replay matches the executable and allocated sections of the 20 Dec `f2` binary when linked with the
original host image. Its recorded perf-box medians are **14.65 ns/message on ES** and **34.64 ns/message on the
synthetic 500-book stream**. The run locked memory after building the engine. [Performance record](../results/rattle_local/README.md)

## Wrong outcomes refuted, and planted bugs

`book/specs/Refuted.antt` writes each bug below out by hand as a wrong outcome of one request on a small book that
legal requests lead to (`legit_requests` shows the books are reachable and the requests valid and allowed), and proves
that the named claim is false of it (`Claim ... → ⊥`). So an engine with that bug cannot satisfy the claim. The claim
that refutes each is named here (each is a `...Holds` statement in `Claims.antt`).

| Wrong outcome | Refuted by (in `Refuted.antt`) | Claim |
|---|---|---|
| Rest remainder dropped | `dropped_remainder_refuted` | `PriorityHolds` (`RestsExactly`) |
| remainder rests with the wrong owner | `wrong_owner_refuted` | `PriorityHolds` |
| remainder rests at the wrong price | `wrong_price_refuted` | `PriorityHolds` |
| a small Ioc remainder rests | `ioc_rests_refuted` | `PriorityHolds` |
| cancelled handle removed from `issued` | `cancel_forgets_refuted` | `IssuedGrowsHolds` |
| cancel removes the wrong order (same size) | `cancel_wrong_one_refuted` | `EditsExactHolds` |
| shrink goes last | `shrink_goes_last_refuted` | `EditsExactHolds` |
| grow keeps its place | `grow_keeps_place_refuted` | `PriorityHolds` |
| newest filled first | `newest_first_refuted` | `PriorityHolds` (`PlainTrades`) |
| worse price filled first | `worse_price_first_refuted` | `PriorityHolds` (`PlainTrades`) |
| a buy fills a buy | `buy_fills_buy_refuted` | `PriorityHolds` (`CanTrade`) |
| refused add that still traded | `refused_yet_traded_refuted` | `RefusalHolds` |
| live amend refused | `amend_refused_wrongly_refuted` | `AmendKeepsOrderHolds` |
| Ioc outside the book trades | `outside_trades_refuted` | `RefusedExactlyHolds` |
| marketable Ioc rejected once `generations` handles are issued | `marketable_ioc_rejected_refuted` | `RefusedExactlyHolds` |
| stale amend reports resting, filled, remaining | `stale_amend_reports_refuted` | `ResultsExactHolds` |
| bad-price amend reports `resting = None` | `bad_price_amend_loses_refuted` | `ResultsExactHolds` |
| in-place shrink reports another handle | `shrink_reports_other_refuted` | `ResultsExactHolds` |
| live cancel reports lots filled | `cancel_reports_filled_refuted` | `ResultsExactHolds` |

Separately, each of the following was planted in a scratch copy (never in these files) and the full build run. "Fails
at" is the first declaration the compiler refused; "serves" is the theorem it is part of the proof of. Only what was run
is listed. A bug in `better`, `eligible`, `winner`, `allows`, `fill_of` and `trade` is caught inside the proofs of the
claims. A bug in `step` or `after_trade` is first caught by `Cases.antt`, the lemma that reads `step` once so that every
theorem can use its branches (this is why `Refuted.antt` exists: it names the claim).

| Bug (planted in the shared helper) | Fails at | Serves |
|---|---|---|
| newest first (`winner` prefers the later order on ties) | `Best.best_is_found` | priority (`trade_trades`) |
| worse price first (`better` inverted) | `Plain.cheaper_of_better` | priority |
| `eligible` without the side test | `Plain.can_of_eligible` | priority |
| `allows` inverted | `Plain.can_of_eligible`, `Limit.limit_pair`, `Append.eligible_false_crossed` | priority, limit, never crossed |
| fills at the limit price (`trade`) | `Trade.trade_some` | priority and everything on `trade` |
| fill reports the wrong price (`fill_of`) | `Facts.trades_limit`, `Plain.plain_step`, `Truth.emptied_case` | limit, priority, truthful |
| Rest remainder dropped | `Cases.after_trade_rested` | rests as asked (via `Cases`) |
| Ioc remainder rests | `Cases.after_trade_rested` | rests as asked (via `Cases`) |
| a small Ioc remainder rests | `Cases.after_trade_rested` | rests as asked (via `Cases`) |
| remainder rests with the wrong owner | `Cases.after_trade_rested` | rests as asked (via `Cases`) |
| cancelled handle removed from `issued` | `Cases.readd_is` | issued grows (via `Cases`) |
| cancel removes the wrong order | `Cases.readd_is` | exact edits (via `Cases`) |
| shrink goes last | `Cases.step_is` | place kept, exact edits (via `Cases`) |

## Changes from the first draft

- A Rest add offered no ticket is always refused before it trades (the first draft refused only if a remainder would
  rest), so the specification and the C++ agree on the cautious refusal.
- `Allowed` is true for every ticket wherever `step` ignores it: cancel, amend, Ioc adds, adds outside the book.
  A Rest add offered `Some h` needs room or a trade; `None` needs a full table. `Allowed` is `⊤` for a cancel or
  amend whatever the ticket (`Some` included).
- `best` is written right-recursively (with `winner`) so that it can be proved about.
- The claims on priority, limit, place kept and rests as asked use plain fields and `PlainTrades`/`Place`, not
  `best`, `eligible`, `better` or `allows`; the matching code's own form `Trades` is only used inside proofs.

## Testing the specification against the C++ engine

`traces/` checks that this specification says the same as the real C++ `rt_engine`. `traces/run.sh` makes random
request streams from a seed, runs them through the engine (built with its contracts on) in 11 small configurations
(2 instruments, 8 levels, 2 to 8 live orders, 1, 2, 3 or 32 generation bits), and writes each stream as an AnTT module
under `traces/out/` (git-ignored). Per stream, bazel proves by `refl` that `step` gives exactly the engine's fills and
results at every request (`agrees`), and that every request is `Valid` and every ticket the engine handed out is
`Allowed` (`Legal`). The default run is 425 streams and about 15,000 requests; it fails if any named case (stale
handles of every kind, an amend of a dead handle at a price outside the book, price changes that trade, refusals for
want of a ticket, full tables, Ioc sizes above 4095, sweeps of 8 or more orders, ...) was never hit, and
`traces/out/coverage.txt` has the counts.

Rerun: `traces/run.sh [STREAMS_PER_CONFIG=25] [STREAMS_PER_FILE=10] [SEED_BASE=1000]` (`GXX=` overrides the compiler;
builds are pinned to CPUs 4-11,16-23; nothing is timed). `specs/Sample.antt` is a small checked-in sample, so
`bazel build //...` works with nothing generated. Limits: the 16-bit engine only; resting sizes up to 4095 (larger only
as Ioc); no refusal for want of a node; with 1 to 3 generation bits `Allowed` permits almost any refusal once tickets
retire, so only the 32-bit configurations (three times the streams) test that the engine takes a crossing add it
should. Planting a bug in `Matching.antt` (newest first) or changing one expected fill is refused by the build.
