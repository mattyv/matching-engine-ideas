"""Counts stalled runs (p99.9 above 100 us) per build, then compares p50 and p99 between the builds."""
import csv, pathlib, statistics
here = pathlib.Path(__file__).parent
rows = {(build, index): list(csv.DictReader((here / f'stalls_{build}_{index}.csv').open()))
        for build in ('snapshot', 'gcc162') for index in range(1, 6)}
print('not OK:', sum(row['ok'] != '1' for group in rows.values() for row in group))
for build in ('snapshot', 'gcc162'):
    for rate, burst in ((1, 1), (1, 100), (1, 1000), (10, 1), (10, 100), (10, 1000)):
        chosen = [(index, row) for (name, index), group in rows.items() if name == build for row in group
                  if int(row['rate']) == rate * 1000000 and int(row['burst']) == burst]
        stalled = [(index, row) for index, row in chosen if float(row['p999']) > 100000]
        print(f"{build:8} {rate:2}M burst {burst:4}: {len(stalled):2} of {len(chosen)} stalled",
              ' '.join(f"p{index}:{row['variant'][:4]}/{row['mix'][0]}:{float(row['p999'])/1000:.0f}us" for index, row in stalled))
for mix in ('mixed', 'large'):
    for rate, burst in ((1, 1), (10, 1), (10, 100), (10, 1000)):
        for variant in ('rt16blk', 'classicblk'):
            line = f'{mix:5} {rate:2}M {burst:4} {variant:10}'
            for column in ('p50', 'p99', 'p999', 'max'):
                values = {build: [float(row[column]) for index in range(1, 6) for row in rows[build, index]
                                  if (row['mix'], int(row['rate']), int(row['burst']), row['variant']) == (mix, rate * 1000000, burst, variant)]
                          for build in ('snapshot', 'gcc162')}
                lower = sum(new < old for new, old in zip(values['gcc162'], values['snapshot']))
                line += f" | {column} {statistics.median(values['snapshot']):8.0f} {statistics.median(values['gcc162']):8.0f} ({lower}/5)"
            print(line)
