# Ticket generations + owner in the row: before/after (7-8 Dec 2026)

old = 5f1baae. new = generation in the handle (`loc_` entry 4 -> 8 bytes, live check on cancel and
amend), `{ticket, owner}` row, fills report the ticket. inl = new with `cancel()` forced inline
(`[[gnu::always_inline]]`; without it GCC stopped inlining cancel once it gained the live check).
The committed code is inl. All runs: 500 books, amend=0.2, CPUs 1-3,13-15 isolated, matcher on 2.
Run 1 (run.sh): old vs new. Run 2 (run2.sh): old vs new vs inl, order rotated. All variants OK.

In-process, rt16blk, mixed, mean ns, seeds 0/1/2 (run 2), old -> inl:
  add      33.5/33.5/33.4 -> 32.7/32.8/32.0     (about -1)
  cancel  147.7/147.5/145.1 -> 150.5/151.8/148.2 (about +3, every seed)
  amend   162.9/163.3/160.1 -> 164.8/166.4/163.1 (+2 to +3)
  match 1, 2-3, 4-7, 8+: no consistent change (8+: 498/506/490 -> 498/512/484)
Aeron, rt16blk, inl/old over 5 passes: bursts of 100 at 1M and 10M within 0.99-1.04 at p50/p99.
  10M single is noisy: one pass spiked to 17-21 us p99 for old and inl alike, one new pass failed
  to run (ok=0). Normal passes: p99 old 1983-2144 ns, inl 2004-2254 ns.
Counters, whole run (seed 0, rt16blk; includes workload and reference): instructions old 97.8G,
  new 100.3G, inl 94.5G; DRAM demand fills old 472M, new 562M, inl 490M (+4%: the doubled table).
classicblk got 5-20% faster old -> new (add -5 ns, matches -6 to -12 ns, Aeron p50 0.77-0.94),
  with 9% fewer instructions; not traced. rt16's lead over classic is smaller than in
  results/classicblk_local.
Verdict (Matt, 8 Dec): accept about +3 ns (2%) on rt16 cancel/amend as the cost of refusing stale
  handles.
