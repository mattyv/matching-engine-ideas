#!/bin/bash
# rt16td+pfc vs rt16tdk+pfc (same engine + header-style tickets) vs rt16blk.
# Aeron e2e and in-process, 3 interleaved passes. Isolates 1-3,13-15, always gives them back.
set -u
OUT=results/tk_local
ENG=rt16td+pfc,rt16tdk+pfc,rt16blk
ARGS="500 load=1M,10M burst=1,100,1000"
trap 'sudo -n /usr/bin/tuna include -c 1-3,13-15; echo included >> $OUT/run.log' EXIT
cat /sys/firmware/acpi/platform_profile /sys/class/power_supply/AC*/online >> $OUT/run.log
sudo -n /usr/bin/tuna isolate -c 1-3,13-15 || exit 1
sleep 3
for pass in 1 2 3; do
  for e in ${ENG//,/ }; do
    t=${e//+/_}
    echo "pass $pass $e e2e $(date +%T)" >> $OUT/run.log
    scripts/e2e_run.sh /dev/shm/aeron-tk-$pass-$t $ARGS only=$e csv=$OUT/p${pass}_${t}_e2e.csv > $OUT/p${pass}_${t}_e2e.txt 2>&1
  done
  echo "pass $pass inproc $(date +%T)" >> $OUT/run.log
  taskset -c 2 ./build/lob_bench_hdr $ARGS only=$ENG csv=$OUT/p${pass}_inproc.csv > $OUT/p${pass}_inproc.txt 2>&1
done
echo done >> $OUT/run.log
