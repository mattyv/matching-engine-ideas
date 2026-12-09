# Wide nodes: cost and behaviour (9 Dec 2026)

ThinkPad P14s Gen 6, core 2 isolated with tuna, performance profile, AC.
`lob_bench 500 amend=0.2 seed=1..5`, run interleaved per seed (`run.sh`). All runs OK.

- A: normal build, `wide=0`, rt16blk and classicblk.
- B: rt16 with every wide check compiled out (`nowide.diff`, scratch build, not in the repo), `wide=0`.
- C: normal build, `wide=0.01` (1% of adds and of matches sized 65,536-262,143 lots).

Result (min/median/max over seeds):
- A vs B: no difference holding in every seed. Throughput large 36.9 vs 36.8, mixed 40.8 vs 40.2
  (B ahead in 4 of 5 mixed seeds, not seed 1).
- C: rt16 throughput unchanged from A. Match mean rt16 85 vs classic 155-161 ns; match p99
  351 vs 451 (large), 411 vs 771 (mixed). rt16 memory 89 -> 102 MB; classic 160.
- Match numbers in C are not comparable to A: the match sizes differ.
