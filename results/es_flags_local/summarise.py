# Copyright (c) 2026 Matt Varendorff. All rights reserved.
"""python3 summarise.py FOLDER: mean ns per message by build, min / median / max of seven passes."""
import csv, statistics, sys
for engine in ("rt16blk", "classicblk"):
    for build in ("o2", "o3", "o2_lto", "o3_lto", "o2_align", "o3_lto_align"):
        rows = [next(csv.DictReader(open(f"{sys.argv[1]}/raw/{build}_{engine}_{turn}.csv"))) for turn in range(1, 8)]
        parts = []
        for name in ("mean", "add_mean", "cancel_mean", "amend_mean", "match_mean"):
            values = sorted(float(row[name]) for row in rows)
            parts.append(f"{name} {values[0]:.1f}/{statistics.median(values):.1f}/{values[-1]:.1f}")
        print(f"{engine:11}{build:13}" + "  ".join(parts))
