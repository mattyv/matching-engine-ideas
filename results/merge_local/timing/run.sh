#!/bin/bash
set -u
S=/tmp/claude-1000/s/036148300217/scratchpad/mergetune
cd /home/matt/Code/matching-engine-ideas
trap 'sudo -n /usr/bin/tuna include -c 2,14; powerswitch --performance off --restore-auto >/dev/null; echo "restored $(date +%T)" >> $S/run.log' EXIT
powerswitch --performance on >/dev/null
cat /sys/firmware/acpi/platform_profile >> $S/run.log
sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
sleep 2
ORDS=("cur t8 t8p off" "t8 t8p off cur" "t8p off cur t8" "off cur t8 t8p" "cur t8p t8 off")
bin() { case $1 in cur) echo build/lob_bench;; t8) echo build/lob_bench_t8;; t8p) echo build/lob_bench_t8p;; off) echo build/lob_bench_nomerge;; esac; }
for seed in 1 2 3 4 5; do
  for v in ${ORDS[$((seed-1))]}; do
    L=rt16blk; [ $v = cur ] && L=rt16blk,classicblk
    taskset -c 2 $(bin $v) 500 amend=0.2 seed=$seed only=$L csv=$S/${v}_$seed.csv > $S/${v}_$seed.txt 2>&1
  done
  echo "seed $seed $(date +%T)" >> $S/run.log
done
echo done >> $S/run.log
