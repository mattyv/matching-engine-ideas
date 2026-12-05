# Handover: rt16_engine.hpp performance gap (5 Dec 2026)

Picking this up on a local x86 machine after work on rented Cherry boxes. Read CLAUDE.md first.

## Where things stand

- `main` == `run6-bare-metal` at the commit that added this file.
- `include/lob/rt16_engine.hpp` is the library engine (add, cancel, amend; matching internal).
- **The latest header change is untested.** The client id moved from the node row into the
  ticket entry (`loc_[ticket]`) in `f407651`. It compiles on the Mac for all seven fuzz configs
  and has never run.
- The last tested header is `3eaeaed`. On it:
  - `test_header.sh` passes: FuzzTest under ASan and UBSan, a release build, coverage.
  - The only unexecuted lines are the `mmap`-failure abort.
  - Mull killed 198 of 214 mutants (92%). The 16 survivors are all justified in
    `results/header_check/mull/accepted.md`.

## The gap (measured, Threadripper 7965WX, 500 books, mixed sizes, core 23)

`./out/lob_bench_hdr 500 only=noop,rt16td+pfc,rt16hdr+pfc`, built with
`g++ -O2 -march=native -std=c++26 -DNDEBUG -DLOB_WITH_HEADER -Iinclude bench/lob_bench.cpp`.

| Build | ns/msg |
|---|---|
| `rt16td+pfc` (benchmark variant the header came from; the target) | 22.0 |
| `rt16hdr+pfc` before the `hint_cancel` fix | 28.2 |
| `rt16hdr+pfc` at `3eaeaed` | **27.3** |
| Adapter skipping hints on adds and matches (`h != 0` guard) | 29.2, reverted: +22M branch misses. Do not retry. |
| Experiment: tickets never reused | 26.6, so the free list costs about 0.7 ns |
| Experiment: identity entry holds only the ticket | 25.5, so the 128-byte identity row costs about 1.8 ns |

That leaves about 2.8 ns unexplained. Before the interface redesign the header was about 1 ns
behind `rt16td`. The redesign added matching inside add, buy and sell sides, rejects and `leaves`.

## Fable's ranked suspects (estimates from reading the code, not measured)

Its earlier estimate for the hint ring was about 3 times too high, so time every item before
believing it.

1. **Client id in the node row (about 1.4 ns net).** Done in `f407651`: the row now holds only
   the ticket. The fill now reads `loc_[ticket]`, a cold line, where it used to only write it.
   That adds about one miss to match latency, which matters to this design. If it shows up,
   prefetch the node's `loc_` entries before the fill loop.
2. **Call layering (about 1 to 1.5 ns).** The path is adapter → `add` → `add_impl` →
   `rest_order`/`match`, and g++ at `-O2` may not inline it. Test with `-DRT16HDR_FLATTEN`, then
   count `call` instructions in objdump.
3. **The opposite-side `best_level()` on every add (about 0.3 to 0.5 ns).**
   `words_per_book` is now constexpr, in `f407651`. If that is not enough, test wrapping the
   check in `if (s == side::buy)` as a hack.
4. **Prefetch slack (about 0.3 to 0.5 ns).** The ring gives 3 messages of lead where `rt16td`
   gets 4. Test with `-DRT16HDR_PF_DELAY=8`.
5. **Reject checks `can_add_node` and `can_add_ticket` (about 0.2 ns).** Test by deleting them in
   a scratch copy.
6. **`levels_` on 4K pages (about 0.2 ns).** Buy and sell books are interleaved, so this workload
   touches twice the pages. Test by allocating `levels_` from the huge-page resource.

Fairness: the adapter is clean, but `rt16td` gets free ticket handling (its handle is the
benchmark's dense order id) and has no opposite side, no rejects and no `leaves`. Part of the gap
is the price of a real interface. Record what remains in `docs/findings.md`.

## Next steps, in order

```
scripts/test_header.sh 10     # must pass before any timing is believed
scripts/gap_ab.sh 500         # old (3eaeaed) vs new vs FLATTEN vs PF_DELAY=8, 3 interleaved passes
scripts/mutate_header.sh      # re-run Mull; line numbers in accepted.md will have shifted
```

- `gap_ab.sh` needs a git checkout (it builds the old header with `git show`) and AVX-512. It
  pins to core 23.
- The scripts expect Clang 19, `mull-19` and GCC 16. `scripts/Dockerfile.clang` builds that
  toolchain. Locally, either run them inside that image or install the same versions.
- Every row must print `OK`, not `MISMATCH`, before its time counts.
- Layout alone has moved figures by 12% in this repo. Trust only differences that hold across
  all three passes.

## Open decisions for Matt

- **Keep the client-id move?** It depends on the A/B result and on what it does to match latency.
- **Make `mutate_header.sh` pass when every survivor is accepted?** Today it fails on any
  survivor, including the accepted ones. One way is to read `accepted.md`.
- **Record the price of the interface in `docs/findings.md`** once the gap is understood.
- **Parked from earlier sessions:** header size, Highway, and an order-id mapper.

## Gotchas learned this session

- Only cancels advance the deferred-merge ring (`pend_cursor_` moves in `cancel_located`), not
  amends. A test once assumed otherwise and failed.
- FuzzTest's CMake forces C++17. `CMakeLists.txt` patches it to 26; without the patch, Abseil
  fails to link.
- Clang must use GCC 16's libstdc++ (`--gcc-install-dir`), because GCC 14's lacks
  `start_lifetime_as_array`.
- Mull needs `--timeout 60000`, and the reporters are passed as separate `--reporters` flags.
- In zsh, unquoted variables do not word-split. Use `${=VAR}`.
- On a shared box, check `docker ps` before starting a run: runs share `/root/lob`.
