# Copyright (c) 2026 Matt Varendorff. All rights reserved.
"""Counts stalls and gives the percentiles of the stall test: python3 summarise.py > summary.txt

A stall is a run whose slowest message took more than 150 us, the same line as in
results/stalls_after_reboot_local. A run is one engine, size mix, rate and burst in one pass.
"""
import csv
import glob
import statistics
from collections import defaultdict

STALL_NS = 150_000
groups = defaultdict(list)
for path in sorted(glob.glob("raw/pass_*.csv")):
    for row in csv.DictReader(open(path)):
        groups[int(row["rate"]), int(row["burst"]), row["mix"], row["variant"]].append(row)

rows = [row for group in groups.values() for row in group]
bad = [row for row in rows if row["ok"] != "1"]
print(f"{len(rows)} runs, {len(bad)} not ok; times in ns, median of the passes, worst = the slowest message of any pass\n")
print(f"{'rate':>9} {'burst':>5} {'mix':6} {'engine':11} {'runs':>4} {'stalls':>6} {'p50':>8} {'p99':>8} {'p99.9':>8} {'p99.99':>8} {'max':>8} {'worst':>8}")
for (rate, burst, mix, variant), group in sorted(groups.items()):
    middle = [statistics.median(float(row[name]) for row in group) for name in ("p50", "p99", "p999", "p9999", "max")]
    worst = max(float(row["max"]) for row in group)
    stalls = sum(float(row["max"]) > STALL_NS for row in group)
    print(f"{rate:>9} {burst:>5} {mix:6} {variant:11} {len(group):>4} {stalls:>6} " + " ".join(f"{value:8.0f}" for value in middle) + f" {worst:8.0f}")
print("\nPasses in which rt16 is below classic:")
for rate, burst, mix in sorted({key[:3] for key in groups}):
    rt16, classic = groups[rate, burst, mix, "rt16blk"], groups[rate, burst, mix, "classicblk"]
    print(f"{rate:>9} {burst:>5} {mix:6} " + "  ".join(
        f"{name} {sum(float(a[name]) < float(b[name]) for a, b in zip(rt16, classic))}/{len(rt16)}" for name in ("p50", "p99", "p999", "max")))
