import csv,glob,collections
D='results/amend_local'; V=['classic+pfc','classicm+pfc','rt16td+pfc','rt16tdk+pfc','rt16blk']
d=collections.defaultdict(list)
for f in glob.glob(f'{D}/p*_e2e.csv')+glob.glob(f'{D}/p*_inproc.csv.load.csv'):
    tr='aeron' if f.endswith('_e2e.csv') else 'inproc'
    for r in csv.DictReader(open(f)):
        if r.get('ok','1') not in ('1','OK','ok'): print('NOT OK',f,r['variant'])
        d[(tr,r['mix'],r['rate'],r['burst'],r['variant'])].append(r)
def med(rs,k):
    xs=sorted(float(r[k])/1000 for r in rs)
    return f'{xs[len(xs)//2]:.2f}' + (f' [{xs[0]:.2f}-{xs[-1]:.2f}]' if len(xs)>1 else '')
print('# amend=0.2, 500 books: latency in µs, median [min-max] of passes')
print('\nAll rows OK against the reference unless a NOT OK line appears above.')
for tr in ['aeron','inproc']:
  for mix in ['mixed','large']:
    for k in ['p50','p99','p999','amend_p50','amend_p99','amend_p999']:
        print(f'\n### {tr}, {mix} sizes, {k}\n\n| rate | burst | '+' | '.join(V)+' |\n|---|---|'+'---|'*len(V))
        keys=sorted({(a[2],a[3]) for a in d if a[0]==tr and a[1]==mix},key=lambda x:(float(x[0]),int(x[1])))
        for rate,b in keys:
            row=[med(d[(tr,mix,rate,b,v)],k) if d[(tr,mix,rate,b,v)] else '-' for v in V]
            print(f'| {float(rate)/1e6:g}M | {b} | '+' | '.join(row)+' |')
