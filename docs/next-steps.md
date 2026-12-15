# Next steps

The engine moves forward header-only (6 Dec 2026). The next phase is not chosen yet (Matt).
Candidate tracks:

| Track | What | Why |
|---|---|---|
| Production path | Sequencer/gateway → engine → per-request output publication; journal and replication around the ring (see `docs/decisions.md`, 5 Dec entries). | The engine is ready to sit in a pipeline; the failover and output decisions are already made. |
| Engine features | Order types (FOK, post-only, stops, icebergs), self-trade prevention, market-data output. | Needed before real use; each must keep the contract and pass both checks. |
| Realistic workload | Two-sided timed flow, marketable limits, size and sweep mix calibrated from real data (LOBSTER, CME). | Today's timing rests on an assumed one-sided mix; the checks cover two-sided flow but nothing times it. |
| Tooling | clang-tidy-19 not installed (`sudo apt install clang-tidy-19`). Fuzz/Mull cover `rt16/engine.hpp` only; `classic/engine.hpp` relies on the differential check. | Fuzz and Mull ported 6 Dec 2026: `make fuzz` all pass, 0 uncovered lines; `make mutate` 94%, 12 accepted survivors. |

Smaller known items: add costs 1-2 ns more since the 128-byte id row (try prefetching only the
line the add writes); prefetch the next free node in `rest_order`; the Aeron p99.9 spike.

- **Before building a gateway**, read `docs/gateway.md`: the rules it must enforce (login and client order ids, maximum order quantity, live-order limit, throttle, what must not reach clients).
