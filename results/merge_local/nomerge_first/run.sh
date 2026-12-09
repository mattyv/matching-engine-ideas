#!/bin/bash
set -u
S=/tmp/claude-1000/s/036148300217/scratchpad/nomerge
PERF="sudo -n -u matt -g perf_users /usr/local/lib/perf-users/perf"
cd /home/matt/Code/matching-engine-ideas
trap 'sudo -n /usr/bin/tuna include -c 2,14; powerswitch --performance off --restore-auto >/dev/null; echo "restored $(date +%T)" >> $S/run.log' EXIT
powerswitch --performance on >/dev/null
cat /sys/firmware/acpi/platform_profile >> $S/run.log
sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
sleep 2
for seed in 1 2 3 4 5; do
  if [ $((seed % 2)) = 1 ]; then
    taskset -c 2 build/lob_bench 500 amend=0.2 seed=$seed only=rt16blk,classicblk csv=$S/N_$seed.csv > $S/N_$seed.txt 2>&1
    taskset -c 2 build/lob_bench_nomerge 500 amend=0.2 seed=$seed only=rt16blk csv=$S/M_$seed.csv > $S/M_$seed.txt 2>&1
  else
    taskset -c 2 build/lob_bench_nomerge 500 amend=0.2 seed=$seed only=rt16blk csv=$S/M_$seed.csv > $S/M_$seed.txt 2>&1
    taskset -c 2 build/lob_bench 500 amend=0.2 seed=$seed only=rt16blk,classicblk csv=$S/N_$seed.csv > $S/N_$seed.txt 2>&1
  fi
  echo "seed $seed $(date +%T)" >> $S/run.log
done
for v in noop classicblk rt16blk; do
  $PERF stat -x, -e instructions,cycles -o $S/stat_$v.txt -- taskset -c 2 build/lob_bench 500 amend=0.2 seed=1 only=$v csv=$S/st_$v.csv > $S/st_$v.txt 2>&1
done
$PERF stat -x, -e instructions,cycles -o $S/stat_nomerge.txt -- taskset -c 2 build/lob_bench_nomerge 500 amend=0.2 seed=1 only=rt16blk csv=$S/st_nm.csv > $S/st_nm.txt 2>&1
echo done >> $S/run.log
