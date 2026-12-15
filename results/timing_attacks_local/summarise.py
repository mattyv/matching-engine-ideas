import re,statistics as st,collections
d=collections.OrderedDict(); b=collections.OrderedDict()
for s in range(1,6):
    t=open(f'attack_{s}.txt').read()
    for m in re.finditer(r'\[(rt16|classic) / ((?:A|B)[^\]]+)\].*?\n\s+case\s+n=\d+ mean=([\d.]+) median=[\d.]+ p99=([\d.]+).*?\n\s+control n=\d+ mean=([\d.]+) median=[\d.]+ p99=([\d.]+)',t):
        d.setdefault((m[1],m[2]),[]).append(tuple(map(float,m.groups()[2:])))
    e=None
    for line in t.splitlines():
        m=re.match(r'\[(\w+) / B1\]',line); e=m[1] if m else e
        m=re.match(r'\s+(\d+)\*?\s+(\d+)/(\d+)\s+(\d+)/(\d+)\s+(\d+)/(\d+)',line)
        if m: b.setdefault((e,m[1]),[]).append([int(x)/1000 for x in m.groups()[1:]])
        m=re.search(r'three-login.*median=(\d+) max=(\d+)',line)
        if m: b.setdefault((e,'3x4095'),[]).append([int(x)/1000 for x in m.groups()])
for k,v in d.items():
    de=[x[0]-x[2] for x in v]; print(f'{k[0]:8}{k[1]:46} case {st.median(x[0] for x in v):6.1f} ctl {st.median(x[2] for x in v):6.1f} delta min/med/max {min(de):7.1f}/{st.median(de):7.1f}/{max(de):7.1f}  p99 {st.median(x[1] for x in v):6.0f} vs {st.median(x[3] for x in v):6.0f}')
for k,v in b.items(): print(k,[f'{min(c):.1f}/{st.median(c):.1f}/{max(c):.1f}' for c in zip(*v)])
