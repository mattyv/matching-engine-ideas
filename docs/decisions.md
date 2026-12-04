# Decisions

Newest last. One line each: what was decided and why. Measured results go in `findings.md`.

| Date | Decision | Why |
|---|---|---|
| 2 Dec 2026 | Every design carries an ID-to-location table; compare with it and the cancel prefetch. | Clients name orders by ID, so a real engine always has one. |
| 2 Dec 2026 | Develop `rt16`, `bm256` and `rt8t` further; `classic+pfc` is the baseline. | They lead cold; classic with prefetch is the fair rival. |
| 3 Dec 2026 | The engine's template parameter is a policy (`rt16_policy`), not traits. | It chooses behaviour, not facts about a type. |
| 3 Dec 2026 | `num_instruments` becomes `instrument_count`. | Clearer. |
| 3 Dec 2026 | The engine hands out tickets as handles; the client's order id is a free value echoed in fills. | Clients need their own ids; a dense caller-supplied id runs out on a 24/7 venue. |
| 3 Dec 2026 | `max_live_orders` bounds orders resting at once, not orders ever added. | Tickets are reused on cancel and full fill, so the engine never runs out over time. |
| 3 Dec 2026 | `node_capacity` and `max_live_orders` are compile-time policy fields. | Nobody changes them at startup; constants let the compiler fold them. |
| 3 Dec 2026 | `add()` checks capacity itself and rejects (`result::rejected`); `can_add()` is gone. | One call, no race between check and add; fills before the reject stand. |
| 3 Dec 2026 | `[[likely]]`/`[[unlikely]]` only on truly rare branches. | Tags change code layout; a wrong one costs more than none. |
| 3 Dec 2026 | West const (`QualifierAlignment: Left`) in every file. | Reads naturally. |
| 3 Dec 2026 | `hint_cancel()` replaces `prefetch_cancel` and `prefetch_cancel_stage2`. | One call; the engine times the second stage itself. |
| 3 Dec 2026 | Comments in plain, short Strunk style; no history, no restating code. | The old ones were long and cryptic. |
| 4 Dec 2026 | Add `free_nodes()` to the public interface. | The fuzz test needs it to prove every reject had no free node. |
| 4 Dec 2026 | Mutation-test the header with Mull. | A test that never failed proves nothing; planting bugs by hand does not scale. |
