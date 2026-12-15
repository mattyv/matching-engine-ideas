# Best-price search, AVX2, GCC 16.2 (15 Dec 2026)

Five builds of both engines, interleaved, on isolated core 2, `performance` profile, AC power.
ES replay 5 Nov 2026, 15:50-16:05 UTC (1.83M requests); `summary.txt` has min/median/max and how
many passes agree. `max_*` back to back (5 passes), `s10_*` ten times real speed (3 passes),
`lob_*` the synthetic workload, 500 books (5 seeds).

| Build | rt16 ns/msg | classic ns/msg |
|---|---|---|
| `head` (2d7f4c0) | 27.9 | 20.0 |
| `new`: remembered best price and layered bitmap | 22.7 | 20.5 |
| `scan`: new tree, old search | 29.2 | 21.8 |
| `avx2`: new tree, AVX-512 off | 22.6 | 20.5 |
| `gcc162`: new tree, GCC 16.2 instead of Ubuntu's 22 March snapshot | 23.2 | 18.4 |

- The new search makes rt16 19% faster than `head` on real data, in every pass: the book there has
  4,096 levels per side, and the old search walked about 32 empty words per add. On the synthetic
  workload (128 levels) rt16 is unchanged and classic about 4% slower.
- Classic's cancels cost more with the new search (14.8 to 19.8 ns).
- Sweeps of 64+ orders: rt16 336 ns, classic 619.
- AVX2 against AVX-512: no difference that holds across passes.
- GCC 16.2 makes classic 10% faster (every pass) and rt16 about 2% slower (4 of 5). Not explained.

`analyse.py` expects the `.txt` files in a folder called `out/`.
