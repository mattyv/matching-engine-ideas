import re,glob,statistics as st,sys
builds=['head','new','scan','avx2','gcc162']; engines=['rt16blk','classicblk']
def rows(path,engine):
    out={}; seen=False; key=None
    for line in open(path):
        m=re.match(r'\s*(all|add|cancel|amend|match|1|2-3|4-7|8-15|16-31|32-63|64\+)\s+n\s+(\d+) \| mean\s+([\d.]+) p50\s+([\d.]+) p90\s+([\d.]+) p99\s+([\d.]+) p99.9\s+([\d.]+) p99.99\s+([\d.]+) max\s+([\d.]+)',line)
        if m: out[m[1]]=dict(zip(['mean','p50','p90','p99','p999','p9999','max'],map(float,m.groups()[2:])))
        m=re.search(r'([\d.]+) M msg/s',line)
        if m: out['thr']={'ns':1000/float(m[1])}
    return out
def rng(v): return f'{min(v):7.1f}/{st.median(v):7.1f}/{max(v):7.1f}'
ok=sum('ALL OK' in open(f).read() for f in glob.glob('out/max_*.txt')+glob.glob('out/s10_*.txt')); print('replay OK',ok)
def data(kind,n): return {(b,e):[rows(f'out/{kind}_{b}_{e}_{i}.txt',e) for i in range(1,n+1)] for b in builds for e in engines}
def show(kind,n,keys):
    d=data(kind,n)
    for k,s in keys:
        print(f'\n[{kind}] {k} {s}  min/med/max')
        for e in engines:
            for b in builds:
                v=[r[k][s] for r in d[b,e]]; ref=[r[k][s] for r in d['new',e]]
                wins=sum(x<y for x,y in zip(v,ref)); lose=sum(x>y for x,y in zip(v,ref))
                print(f'  {e:10} {b:7} {rng(v)}  vs new {100*(st.median(v)/st.median(ref)-1):+6.1f}%  faster {wins} slower {lose} of {n}')
show('max',5,[('thr','ns'),('add','mean'),('cancel','mean'),('match','mean'),('16-31','mean'),('64+','mean')])
show('s10',3,[('all','p50'),('all','p99'),('all','p999'),('all','mean'),('match','p99')])
print('\n[lob synthetic] thr ns/msg med')
L={}
for mix in ['large','mixed']:
  for e in engines:
    for b in builds:
      v=[]
      for i in range(1,6):
        t=open(f'out/lob_{b}_{e}_{i}.txt').read(); assert 'MISMATCH' not in t
        sec=t.split(f'mix={mix}')[1]
        v.append(float(re.search(e+r'\s+thr ns/msg min\s+[\d.]+ med\s+([\d.]+)',sec)[1]))
      L[mix,e,b]=v
    for b in builds:
      v=L[mix,e,b]; r=L[mix,e,'new']; print(f'  {mix:6}{e:10} {b:7} {rng(v)} vs new {100*(st.median(v)/st.median(r)-1):+6.1f}% faster {sum(x<y for x,y in zip(v,r))} slower {sum(x>y for x,y in zip(v,r))} of 5')
