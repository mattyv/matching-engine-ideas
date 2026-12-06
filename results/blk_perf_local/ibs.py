import sys,collections,re
base=int(sys.argv[1],16); start={}; rows=[]
for l in sys.stdin:
    p=l.split(None,6)
    if len(p)<7 or p[0]!='aeron_e2e': continue
    pid,t,addr,rest=p[1],float(p[2].rstrip(':')),p[4],l
    m=re.search(r'\|LVL ([^|]*)\|.*?\s([0-9a-f]{6,})\s+(\S.*)$',l)
    if not m: continue
    lvl,ip,sym=m.group(1).strip(),m.group(2),m.group(3)
    if 'on_block' in sym and pid not in start: start[pid]=t
    rows.append((pid,t,addr,lvl,ip,sym))
c=collections.Counter(); lv=collections.Counter(); n=0
for pid,t,addr,lvl,ip,sym in rows:
    if pid not in start or t<start[pid]: continue
    if ip.startswith('ffff'): continue
    k='spin' if ('block_poll' in sym or 'matcher_main' in sym or 'resource_poll' in sym) else 'work'
    lv[(k,lvl)]+=1
    if k=='work': c[(int(ip,16)-base+0x4000, lvl, re.sub(r'<.*','',sym)[:40] if 'lambda(unsigned long)' not in sym else 'process-lambda')]+=1
for k,v in sorted(lv.items(),key=lambda x:-x[1])[:10]: print(' ',k,v)
print(' top work IPs:')
for (a,l,s),v in sorted(c.items(),key=lambda x:-x[1])[:12]: print(f'   {a:x} {v:4} {l:28} {s}')
