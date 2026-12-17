# The -O3 slowdown on the laptop (16 Dec 2026)

`raw/` and `summary.txt`: the ES replay built at -O2, -O3, -O2 with LTO and -O3 with LTO, before the fix.
`lookahead_fix/`: the cause and the fix, with hardware counters (start with its `README.txt`). Passes 2-5 of the timing
there ran on the `balanced` power profile, because something switched it mid-run; the perf box's passes
(`results/dell_local/lookahead_fix`) are the ones to quote.
