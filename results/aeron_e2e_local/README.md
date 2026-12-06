# Aeron end-to-end inbound latency, local machine (5 Dec 2026)

Arrival-to-completion latency with the queue made real: a producer process publishes into an Aeron
IPC stream at each message's arrival tick, the matcher process block-polls it. Compared with the
in-process load test (`load=`/`burst=`) of the same four variants. 500 books, 10,000 per book,
2,000,000 timed messages, large and mixed sizes, 3 passes, ThinkPad P14s (AC, `performance` profile).

Build:
    PATH=<gcc16 dir>:$PATH taskset -c 4-11,16-23 make e2e
    taskset -c 4-11,16-23 g++ -O2 -march=native -std=c++26 -DNDEBUG -DLOB_WITH_HEADER -Iinclude bench/lob_bench.cpp -o build/lob_bench_hdr
Link: `libaeron_static.a -lpthread -ldl -lm -lrt` (nothing else needed).

Run (everything): `taskset -c 0-23 results/aeron_e2e_local/run.sh` (isolates CPUs 1-3,13-15 with tuna, always includes them after).
Each pass runs
    scripts/e2e_run.sh /dev/shm/aeron-e2e-N 500 load=1M,10M burst=1,100,1000 only=classic+pfc,classicm+pfc,rt16td+pfc,rt16blk csv=results/aeron_e2e_local/passN_e2e.csv
    taskset -c 2 ./build/lob_bench_hdr 500 load=1M,10M burst=1,100,1000 only=<same> csv=results/aeron_e2e_local/passN_inproc.csv
Summary: `python3 -I results/aeron_e2e_local/summarize.py > summary.md`.

Setup: media driver `taskset -c 5 aeronmd`, fresh AERON_DIR per pass, SHARED threading, log buffers
pre-touched (AERON_PRE_TOUCH_MAPPED_MEMORY). Matcher on CPU 2, producer on CPU 3, the two clients'
conductor threads on CPUs 6 and 7, the parent on CPU 8. Channel `aeron:ipc?term-length=256m`, exclusive
publication, `try_claim`, reserved value = arrival tick. Matcher uses `aeron_subscription_block_poll`
with a 4096-byte limit (64 frames). The log mappings are populated (`MADV_POPULATE_*`) and the result
arrays too, so there are no page faults in the timed loop (minflt columns are 0). TSC assumed
invariant and synchronised across cores. Files: `pass*_e2e.txt/.csv` (raw, Aeron), `pass*_inproc.txt`,
`pass*_inproc.csv.load.csv` (raw, in-process), `summary.md`, `run.log`.
