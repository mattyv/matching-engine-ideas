#!/bin/bash
# Run from the repo root. Three passes; in each, the Aeron end-to-end run then the in-process load test.
# Isolates CPUs 1-3,13-15 with tuna and always gives them back.
set -u
OUT=results/aeron_e2e_local
ENG=classic+pfc,classicm+pfc,rt16td+pfc,rt16blk
ARGS="500 load=1M,10M burst=1,100,1000"
cleanup() { sudo -n /usr/bin/tuna include -c 1-3,13-15; echo "included" >> $OUT/run.log; }
trap cleanup EXIT
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
python3 - <<'P' | tee -a $OUT/run.log
import glob
def p(s):
    r=set()
    for x in s.split(','):
        a,_,b=x.partition('-'); r.update(range(int(a),int(b or a)+1))
    return r
B={1,2,3,13,14,15}; u=k=0; names=set()
for f in glob.glob('/proc/[0-9]*/task/[0-9]*/status'):
    try:
        d=dict(l.split(':',1) for l in open(f) if ':' in l); a=p(d['Cpus_allowed_list'].strip())
        kern=open('/proc/'+f.split('/')[2]+'/cmdline','rb').read()==b''
    except Exception: continue
    if a&B and not a<=B:
        if kern: k+=1
        else: u+=1; names.add(d['Name'].strip())
print(f'user threads still allowed on isolated set: {u} {sorted(names)[:8]}  (kernel threads: {k})')
P
for pass in 1 2 3; do
  echo "pass $pass e2e start $(date +%T)" >> $OUT/run.log
  scripts/e2e_run.sh /dev/shm/aeron-e2e-$pass $ARGS only=$ENG csv=$OUT/pass${pass}_e2e.csv > $OUT/pass${pass}_e2e.txt 2>&1
  echo "pass $pass inproc start $(date +%T)" >> $OUT/run.log
  taskset -c 2 ./build/lob_bench_hdr $ARGS only=$ENG csv=$OUT/pass${pass}_inproc.csv > $OUT/pass${pass}_inproc.txt 2>&1
  echo "pass $pass done $(date +%T)" >> $OUT/run.log
done
