# Archive

The research phase that chose `rt16` (Nov to Dec 2026). Nothing here is built or maintained.
The engine moved forward header-only in `include/lob/`; see the top-level `CLAUDE.md`.

| Path | What |
|---|---|
| `bench/lob_bench.cpp` | The full research benchmark: ~65 bench-internal variants (classic, node32, bm16/bm256, rt16/rt8, ck8, merging, tail caches, prefetch wrappers) plus the header engines. Build: `g++-16 -O2 -march=native -std=c++26 -DNDEBUG -DLOB_WITH_HEADER -Iinclude archive/bench/lob_bench.cpp`. |
| `bench/history/` | lob_bench versions 1 to 5, for reproducing runs 1 to 5. |
| `bench/fill_sim.cpp`, `bench/bitmap_sim.cpp` | Occupancy models (no clock). |
| `bench/lob_gbench.cpp` | Google Benchmark front end. |
| `results/run1` to `run14` | VM (1 to 5), Threadripper 7965WX (6 to 11, 13, 14) and Xeon 6330 (12) runs. Index in `results/README.md`. |
| `results/*_local` | ThinkPad P14s Gen 6 (Zen 5) runs, 5 to 6 Dec 2026: Aeron end to end, amends, tickets, prefetch and branch-free experiments. |
| `docs/findings.md` | What every run showed, what was ruled out, what was corrected. **Read before re-proposing an old idea.** |
| `docs/design.md` | Byte-level layouts of every variant. |
| `docs/run*-report.html` | Published report bodies. |
| `docs/handover.md`, `docs/next-steps.md` | The research-phase plan and the 5 Dec handover. |
| `scripts/` | Run scripts for runs 7 to 14, bare-metal prep, perf wrapper, gap A/B. |
| `README_old.md` | The research-phase README. |
