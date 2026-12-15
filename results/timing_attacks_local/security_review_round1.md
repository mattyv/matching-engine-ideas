# Security review: rt16 matching engine and draft market-data design

Snapshot: /tmp/claude-1000/s/036148300217/scratchpad/security_review/snapshot
PoC source: /tmp/claude-1000/s/036148300217/scratchpad/security_review/poc/poc.cpp
Binaries in the same directory: poc_release (-O2 -DNDEBUG), poc_san (asserts + ASan/UBSan), poc_san_release (-DNDEBUG + ASan/UBSan; `./poc_san_release oob` is the deliberate out-of-bounds case).
Nothing was timed. Every timing effect is SUSPECTED and comes with the measurement that would settle it. `engine.hpp` means include/lob/rt16/engine.hpp.

## Threat model and assumptions

- Attacker: a trader with ordinary accounts who knows the design. Sends any add/cancel/amend sequence, times responses, records every ack, handle, result, fill and public feed message.
- **The attacker cannot impersonate another trader (Matt's constraint).** The gateway authenticates each session and stamps `owner` itself. The attacker never sends, and does not know, another account's owner id. No finding below needs either; nothing I had written conflicted with this (I dropped "client-supplied owner" as a finding).
- Still in scope and covered: outputs that reveal an owner id or link orders to one unknown participant (findings 6, 8); requests under the attacker's own id naming a handle they do not own (finding 1).

## Ranked findings

| # | Title | Severity | Status | Whose job |
|---|---|---|---|---|
| 1 | Engine never checks who owns a handle; handles are guessable and the draft feed publishes them | High | Confirmed | Gateway (hard requirement); optional engine backstop |
| 2 | Release build trusts side, instrument, type, quantity: cross-book corruption, out-of-bounds, zero-lot orders | High | Confirmed | Gateway first; cheap engine checks advised |
| 3 | One request can do unbounded work and stall every instrument | High | Work confirmed, duration suspected | Gateway limits + engine cap |
| 4 | Shared node pool: one account stops new levels everywhere and makes others' amends lose their orders | High | Confirmed | Gateway limits; engine for the amend |
| 5 | Draft feed: request sequence and timestamps publish invisible requests and per-request engine time | Medium | Confirmed from the draft | Feed design / publisher |
| 6 | Handle contents leak engine-wide activity and link a cancel to its replacement | Medium | Confirmed | Gateway / publisher (opaque ids) |
| 7 | A tidy-up the attacker triggers runs inside someone else's cancel | Medium-low | Work confirmed, cost suspected | Engine |
| 8 | Owner id leaves the engine in every fill; one unstripped field reveals it | Low (obligation) | Confirmed | Gateway |
| 9 | Reject as an oracle when the pool is full | Low | Confirmed | Engine / limits |
| 10 | Cache and look-ahead timing channels | Low | Suspected | Mostly accepted |

### 1. Engine never checks who owns a handle (High, CONFIRMED, PoC section B)

**Does the engine compare the request's owner with the resting order's owner? No.** `cancel()` (engine.hpp:347-364) and `amend()` (engine.hpp:384-469) test only `tickets_.is_live(handle)`. `request.owner` is add-only (common/request.hpp:90). The comment at engine.hpp:492-493 says "Safe is not authorised: ...the gateway's job." Classic is identical.

**Why guessing is easy.** Handle = `generation << 32 | ticket` (common/ticket_table.hpp:91); tickets are dense from 0 and reused last-freed-first (ticket_table.hpp:113-138); most are at low generations. The draft feed publishes every resting handle (docs/market-data.md:19, 26-30), so no guessing is needed once it exists.

**Attack under the attacker's own id (PoC output):**
1. Victim bids 10 @ 50: ticket 0 gen 1. Attacker bids 10 @ 50 behind: ticket 1 gen 1. Attacker derives the victim's handle (own ticket minus one, gen 1).
2. `amend(guessed, price 1,000,000, qty 1)` -> `rejected` for a live order, `stale` for a dead one, nothing changed: a free liveness test (is_live at line 390 precedes the price check at 398).
3. `amend(guessed, 50, 10)` -> handle echoed, remaining 10: size confirmed, nothing changed (lines 425-430).
4. `amend(guessed, 50, 11)` sends the victim to the back. A 10-lot sell then filled the attacker first. **Queue priority stolen with one message.**
5. `cancel(guessed)` removed the victim's order. A smaller same-price amend would shrink it.

**Gain.** Jump the queue at the best price, pull a competitor's quotes before a move, shrink a large resting order.

**Realism.** Fully blocked by a gateway that checks handle ownership; nothing in the snapshot does, and docs/decisions.md:34-35 assigns the id map to the gateway without stating the check as a requirement.

**What the gateway must check.** For every cancel/amend: the full 64-bit handle (not the ticket alone) is in the sending session's live set; else refuse without forwarding, with the same answer for "not yours" and "does not exist". Maintain the set from the engine's ordered output: `result.resting` of an add/amend inserts; a fill with `leaves == 0`, a cancel, or an amend result with no resting handle removes. Fills carry only the ticket (engine.hpp:307-310), so also keep ticket -> current handle. The generation makes the in-flight race safe (checked).

**Fix.** Gateway check: zero engine cost. Optional engine backstop: treat `request.owner` as the sender on cancel/amend and compare with the stored owner. Classic: free (owner is on the order's line). rt16: a cancel does not read the id row today, so one more line per cancel; SUSPECTED a few ns when prefetched by `process()`, a miss otherwise; measure first. Table-free alternative: gateway hands out handles through a per-session keyed 64-bit permutation, so forgeries decrypt to random values and come back `stale`.

### 2. Release build trusts side, instrument, type and quantity (High, CONFIRMED, PoC section C + `oob`)

`process()` forwards fields unchecked (engine.hpp:513-533); the checks are asserts (engine.hpp:1505-1513, 386). Only price and handle are checked with -DNDEBUG. The look-ahead clamps its indices (546-552); `apply` does not. Observed:

| Input | Result | Why |
|---|---|---|
| add `side = 2`, instrument 0, 8 @ 60 against a 5-lot bid | Fills 5 against instrument 0's bids; **3 lots rest in instrument 1's buy book** | `book = instrument*2 + side` (common/price_ladder.hpp:57-60); `opposite(2)` is buy |
| add `instrument = 0x80000003` | Rests in instrument 3 | `instrument * 2` wraps |
| add `instrument = 5000` of 2 | ASan heap-buffer-overflow read at engine.hpp:1526; writes follow in rest_order | no range check |
| `type = 7` | `done` never called: no response at all | `default:` line 529 |
| amend to `qty = 0` | Order stays live with 0 lots; level total 0 but level occupied and best bid points at it; a later IOC sell gets a 0-lot fill callback | shrink path 431-453 |
| two adds of 2^31 lots at one level | `level_total()` = 0 with 2^32 lots resting | level total is u32 (line 815, 1082) |
| `tif >= 2` | Acts as IOC | line 1552 |

**Gain.** Corrupt another instrument's book, crash or silently corrupt the matcher, park a zero-lot quote at the best price with nothing at risk (and 0-lot trade prints), break anything reading `level_total`. Realistic route: gateway and engine validating a field differently. The instrument wrap means "valid id somewhere" is not enough.

**Fix.** Gateway: validate type, side, tif, instrument, qty >= 1 and a maximum qty (removes the u32 wrap). Engine backstop: fold `instrument >= instrument_count_ | side > 1 | qty == 0` into the existing unlikely bad-price branch of `add()` (line 332), `qty == 0` into `amend()`, and call `done` with `rejected` in `default:`. Cost SUSPECTED under 1 ns; measure on the add path.

### 3. One request can do unbounded work (High; work CONFIRMED in PoC section F, duration SUSPECTED)

**Attack.** In a dead instrument rest N one-lot sells; at a chosen moment send one buy for N lots from the same or a second account. `match()` (engine.hpp:1369-1470) has no bound on fills per request, there is no self-trade prevention yet, and one thread serves all instruments. PoC: one IOC, 100,000 fills. Default `max_live_orders` allows 4,194,304.

**Gain.** Every instrument stops for the duration at a time the attacker picks. With the draft feed each fill is a 32-byte event (docs/market-data.md:29): 4.2M fills = 134 MB into a stream whose back-pressure policy is "spin" (open question 1), so the matcher also waits on the publisher.

**Cost to attacker.** Fees, set-up adds, wash-trade rules. rt16 is better than classic per order, but the count is what matters.

**Fix.** Gateway per-account live-order cap (bounds N); self-trade prevention (planned, docs/decisions.md:32); an engine cap on fills or levels per request with the rest cancelled; decide publisher back-pressure before building. A fill cap is one compare per node swept.
**Measurement:** one IOC sweeping 1k/10k/100k/1M one-lot orders, and the latency of a cancel queued behind it.

### 4. Shared node pool exhaustion and lost amends (High, CONFIRMED, PoC section D)

**Attack.** An order of 32,768+ lots can never share a node (16-bit running total would pass 65,535: engine.hpp:1054-1061), so each takes a whole node. Rest them far from the market in one instrument. Or rest one 1-lot order per price level (PoC: 64 lots held 64 nodes).

**Worked example.** Default pool 1,048,576 nodes (sized for 5-9 orders each) against 4,194,304 tickets. 1,048,576 such orders use every node. Then in every instrument:
- any add needing a new node (new level, or last node full) is `rejected` (line 1065). PoC: victim's 1-lot add in instrument 2 rejected;
- **a victim's price amend loses the order**: the cancel happens, the re-add finds no node, the handle dies (engine.hpp:1561-1566; the open item at docs/decisions.md:41). PoC: one of two 10-lot orders amended 50 -> 51 returned `rejected`, 10 lots gone, nothing at 51.

**Gain.** Freeze everyone else's quoting at a chosen moment; strip market makers who re-price by amend. The attacker's own rejects tell them exactly when the pool is full, so they can hold it one node short.

**Realism.** About a million resting orders; stopped by per-account open-order limits if the sum of limits is below the pool. A quantity limit alone does not stop the one-per-level variant.

**Fix.** Gateway: per-account live-order limit, pool sized above the sum at one node per order. Engine: make the amend atomic by testing for room before `cancel_located` (tail-cache test and `can_add_node()` are at hand, plus the case where the cancel frees the order's own node); SUSPECTED 1-2 ns on the requeue path only. Tickets can be exhausted the same way with 1-lot orders; same limit.
**Tried and defeated:** 16 one-lot adds then 15 cancels per node; the tidy-up folded them back (994 orders in 64 nodes).

### 5. Draft feed publishes invisible requests and per-request engine time (Medium, CONFIRMED from docs/market-data.md:30, 32-53)

1. **Sequence gaps.** `request_end` goes out only for requests that changed the book but carries the *request* sequence. 812 then 815 tells everyone two requests changed nothing: rejects, stale cancels, unchanged amends, and IOCs that missed (hidden intent: someone tried to take and failed). Fix: publisher numbers with its own counter; zero matcher cost.
2. **Block boundaries.** Requests sharing a received time were drained together: the matcher's backlog and burst structure, public, in ns.
3. **Per-request engine time for everyone.** Inside a block, `transact[n] - transact[n-1]` is request n's processing time. That hands every timing channel in finding 10 to every subscriber without gateway or network noise, for other people's requests too, and an oversized gap reveals invisible requests even with the sequence fixed. Options: publish transact only (CME); keep received time in the private stream; or quantise. Eurex publishes several stamps on purpose, so it is a policy choice, but make it deliberately.
4. **Aggressor handle** (line 29): an aggressor that never rests has no handle; the draft does not say what is sent. Linking an aggressor's trades to its remainder is normal.

No owner id appears in any draft event (checked each).

### 6. Handle contents leak engine-wide activity and link orders (Medium, CONFIRMED, PoC section A)

**From own acks, no feed needed.** A probe add in a quiet instrument returned ticket 3 gen 1: exactly 3 orders had ever rested before it engine-wide (a fresh ticket number is the venue's peak simultaneous resting orders). After the victim cancelled two orders in *other* instruments, the next probes returned ticket 2 gen 2, ticket 0 gen 2, then fresh ticket 4: exactly two orders died anywhere, ticket 2 last. Repeated far-price probes give a running count of deaths (cancels and full fills) across the venue, including instruments the attacker has no data for. A generation is that ticket's churn.

**From the draft feed.** Last-freed ticket is next handed out (ticket_table.hpp:113-138, 171-174), so `order_removed` (gen 5, ticket 41) then `order_added` (gen 6, ticket 41) in another instrument or price marks the first resting add after that death: in quiet periods one participant's cancel-and-replace. This **links orders of the same unknown participant across instruments** (probabilistic, weaker under load). It does not reveal the owner id.

**Realism.** Sequential ids at real venues leak message rates similarly; this is more precise.

**Fix.** Never show the raw handle outside: gateway and publisher map it through a keyed 64-bit permutation. Zero engine cost; also removes the guessability in finding 1.

### 7. A tidy-up the attacker triggers runs inside someone else's cancel (Medium-low; work CONFIRMED in PoC section E, cost SUSPECTED)

One waiting list for the whole engine (engine.hpp:1591), drained at the start of every cancel/amend by whoever sends it (943-969; trigger 1206-1221). PoC: attacker shapes two far-level nodes in instrument 0 to 8 and 9 orders; one cancel takes the second to 8. That cancel moved 0 orders; **the victim's 8th following cancel, in instrument 1, moved 8 of the attacker's orders** (8 id-row copies, 8 ticket-table writes, cold lines). With a stock of 9-order nodes each attacker cancel plants one fold in somebody else's cancel.

**Gain.** A tax on others' cancel latency, one message per victim cancel.
**Measurement:** victim cancel stream with attacker trigger cancels vs the same number of non-triggering attacker cancels; victim per-cancel mean and p99, 5 passes.
**Fix if it matters.** Run a due tidy-up only when it belongs to the instrument being cancelled in, or a ring per instrument, or cap orders moved. Each needs timing.

### 8. Owner id leaves the engine in every fill (Low, obligation, CONFIRMED)

The only engine output carrying an owner id is the fill callback, which gives the **resting** order's owner (engine.hpp:1393, 1419, 1441, 1454). `result`, `stats()`, `census()` and the draft feed carry none. The aggressor's execution report is built from that callback, so the gateway must drop `owner` (and should drop the resting ticket) before reporting to the aggressor; otherwise every taker learns the secret account id of every maker they hit. Prefer separate maker and taker record types in the private stream over a strip step.

### 9. Reject as an oracle when the pool is full (Low, CONFIRMED)

With the pool full, a 1-lot add at level L is accepted only if L's last node has a free slot and total room (engine.hpp:1054-1065): reveals the last node's fill. Public anyway under a level-3 feed.

### 10. Cache and look-ahead timing channels (Low, SUSPECTED) with proposed experiments

| Channel | What would leak | Settling measurement |
|---|---|---|
| Add joins last node vs takes a new node (engine.hpp:1106-1147) | Last node full or not | Per-add latency binned by joined-tail vs new-node at one warm level |
| Level / last node warm or cold. `process()` prefetches level, last node and id row for every request in a block, including rejected adds, missed IOCs and cancels' hint fields (546-595) | Invisible requests warm a level's lines | Probe add at L after (a) nothing, (b) another account's non-crossing IOC at L in the same block; 5 passes |
| Free node / ticket warm | An order just died somewhere | New-node add after an unrelated cancel vs after idle |
| Block depth | Own latency reveals matcher backlog | Already in FILE.load.csv; accepted at real venues |
| Junk-handle cancels | `node_ahead` prefetches an address built from a dead ticket's link, possibly unmapped (568-577): a wasted page walk each | `perf stat` `ls_l1_d_tlb_miss.all_l2_miss`, dead-handle cancel stream vs live |

Through a real gateway these are nanoseconds under microseconds of noise; finding 5 item 3 is what would make them usable.

## Normal at real exchanges, not leaks

Level-3 feed showing every order's size and queue position; amend down keeps place, amend up or re-price loses it; remove + add under one id for a replace; aggressor order id on trades; ns transact times; latency revealing load; capacity rejects; recognising one's own orders in the feed.

## Checked and found sound

- Any 64-bit handle is memory-safe (ticket_table.hpp:179-189); stale handles never hit a reused ticket; tickets retire, not wrap (exhausting them needs about 1.8e16 requests).
- Look-ahead is safe for hostile hints: every index clamped, node address prefetched and never read.
- Strict request order; results are emitted per request.
- Queue order preserved by folds both ways, wide nodes and the 65,535 rule. No priority gain found other than finding 1.
- Capacity rejects on adds are atomic; the pre-trade ticket check holds.
- No loop in `match()` can spin, zero-lot orders included.
- Cancel-based node fragmentation does not multiply memory (folds undo it).
- `pend_cursor_` wrap harmless.
- Owner id absent from handles, results, stats, census and the draft feed.
- Whole PoC clean under ASan/UBSan with asserts on, and with -DNDEBUG apart from the deliberate `oob` case.

## Not done

- No timing (by instruction): every latency claim is a hypothesis.
- Classic engine: read only; findings 1-6 apply by inspection (shared ticket table, validation, process loop), no PoC run against it.
- AVX2 node path not run; zero-lot orders exercised on AVX-512 only.
- bench/aeron_e2e.cpp skimmed, not audited (Aeron framing, `strided_requests` alignment/length trust).
- No hostile-input fuzzing beyond directed cases; replay_bench, scripts, archive not reviewed.
- report.md not written (tool refusal, see top).
