#!/usr/bin/env python3
"""Summary of run.sh: min / median / max over passes, and whether each gap holds in every pass."""
import csv, pathlib, statistics, sys
HERE = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(__file__).parent  # the results folder
ENGINES = ("rt16blk", "rt32blk", "classicblk")
def rows(path): return list(csv.DictReader(open(path))) if path.exists() else []
values = {}  # (test, measure) -> engine -> pass -> value
def put(test, measure, engine, turn, value):
    values.setdefault((test, measure), {}).setdefault(engine, {})[turn] = float(value)
for engine in ENGINES:
    for turn in range(1, 6):
        es = HERE / "raw" / f"es_{engine}_{turn}"
        for row in rows(es.with_suffix(".csv")):
            for name in ("mean", "p50", "p99", "add_mean", "cancel_mean", "amend_mean", "match_mean", "match_p99"): put("es", name, engine, turn, row[name])
        for row in rows(pathlib.Path(f"{es}.csv.bins.csv")):
            if row["group"].startswith("swept"): put("es", row["group"] + " mean", engine, turn, row["mean"])
        for load in ("small", "big"):
            for row in rows(HERE / "raw" / f"{load}_{engine}_{turn}.csv"):
                assert row["ok"] in ("1", "OK", "true"), row
                for name in ("thr_med", "lat_mean", "add_mean", "cancel_mean", "amend_mean", "match_mean", "match_p50", "match_p99", "mb"): put(f"{load} {row['mix']}", name, engine, turn, row[name])
def verdict(left, right):
    turns = left.keys() & right.keys()
    signs = {(left[turn] > right[turn]) - (left[turn] < right[turn]) for turn in turns}
    return {1: "slower", -1: "faster", 0: "same"}[signs.pop()] if len(signs) == 1 else "mixed"
print(f"{'test':12}{'measure':18}" + "".join(f"{engine:>27}" for engine in ENGINES) + "   rt16 vs classic   rt32 vs rt16   rt32 vs classic")
for (test, measure), engines in values.items():
    if len(engines) < 3: continue
    cells = "".join(f"{min(engines[e].values()):9.1f}{statistics.median(engines[e].values()):9.1f}{max(engines[e].values()):9.1f}" for e in ENGINES)
    print(f"{test:12}{measure:18}{cells}   {verdict(engines['rt16blk'], engines['classicblk']):16}  {verdict(engines['rt32blk'], engines['rt16blk']):14} {verdict(engines['rt32blk'], engines['classicblk'])}  (n={min(map(len, engines.values()))})")
