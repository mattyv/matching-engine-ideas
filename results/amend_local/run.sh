#!/bin/bash
# AMEND workload (amend=0.2): classic+pfc, classicm+pfc, rt16td+pfc, rt16tdk+pfc, rt16blk.
# Aeron e2e per engine and in-process, 3 interleaved passes. Isolates 1-3,13-15, always gives them back.
set -u
OUT=results/amend_local
ENG=classic+pfc,classicm+pfc,rt16td+pfc,rt16tdk+pfc,rt16blk
ARGS="500 load=1M,10M burst=1,100,1000 amend=0.2"
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
python3 -c "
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
print(f'user threads still allowed on 1-3,13-15: {u} {sorted(names)[:8]}  (kernel threads: {k})')
" >> $OUT/run.log
for pass in 1 2 3; do
  for e in ${ENG//,/ }; do
    t=${e//+/_}
    echo "pass $pass $e e2e $(date +%T)" >> $OUT/run.log
    scripts/e2e_run.sh /dev/shm/aeron-am-$pass-$t $ARGS only=$e csv=$OUT/p${pass}_${t}_e2e.csv > $OUT/p${pass}_${t}_e2e.txt 2>&1
  done
  echo "pass $pass inproc $(date +%T)" >> $OUT/run.log
  taskset -c 2 ./build/lob_bench_hdr $ARGS only=$ENG csv=$OUT/p${pass}_inproc.csv > $OUT/p${pass}_inproc.txt 2>&1
done
echo done >> $OUT/run.log
