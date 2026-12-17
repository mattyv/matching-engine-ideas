Why rt16 is slower at -O3 or with -flto than at -O2 (16 Dec 2026, commit 3ec90f2). Everything here can be rerun.

Cause: include/lob/rt/engine.hpp line 823, in process()'s look-ahead: "const u32 tail_node = tail != nil ? tail : 0U;"
compiles to a conditional move in the -O2 replay_bench and to a jump in the -O3, -O2 -flto and -O3 -flto ones.

src_orig/    the source as measured (copy of build/es_flags_laptop/src)
src_fix/     that line as arithmetic, both engines (fix.diff; the comment was reworded after the binaries were measured)
src_branch/  that line forced to be a jump with an empty asm statement, both engines (branch.diff)

Laptop (perf, CPU 2):
  build_laptop.sh SRC LEVEL        one build into bin/ (GCC 16.2, compact cores)
  bisect_laptop.sh BASE FLAGS TAG  build src_orig with extra flags, print window-only counters
  tools/window_shim.c, wstat.sh, wrecord.sh   perf over the timed window only, binary unchanged (LD_PRELOAD)
  tools/lbr.py                     mispredicted taken branches per message from branch-stack samples
  tools/ibs.py, annot.py           tried; IBS is throttled to too few samples, annot.py suffers skid past rdtsc
  time_laptop.sh, summarise_laptop.py   ns timing, 5 passes (the profile went from performance to balanced during pass 2,
                                   changed by something else; see raw_laptop_run.log)
  results_laptop_counters.txt      cycles, mispredicts, dispatched and retired ops per message, 3 passes
  results_laptop_lbr.txt           the jump by address, before and after
  results_bisect_*.txt, results_probe_lto.txt   which compiler options make the jump

Box (timing, CPU 4): box/run_box.sh and summarise_box.py; results in box_results/ (summary.txt, run.log, raw_replay,
raw_lob, check). On the box the same files are in ~/code/matching-engine-ideas/build/fable_o3.
