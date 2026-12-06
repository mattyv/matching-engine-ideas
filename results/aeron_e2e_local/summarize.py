#!/usr/bin/env python3
# Median (min-max) across passes of p50/p99/p99.9: in-process vs Aeron, per mix.
import csv, glob, statistics as st, collections
d = 'results/aeron_e2e_local/'
rows = collections.defaultdict(lambda: collections.defaultdict(list))
ok = collections.defaultdict(lambda: True)
bp = collections.Counter(); mb = collections.defaultdict(int)
for tr, pat in (('inproc', 'pass*_inproc.csv.load.csv'), ('aeron', 'pass*_e2e.csv')):
    for f in sorted(glob.glob(d + pat)):
        for r in csv.DictReader(open(f)):
            k = (r['mix'], r['variant'], int(float(r['rate'])), int(r['burst']), tr)
            for m in ('p50', 'p99', 'p999'): rows[k][m].append(float(r[m]))
            if r['ok'] != '1': ok[k] = False
            if tr == 'aeron':
                bp[k] += int(r['backpressure']) + int(r['admin_action']) + int(r['pad_blocks']) + int(r['bad_frames'])
                mb[k] = max(mb[k], int(r['max_block']))
f = lambda v: f"{st.median(v):.0f} ({min(v):.0f}-{max(v):.0f})"
for mix in ('large', 'mixed'):
    print(f"\n## {mix}: p50 / p99 / p99.9 ns, median (min-max) over passes\n")
    print("| engine | rate | burst | in-process p50 | Aeron p50 | in-process p99 | Aeron p99 | in-process p99.9 | Aeron p99.9 | OK (ip/aeron) | maxblk | bp+admin+pad+bad |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")
    for e in ('classic+pfc', 'classicm+pfc', 'rt16td+pfc', 'rt16blk'):
        for rate in (1000000, 10000000):
            for b in (1, 100, 1000):
                a = (mix, e, rate, b, 'inproc'); c = (mix, e, rate, b, 'aeron')
                if a not in rows: continue
                print(f"| {e} | {rate//1000000}M | {b} | " + " | ".join(
                    f(rows[x][m]) for m in ('p50', 'p99', 'p999') for x in (a, c)) +
                    f" | {'OK' if ok[a] else 'MISMATCH'}/{'OK' if ok[c] else 'MISMATCH'} | {mb[c]} | {bp[c]} |")
