import sys, collections, re
per = {'ls_dmnd_fills_from_sys.local_l2':2000,'cycles':int(sys.argv[1]),'instructions':50000,'ls_dmnd_fills_from_sys.local_ccx':2000,'ls_dmnd_fills_from_sys.dram_io_near':1000}
rows=[]
for l in sys.stdin:
    p=l.split(None,5)
    if len(p)<6: continue
    comm,pid,t,ev,ip,sym=p
    if comm!='aeron_e2e': continue
    ev=re.sub(r'[/:].*','',ev)
    rows.append((int(pid),float(t.rstrip(':')),ev,sym.strip()))
start={}
for pid,t,ev,sym in rows:
    if 'block_poll' in sym and pid not in start: start[pid]=t
def cat(sym):
    if 'block_poll' in sym or 'matcher_main' in sym or 'resource_poll' in sym: return 'spin'
    if sym.startswith('0xffff') or '[k]' in sym or 'unknown' in sym: return 'kernel'
    return 'work'
tot=collections.Counter(); bysym=collections.Counter()
for pid,t,ev,sym in rows:
    if pid not in start or t<start[pid]: continue
    c=cat(sym); tot[(c,ev)]+=per[ev]
    if c=='work': bysym[(ev,re.sub(r'<.*','',sym.split('(')[0])[:60] if 'lambda' not in sym else 'process-lambda')]+=per[ev]
N=4e6  # 2 mixes x 2M timed
print(f"{'':8}"+''.join(f'{e.split(".")[-1]:>14}' for e in per))
for c in ['work','spin','kernel']:
    print(f'{c:8}'+''.join(f'{tot[(c,e)]/N:14.2f}' for e in per))
print('work by symbol (per msg):')
syms=sorted({s for e,s in bysym}, key=lambda s:-bysym[('cycles',s)])
for s in syms[:12]:
    print(f'  {s:60}'+''.join(f'{bysym[(e,s)]/N:10.2f}' for e in per))
