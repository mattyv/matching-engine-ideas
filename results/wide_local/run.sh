#!/bin/bash
cd /home/matt/Code/matching-engine-ideas
S=/tmp/claude-1000/s/036148300217/scratchpad/widebench
for seed in 1 2 3 4 5; do
  taskset -c 2 build/lob_bench 500 amend=0.2 seed=$seed only=rt16blk,classicblk csv=$S/A_$seed.csv > $S/A_$seed.txt 2>&1
  taskset -c 2 build/lob_bench_nowide 500 amend=0.2 seed=$seed only=rt16blk csv=$S/B_$seed.csv > $S/B_$seed.txt 2>&1
  taskset -c 2 build/lob_bench 500 amend=0.2 wide=0.01 seed=$seed only=rt16blk,classicblk csv=$S/C_$seed.csv > $S/C_$seed.txt 2>&1
  echo "seed $seed done $(date +%T)"
done
