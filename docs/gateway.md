# Gateway requirements (not built yet)

What the gateway must do for the engine behind it to be safe and fair. Collected on 15 Dec 2026
from the security review and Matt's decisions (`docs/decisions.md`). Read this before designing
the gateway.

## Agreed

1. **Login.** Each counterparty has its own authenticated exchange login. The gateway stamps the
   account id (`owner`) on every request itself; it never takes one from the client.
2. **Order names.** A client names an order only by its own client order id. The gateway looks up
   (login, client order id) to find the engine's handle, and never accepts a handle from a client.
   The engine checks that a handle is live, not who owns it, so this lookup is the only ownership
   check there is.
3. **Maximum order quantity**, set per instrument. Proposed for futures: 4,095 lots, because 16
   orders of that size always fit one node's 16-bit totals (16 x 4,095 = 65,520). Without a limit,
   orders of 32,768 lots or more take a node each and can use up the pool every instrument shares.
   When the pool is full, an rt price amend can lose its order. The limit also caps the work one
   request can cause: it can fill at most as many orders as it has lots, so 4,095. Crypto, with much finer lots,
   needs its own number and a larger pool.

   **If the engine is built with `allow_wide_orders = false`** (16-bit totals, wide nodes compiled
   out), the maximum is a hard rule, not a tuning choice: no order that may rest (an add that is not
   immediate-or-cancel, and an amend's new quantity) may be above 65,535 lots. The engine checks it
   in debug builds only. A release build given an oversized resting order stores the wrong size
   (the low 16 bits of it), then reports and trades that wrong quantity. An immediate-or-cancel order
   may be any size, since it never rests. At 32 bits the setting has no effect.
4. **Live-order limit per login.** A message throttle slows a build-up of resting orders but does
   not stop it. This limit also bounds how many of one trader's own orders a single request can
   sweep.
5. **Message throttle per login**, in requests per second.

6. **Check every field before it reaches the engine**: request type, side, time in force,
   instrument, and a quantity from 1 to the maximum. The engine trusts these: it checks them in
   debug builds only, and in a release build a bad one can put an order in the wrong book or read
   outside its memory. The engine itself refuses only a price outside the book, a full pool or
   ticket table, and a handle that is no longer live.

## Proposed, not yet decided

7. Cancels get a separate or larger throttle allowance, so a trader can always pull quotes.
8. A throttled request is refused at once with its own reason, not silently delayed.
9. Remove the resting order's `owner` and ticket from the report sent to the aggressor. The
   engine's fill callback carries both; passing them on would tell every taker whose order they hit.
10. Keep raw engine handles out of client messages. Tickets are handed out in order and reused
    last-freed first, so a client who sees them can count activity across the whole exchange. If
    an exchange order id is shown, scramble it first (a keyed 64-bit permutation).
11. Self-trade prevention (already planned in `docs/decisions.md`).

## Open

- The actual throttle and live-order numbers. Size `node_capacity` for instruments x 2 x price
  levels in use, plus the orders.
- **A price level's total must stay below 2^32 lots.** The engine keeps it in 32 bits and checks for
  overflow in debug builds only; in a release build it wraps silently. At 4,095 lots an order, that
  takes 1,048,833 orders resting at one price, and the default table allows about 4.2 million live
  orders. Rules 3 and 4 do not rule it out, because rule 4 is per login. Either limit the live orders
  in an engine to 1,048,832, or have the gateway track the total resting at each price. Not decided.
  Such a count must include requests already sent but not yet answered: with room for 5,000 lots, two
  gateways that each see 5,000 free could each send 4,095.

## Timing attacks, measured 15 Dec 2026 (`results/timing_attacks_local`)

Five passes on core 2, both engines, own orders only, 4,095-lot maximum. Best case for the
attacker: no network or gateway noise.

- **Largest legal sweep** (4,095 one-lot orders): median about 4 us with the data in cache, 60 us
  (worst pass 68 us) with everything evicted. Classic: 8 and 46 us. The same as an ordinary trade
  of that size, and the orders take 4 s to rest again at 1,000 requests/s. No cap on fills needed
  while rule 3 holds.
- **Seeing that someone's order missed**: about 23 ns in the attacker's own response time, gone
  within 1,000 other requests. Telling it apart through 1 us of noise takes thousands of tries,
  and each event gives one. The public feed must not undo this by publishing how long each
  request took (`docs/market-data.md`).
- **Leaving merge work for others**: about 380 ns on up to 8 cancels, at about 39 messages each,
  and the attacker cannot choose whose cancels pay.
- **Scrambling the ticket free list** (under 5 ns) and **evicting a rival's book** (nothing
  measurable): not useful.
