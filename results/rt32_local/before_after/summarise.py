#!/usr/bin/env python3
"""Before against now: median of 5 passes, the change, and in how many passes `now` was slower."""
import csv, pathlib, statistics
HERE = pathlib.Path(__file__).parent
def load(path): return list(csv.DictReader(open(path)))
values = {}
for engine in ("rt16blk", "classicblk"):
    for tree in ("before", "now"):
        for turn in range(1, 6):
            def put(test, measure, value): values.setdefault((engine, test, measure), {}).setdefault(tree, []).append(float(value))
            stem = f"{tree}_{engine}_{turn}.csv"
            for row in load(HERE / f"es_{stem}"):
                for name in ("mean", "p99", "add_mean", "cancel_mean", "amend_mean", "match_mean"): put("es", name, row[name])
            for row in load(HERE / f"es_{stem}.bins.csv"):
                if row["group"].startswith("swept"): put("es", row["group"], row["mean"])
            for row in load(HERE / f"gen_{stem}"):
                for name in ("thr_med", "lat_mean", "add_mean", "cancel_mean", "amend_mean", "match_mean", "match_p99", "mb"): put("gen " + row["mix"], name, row[name])
print(f"{'engine':11}{'test':10}{'measure':14}{'before':>9}{'now':>9}{'change':>9}  now slower in")
for (engine, test, measure), trees in values.items():
    before, now = (statistics.median(trees[tree]) for tree in ("before", "now"))
    slower = sum(new > old for old, new in zip(trees["before"], trees["now"]))
    print(f"{engine:11}{test:10}{measure:14}{before:9.1f}{now:9.1f}{100 * (now / before - 1):+8.1f}%  {slower} of 5")
