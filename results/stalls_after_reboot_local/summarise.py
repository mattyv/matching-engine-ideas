# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Counts stalled runs (maximum above 150 us, the rule used for the 15 Dec old-against-new test) in this folder
# and, for comparison, in the two 15 Dec folders given on the command line.
import csv, glob, os, re, statistics, sys
for folder in [os.path.dirname(os.path.abspath(__file__))] + sys.argv[1:]:
    print(folder.split('matching-engine-ideas/')[-1])
    for code in ('old', 'new', 'newshort'):
        rows = []
        for path in sorted(glob.glob(f'{folder}/{code}_*.csv')):
            batch = int(re.search(r'_(\d+)\.csv', path)[1])
            rows += [(batch, row) for row in csv.DictReader(open(path)) if float(row['rate']) == 1e7]
        if not rows:
            continue
        stalled = [(batch, row) for batch, row in rows if float(row['max']) > 150000]
        print(f"  {code}: {len(stalled)} of {len(rows)} stalled; not OK: {sum(row['ok'] != '1' for _, row in rows)}; "
              f"p99.9 above 100 us: {sum(float(row['p999']) > 100000 for _, row in rows)}")
        for burst in ('1', '100', '1000'):
            maxima = sorted(float(row['max']) / 1000 for _, row in rows if row['burst'] == burst)
            print(f"    burst {burst:>4}: maximum us, median {statistics.median(maxima):.0f}, largest {maxima[-3:]}")
        for batch, row in stalled:
            print(f"    stall: pass {batch} {row['mix']} {row['variant']} burst {row['burst']} max {float(row['max'])/1000:.0f} us "
                  f"p99.9 {float(row['p999'])/1000:.0f} turn {row['turn']} faults {row['matcher_minflt']}/{row['producer_minflt']} backpressure {row['backpressure']}")
