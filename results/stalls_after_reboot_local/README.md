# The 10M/s stalls, after a reboot (16 Dec 2026)

**After a reboot the stalls are all but gone: 1 of 240 runs, against 21 of 264 the night before.**
Same two programs, same load, same cores, same power profile. So something in the machine's state before
the reboot was behind most of them, not the engine or the compiler.

A stalled run has a maximum above 150 us, the rule used on 15 Dec (`../gcc162_local`, "The code: not settled").

| Program | 15 Dec, before | 16 Dec, after |
|---|---|---|
| 10 Dec code (2d7f4c0) | 3 of 108 | 0 of 120 |
| 15 Dec code | 18 of 156 | 1 of 120 |

- The one run left is a burst of 1000 at 175 us, where about 99 us is normal. The 15 Dec stalls were 179 to
  665 us, and most came at loads whose normal maximum is about 30 us.
- The machine: 20 minutes after boot, 48 GB available, no swap used, and no swapping, memory compaction or
  direct reclaim during the whole test (`run.log`). Before the reboot it had been up almost four days, and on
  15 Dec it had run out of memory at 21:06, before every test in the "before" column, with swap nearly full.

## What this does not show

- **Which part of the machine's state did it.** A reboot resets memory, swap, uptime and every open program at
  once. Running out of memory is the main suspect, not a proven cause.
- That they stay away. The rate moved a lot on 15 Dec (2 of 60, then 11 of 48, for one program), and runs
  close in time are not independent.
- Anything about 1M/s in bursts of 1000, which also stalled on 15 Dec and was not run here, or about the GCC
  16.2 build or the code since 15 Dec.

Next: fill memory on purpose until it swaps, free it, and run this again. If the stalls come back, that is
the cause.

`run.sh` ran it (10 passes, order alternated, 18:26 to 18:43), `summarise.py` counts the stalls (`summary.txt`),
`interrupts.log` has the interrupt counts on cores 1 to 3 between runs.
