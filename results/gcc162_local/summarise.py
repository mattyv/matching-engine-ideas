"""Prints min/median/max over the five passes, and in how many passes one side was lower."""
import csv, pathlib, re, statistics
here = pathlib.Path(__file__).parent
texts = {path.stem: path.read_text() for path in here.glob('replay_*.txt')}
print('replay runs OK:', sum('ALL OK' in text for text in texts.values()), 'of', len(texts),
      '| distinct fill hashes:', len({re.search(r'fill stream: (.*)', text)[1] for text in texts.values()}))
def spread(values): return f'{min(values):8.1f}/{statistics.median(values):8.1f}/{max(values):8.1f}'
for engine in ('rt16blk', 'classicblk'):
    for kind in ('loop', 'add', 'cancel', 'amend', 'match', '16-31', '64+'):
        found = {}
        for build in ('snapshot', 'gcc162'):
            pattern = r'([\d.]+) M msg/s' if kind == 'loop' else r'(?m)^\s+' + re.escape(kind) + r'\s+n\s+\d+ \| mean\s+([\d.]+)'
            values = [float(re.search(pattern, texts[f'replay_{build}_{engine}_{index}'])[1]) for index in range(1, 6)]
            found[build] = [1000 / value for value in values] if kind == 'loop' else values
        lower = sum(new < old for new, old in zip(found['gcc162'], found['snapshot']))
        print(f"{engine:10} {kind:6} snapshot {spread(found['snapshot'])}  gcc16.2 {spread(found['gcc162'])}  16.2 faster in {lower} of 5")

passes = [{(row['mix'], int(row['rate']), int(row['burst']), row['variant']): row
           for row in csv.DictReader((here / f'aeron_{index}.csv').open())} for index in range(1, 6)]
print('\nAeron, ns: rt16 then classic; "rt16 lower" counts passes')
for mix, rate, burst in sorted({key[:3] for key in passes[0]}):
    for column in ('p50', 'p99', 'p999', 'p9999', 'max', 'match_p99'):
        ours, baseline = ([float(result[mix, rate, burst, variant][column]) for result in passes]
                          for variant in ('rt16blk', 'classicblk'))
        lower = sum(left < right for left, right in zip(ours, baseline))
        print(f'{mix:6} {rate // 1000000:3}M burst {burst:5} {column:9} {spread(ours)}   {spread(baseline)}   rt16 lower {lower} of 5')
