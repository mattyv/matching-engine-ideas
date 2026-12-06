import csv,sys,statistics as st
D=sys.argv[1]; P=int(sys.argv[2]); A=sys.argv[3] if len(sys.argv)>3 else 'after_rt16blk'; B=sys.argv[4] if len(sys.argv)>4 else 'before_rt16blk'
def get(f,p): return {(r['mix'],r['rate'],r['burst']):r for r in csv.DictReader(open(f'{D}/p{p}_{f}.csv'))}
bad=[(f,p) for f in (A,B) for p in range(1,P+1) for r in csv.DictReader(open(f'{D}/p{p}_{f}.csv')) if r['ok']!='1']
print('not ok:',bad)
keys=sorted(get(A,1).keys(),key=lambda k:(k[0],float(k[1]),int(k[2])))
print(f"{A} / {B}, per pass p50|p99 ratio; 'all<1' = faster in every pass")
for k in keys:
  r50=[float(get(A,p)[k]['p50'])/float(get(B,p)[k]['p50']) for p in range(1,P+1)]
  r99=[float(get(A,p)[k]['p99'])/float(get(B,p)[k]['p99']) for p in range(1,P+1)]
  tag=lambda xs:'all<1' if max(xs)<1 else ('all>1' if min(xs)>1 else 'mixed')
  print(f"{k[0]:5} {float(k[1])/1e6:g}M x{k[2]:<5} p50 med {st.median(r50):.2f} [{min(r50):.2f}-{max(r50):.2f}] {tag(r50):5} | p99 med {st.median(r99):.2f} [{min(r99):.2f}-{max(r99):.2f}] {tag(r99)}")
