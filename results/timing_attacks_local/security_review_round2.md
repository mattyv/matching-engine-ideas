# Security review round 2: rt16 matching engine + draft market-data feed

## Half-page summary

**Closed by the tightened model** (gateway maps client-order-id -> handle, never accepts a handle from a client; gateway authenticates logins and validates field ranges; engine refusals for qty0/bad instrument/side/tif/type/level-overflow already being added):
- Round-1 #1 (name/probe/cancel/amend another's order; liveness and size oracles via amend): CLOSED. A client cannot name another participant's order at all.
- Round-1 #2 (malformed fields): now defence-in-depth, not a headline. CLOSED as a priority.
- Round-1 #10 junk-handle TLB channel: CLOSED (clients send no handles).
- The private "count orders from my ack's ticket number" oracle: CLOSED for case (a) clients never see the handle; reopens only if acks carry the raw handle (case b).

**Still open, re-ranked by message budget:**
1. HIGH, CONFIRMED — Shared node pool exhaustion is an accumulation attack a throttle does not stop; on rt16 it also makes an honest trader's price-amend LOSE the order. Needs a per-login live-order limit whose sum across logins stays below the pool. rt16 is ~8x cheaper to exhaust than classic via wide orders.
2. HIGH, CONFIRMED (work) / SUSPECTED (stall duration) — One aggressive message sweeps unboundedly; the trigger is a single message at a chosen instant. Bounded only by how many orders the attacker could rest (live-order limit).
3. MEDIUM, CONFIRMED from the draft — Feed leaks: invisible-request sequence gaps (missed IOCs = hidden intent), per-request transact time, and a feed-faster-than-own-ack race.
4. MEDIUM, CONFIRMED — Owner id in the fill callback; the gateway must never pass the resting owner to the aggressor.
5. LOW-MEDIUM, SUSPECTED — Attacker sets engine-wide LIFO free-list order, inflating others' ticket-table cache footprint.
6. LOW, SUSPECTED, partly self-refuted — rt16 tidy-up tax runs in others' cancels, but it is untargeted and costs the attacker roughly message-for-message, so a throttle caps it.
7. LOW — reject-as-oracle when the pool is full; throttle-reply side channels.

**New / deeper:**
- A realistic multi-participant simulation (link_sim.cpp) REFUTES the strong round-1 claim that ticket reuse links a cancel to its replacement: precision is ~9-10% (vs ~2.2% chance) and does NOT improve with load, because engine-wide LIFO hands the freed ticket to whichever participant adds next. Feed-based cross-instrument linking by ticket reuse is a weak signal, not a reliable deanonymiser.
- The rt16 amend-loses-order hazard is rt16-specific: classic keeps the order (confirmed side by side).
- Intra-block processing-order games are the sequencer's domain, not the engine's (dead end).
- Throttle design itself needs rules (cancels must not be starved; uniform reject/latency).

=====================================================================
## Threat model (this round)

Attacker = a trader with a few of their own authenticated logins. Gateway looks up (login, client order id) -> engine handle and NEVER accepts a handle from a client, so no client can name another participant's order. Gateway validates field ranges; engine field refusals are being added. Attacker observes only: their own acks, rejects, fills and the latency of each, plus the public level-3 feed. The exchange throttles each login to some transactions/second (not built yet). Illustrative per-login limits used below: 100, 1,000, 10,000 msg/s — MY labels, not Matt's numbers. A throttle caps RATE, not ACCUMULATION of resting orders. One aggressive request is one message however many orders it fills. Logins are not unlimited.

For handle-visibility I separate: (a) clients never see the handle, only the public feed carries it; (b) the handle also appears in the client's own acks; (c) it is scrambled before leaving the engine.

Line numbers are in the snapshot; engine.hpp = include/lob/rt16/engine.hpp.

=====================================================================
## Findings

### 1. Shared node pool exhaustion (accumulation) + rt16 amend-loses-order — HIGH, CONFIRMED (poc2 [1], poc.cpp [D])

What. All instruments share one node pool (engine.hpp:1575) and one ticket table. An order of >= 32,768 lots can never share a node (16-bit running totals would pass 65,535: engine.hpp:1054-1061), so each "wide" order burns a whole node (engine.hpp:1123-1129). Rest enough of them and `can_add_node()` fails (engine.hpp:895-897, 1065); from then on, across EVERY instrument:
- any add needing a new node (new price level, or last node full) returns `rejected` (poc2 [1]: victim's new-level add rejected);
- on rt16, a victim's price amend LOSES the order: amend cancels first, the re-add finds no node, the handle dies (engine.hpp:1561-1566; open item docs/decisions.md 9-Dec). poc2 [1] rt16: amend 50->51 returned rejected, 10 lots gone, nothing at 51. **classic KEEPS the order** (poc2 [1] classic: rejected=0, moved) because unlink frees an order slot the re-add then reuses; in rt16 the cancelled order's node is not freed if a sibling remains. CONFIRMED rt16-specific. It bites only when the amended order shares its node and moves to a fresh level; alone-in-node amends still succeed.

Message budget (defaults: rt16 node_capacity 2^20 = 1,048,576 nodes; classic 2^22 = 4,194,304 orders).
- rt16 via wide orders: ~1,048,576 resting messages to exhaust. @100/s = 2.9 h, @1k/s = 17.5 min, @10k/s = 105 s. classic needs ~4.19M (no wide packing) -> rt16 is ~8x cheaper to exhaust.
- This is ACCUMULATION: the throttle only slows set-up, it cannot prevent it. The only real defence is a per-login LIVE-order limit with (sum of all logins' limits) < node_capacity. Logins needed = ceil(1,048,576 / per-login-live-limit); e.g. a 10,000-live-order limit needs 105 logins to exhaust — so cap total provisioned live orders below the pool.

Gain. Freeze everyone's quoting at a chosen moment while your own orders already rest; strip market makers who re-price by amend; your own rejects tell you exactly when the pool is one node short.

Fix. Gateway: per-login live-order limit, pool sized above the sum of limits, counted at one node per order (wide = one node). Engine: make the rt16 amend atomic — before `cancel_located`, test whether the re-add will find room (the tail-cache fit test and `can_add_node()` are already in hand, plus the case where the cancel itself frees the order's node). SUSPECTED 1-2 ns on the requeue path only; measure.

### 2. One message, unbounded work, chosen instant — HIGH; work CONFIRMED (poc2 [2], poc.cpp [F]), stall duration SUSPECTED

What. Rest N one-lot orders at one price in a dead instrument (accumulation), then send ONE aggressive order for N lots. `match()` has no per-request bound on fills (engine.hpp:1369-1470), no self-trade prevention yet (planned, decisions.md 6-Dec), one thread for all instruments. poc2 [2]/poc [F]: one IOC produced 100,000 fills (rt16, AVX-512 and AVX2 identical; classic same count).

Message budget. Set-up = N resting messages (accumulation, bounded by the live-order limit). Trigger = exactly ONE message, at any instant the attacker picks — the throttle does not blunt it. To sweep 100k orders: set-up 100k msgs (@100/s 16.7 min, @1k/s 100 s, @10k/s 10 s), then one message stalls every instrument. Self-trade needs either 1 login (if self-match allowed) or 2 of the attacker's logins. With a live-order limit L the maximum single-message sweep is ~L fills — so L also bounds this; e.g. L = 10,000 still stalls on a 10,000-fill message plus, under the draft feed, 10,000 * 32 B = 320 KB into the event stream.

Gain. Deterministic, self-timed stall of all instruments; place orders elsewhere to profit from stale quotes during it.

Fix. Engine cap on fills (or levels) per request, remainder cancelled, like venue match-limits/price-bands — one counter compare per node swept, SUSPECTED negligible. Plus self-trade prevention (planned) and a per-login live-order limit. Publisher back-pressure policy must be decided (market-data.md open q1 currently "spin", which also stalls the matcher behind a slow publisher).

### 3. Draft-feed leaks — MEDIUM, CONFIRMED from docs/market-data.md

(a) Invisible-request sequence gaps. `request_end` is sent only for book-changing requests but carries the inbound request sequence (market-data.md:30, 317). 812 then 815 tells every subscriber two requests changed nothing: rejected adds, stale cancels, unchanged amends, and — the valuable one — MISSED IOCs (someone tried to take and failed: hidden intent). In link_sim.cpp, 8.8% of requests published nothing across all load levels. Fix: the publisher numbers `request_end` with its own counter; zero matcher cost.
(b) Per-request engine time. Within a block, transact[n] - transact[n-1] is request n's processing time, in ns, for other people's requests, with no gateway/network noise — this is what would turn every SUSPECTED timing channel below into a usable one. Fix: publish transact only, or keep received-time in the private stream, or quantise. (Eurex/CME publish multiple stamps deliberately — make it a chosen policy.)
(c) Feed-faster-than-own-ack race — CONFIRMED from design. decisions.md (5-Dec) emits per-request output (acks, fills, market data) right after applying each request. The public feed leaves on core 1 via a simple ExclusivePublication (market-data.md transport), while a trader's own fill/ack traverses gateway + session + network. A co-located feed subscriber can see "order X executed / big print" before X's owner learns they are filled, and react first. This is the classic direct-feed-vs-drop-copy gap. Budget: passive observation + pre-staged reaction orders. Fix is architectural (equalise or delay public vs private, or accept and document).
No owner id appears in any draft event (re-checked every event type).

Handle visibility for the feed's linking value is quantified in finding 5.

### 4. Owner id in the fill callback — MEDIUM, CONFIRMED (obligation)

The only engine output carrying an owner id is `fill(ticket, owner, qty, price, leaves)`, giving the RESTING order's owner (engine.hpp:1393,1419,1441,1454; classic identical). `result`, `stats()`, `census()` and the draft feed carry none. The aggressor's execution report is built from this same callback, so the gateway MUST drop `owner` (and the resting ticket) before reporting to the aggressor; otherwise every taker learns the secret account id of every maker they hit. Prefer distinct maker/taker record types in the private stream over a strip step.

### 5. Order linking from the feed is WEAK under load — MEDIUM claim DOWNGRADED, CONFIRMED by simulation (link_sim.cpp)

Round 1 claimed ticket reuse links a cancel to its replacement (same participant) across instruments. I built a synthetic mix (8 instruments, 6 market makers incl. one-packet and two-packet re-quoters, 40 others, IOCs) driving the real rt16 engine, and scored an analyst who sees only feed fields (handle = ticket+generation, instrument, side, price, qty, and the drained block). Result at 2k / 20k / 200k / 2M packets/s:
- Rule A "an add reusing a just-dead ticket has the same owner as that death": 9.3 / 9.4 / 10.0 / 9.6 % precision, vs a ~2.2% chance base. It does NOT improve with load.
- Restricting to the immediately previous visible event: ~8.7-9.4%.
Why it fails: release() puts the freed ticket at the LIFO head (ticket_table.hpp:365-368) and the very next RESTING add by ANYONE takes it (alloc, :307-332). Under many active participants that next add is usually someone else, so ticket adjacency encodes free-list timing, not ownership. So: engine-wide LIFO actually HELPS anonymity here. The signal is only strong in a near-silent book (quiet instrument, you are nearly the only one adding) — which is also when you least need it.

Handle-visibility cases: (a) clients never see the handle — this feed signal is all an attacker gets, and it is weak; (b) handle in acks too — reopens the private order-count oracle from round-1 #6 (a fresh ticket number = peak simultaneous resting orders engine-wide; successive probes count deaths), which is strong and precise, so DO NOT put raw handles in acks; (c) scrambled with a keyed 64-bit permutation (one key for the public feed) — removes even the weak feed signal and the guessability, at zero engine cost. Recommendation: scramble; at minimum keep raw handles out of client acks.

### 6. Attacker sets engine-wide free-list order (ticket-table cache poison) — LOW-MEDIUM, SUSPECTED (poc2 [3])

Because the ticket free list is strict LIFO, the ORDER in which the attacker cancels their own orders fixes the order tickets are handed to everyone's next resting adds. poc2 [3] (rt16 and classic identical): after the attacker rests 80,000 orders and cancels them in random order (ending with zero resting), the victim's next 1,000 resting adds touched 955 distinct 64-byte ticket-table lines (near-maximal scatter) vs ~125 lines if tickets were sequential — a ~8x inflation of the victim's add-path cache footprint. SUSPECTED this adds a cache miss to others' adds; CONFIRMED the scatter, not the latency. Budget: one-time poison of depth <= the attacker's live-order limit, built from the attacker's own order churn (accumulation), consumed as others add; untargeted (engine-wide). 
Experiment to settle (below, ranked). Fix if it matters: hand out fresh tickets ascending while any remain (has_fresh path already prefers fresh at :324 — the issue is the freed pool), or periodically sort the free list; both cost.

### 7. rt16 tidy-up tax in others' cancels — LOW, SUSPECTED, PARTLY SELF-REFUTED (poc2 [4][5])

One global waiting ring (engine.hpp:1591) drained at the start of every cancel/amend by whoever sends it (merge_waiting_node :943). poc2 [4]: the attacker arms all 8 ring slots with half-full foldable nodes; the next 8 cancels by the victim EACH move 8 of the attacker's orders (8 id-row copies + 8 ticket rewrites, cold lines) inside the victim's cancel. But I broke it: to make each victim cancel do a real FOLD, the attacker must keep supplying half-full nodes WITH a foldable neighbour — that is many set-up messages per taxed victim cancel, so the tax is ~symmetric in messages and a throttle caps it. poc2 [5]: a cheap reusable trigger (cancel one, add one = 2 msgs/cycle) only produces FAILED tidy-up checks (folds = 0) — a single neighbour cache-miss, a tiny tax. And the tax lands on whoever sends the next cancel globally, not a chosen victim, and the attacker's own cancels drain the ring too. So: untargeted, roughly message-for-message, rate-bound. Keep LOW. Fix if measured to matter: run a due tidy-up only when the due node's level is in the instrument being cancelled, or a per-instrument ring, or cap orders moved per tidy-up (each needs timing; per-instrument ring adds a load).

### 8. Reject-as-oracle and throttle side channels — LOW

With the pool full (finding 1), a 1-lot add at level L is accepted only if L's last node has room (engine.hpp:1054-1065): reveals the last node's fill mod 16. Public anyway under level-3. Throttle-created channels: if an over-limit request is DELAYED rather than cleanly rejected, the delay reveals the limit and the login's current rate; a throttle-reject distinguishable from a capacity-reject is a load oracle. Minor, but drives a checklist rule.

=====================================================================
## Dead ends (checked, not worth ranking)

- Intra-block processing-order games / racing the attacker's own sessions: the engine applies a drained block STRICTLY in arrival order and never reorders (engine.hpp:598-611); look-ahead changes only timing, not results or order. Ordering is the upstream sequencer's job, so there is no engine-level priority game within a block. Dead end for the engine.
- Linking a sliced parent order via the feed: an IOC/fully-filled aggressor has no published handle; resting slices are new handles linkable only by the weak reuse rule (finding 5) or by size/price/timing pattern — the latter is normal microstructure, not an engine leak.
- Fragmenting nodes with cancels to waste memory: the tidy-up folds them back (round 1 showed 994 orders collapse into 64 nodes). Dead end; wide orders (finding 1) are the real pool weapon.
- SIMD path: rt16 AVX-512 vs forced-AVX2 output is byte-identical on every PoC (diff clean), so no finding depends on it.

=====================================================================
## bench/aeron_e2e.cpp as the inbound-path prototype (reviewed, not a production gateway)

It is a benchmark, but as the prototype of how requests reach process() it shows what a real receiver must add:
- Frame trust: on_block reads type at buf+6 and frame length at buf (aeron_e2e.cpp:~198-210) and rejects non-0x01 / mis-sized blocks, but with verify=0 it checks only the FIRST frame's header, then trusts the rest and feeds the span straight to process() via strided_requests. A real receiver must validate every frame and every field (type/side/tif/instrument/qty/price) before process(), since the engine trusts them (asserts only). (Field validation is the gateway duty already agreed; this is where it must live.)
- strided_requests (common/request.hpp:110-192) does std::start_lifetime_as over bytes another process wrote at stride 64, requiring 8-alignment and exactly cnt*stride bytes present. A malformed/short Aeron term or wrong stride is UB; the receiver must guarantee length and alignment. SUSPECTED only (not exercised).
- No per-login identity or throttle exists here at all; owner is whatever the payload carries. In production the gateway must stamp owner and enforce the client-order-id -> handle mapping before this point. The prototype illustrates exactly the layer where findings 1-4's defences belong.
Not audited: Aeron archive/loss/back-pressure, the publisher side.

=====================================================================
## Gateway + feed-publisher checklist (testable)

Gateway:
1. Authenticate every session; stamp `owner` server-side; never read `owner` from the client on cancel/amend.
2. Map (login, client order id) -> handle; NEVER accept an engine handle from a client; refuse an unknown client-order-id identically whether it is unknown or belongs to someone else (same code, same latency).
3. Validate every field before process(): type in {add,cancel,amend}; side in {0,1}; tif in {0,1}; instrument < instrument_count; qty in [1, max_qty] (max_qty removes the u32 level-total wrap); price checked by the engine. Reject, do not forward, on any failure.
4. Per-login live-order limit AND (sum over all provisioned logins of the limit) < node_capacity counted at one node per order (wide order = one node). Test: provision every login to its max and confirm the pool cannot be exhausted.
5. Per-login transactions/second throttle. Rules for the throttle itself: cancels must not be starved by the same bucket as adds (give cancels a separate or larger allowance, or exempt pure risk-reducing cancels) so a trader can always pull quotes; an over-limit request is REJECTED uniformly, never silently delayed (a delay leaks the limit); the throttle-reject must be indistinguishable in content and latency from other rejects.
6. Strip the resting owner (and resting ticket) from any execution report sent to the aggressor; prefer separate maker/taker record types.
7. Enforce an engine-side (or gateway-side) cap on fills per aggressive request.

Feed publisher:
8. Number published messages with the publisher's own counter, not the inbound request sequence (no gaps that reveal invisible requests).
9. Decide the public-time policy deliberately: publish transact only, or quantise, and keep received-time/block structure in the private stream.
10. Map the handle through a keyed 64-bit permutation before it leaves the engine (public feed and, if used, acks); never expose the raw ticket/generation. At minimum, keep raw handles out of client acks.
11. Equalise or bound the time gap between the public feed and a participant's own fill/ack, or document the gap as accepted.
12. Decide event-stream back-pressure (not "spin") so a slow publisher cannot stall the matcher.

=====================================================================
## Timing experiments to run later, ranked by value (all currently SUSPECTED; none measured)

1. (Highest) Per-request feed-time channel realism — settles whether finding 3b makes 6/7/8 usable. Replay a mixed load; for a probe add at level L, compare its processing time when L's lines are warm vs cold (prior touch by another session in the same block) vs idle. Request sequence: [other session touches L] [attacker add at L] in one block vs [idle][attacker add at L]. Confirm if the warm/cold delta exceeds run-to-run noise over 5 passes on an isolated core.
2. Free-list cache-poison (finding 6). Build A: victim does 1,000 resting adds with a sequential free list. Build B: attacker first scatters the free list (poc2 [3] procedure), then the victim does the same 1,000 adds. Compare the victim's per-add mean and p99 and ticket-table L2/L3 misses (perf `ls_dmnd_fills_from_sys.local_ccx`, `.dram_io_near`). Confirm if B is reliably slower across 5 seeds.
3. rt16 amend-atomicity fix cost (finding 1 fix). Time the requeue path before/after adding the pre-cancel room test; confirm <= ~2 ns on adds over 5 seeds.
4. Fill-cap cost (finding 2 fix). Time a match sweeping 1k/10k/100k/1M with and without the per-request fill-counter compare; confirm negligible.
5. Tidy-up tax (finding 7). Interleave a victim cancel stream with (a) attacker trigger cancels and (b) the same count of non-triggering attacker cancels as control; compare the victim's per-cancel mean/p99 over 5 passes. Confirm whether any delta survives; expected small.
6. (Lowest) Add joins-tail vs new-node timing (whether an add's latency reveals a level's last-node fill). Bin per-add latency by `add_joined_tail` vs new-node at one warm level.

=====================================================================
## Checked and found sound (this round)

- rt16 and forced-AVX2 node paths produce byte-identical results on every PoC.
- Classic matches rt16 on the sweep (100k fills) and free-list scatter; classic does NOT lose an order on a pool-full price amend (rt16 does — finding 1).
- Any 64-bit handle remains memory-safe (ticket_table.hpp:179-189); but under the new model clients cannot send handles anyway.
- The engine never reorders requests within a block; look-ahead is timing-only and clamps all hostile indices.
- Capacity rejects on adds are atomic (no fills, nothing changed); the pre-trade ticket check holds.
- No owner id in handles, results, stats, census or the draft feed.
- All PoCs clean under ASan/UBSan with asserts on; poc.cpp clean under -DNDEBUG+ASan except the deliberate out-of-bounds case (which, under the new model, is a gateway-validation concern, not a headline).

## Not done / caveats
- No timing (by instruction): every latency claim is SUSPECTED with an experiment attached.
- link_sim.cpp is synthetic; its mix is plausible, not calibrated to real flow — treat the ~10% linking precision as order-of-magnitude, not exact. Its "block batching" scoring is dominated by same-owner multi-order messages (a generator artifact) and should not be read as a block-linking channel.
- Aeron archive/publisher/back-pressure and replay_bench/scripts not reviewed.
- Did not re-run the full round-1 field-corruption matrix against classic (shares the ladder/ticket code; applies by inspection) since field validation moved to the gateway per the new model.
