#!/bin/bash
# One-off driver: five builds x two engines, interleaved, on CPU 2.
W=/tmp/claude-1000/s/036148300217/scratchpad/timing; OUT=$W/out; mkdir -p $OUT
PS="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 2,14; $PS --performance off; $PS --status; }
trap restore EXIT
$PS --performance on; sudo -n /usr/bin/tuna isolate -c 2,14; sleep 3; $PS --status
REQ=$HOME/data/replay/es_2026-11-05
builds=(head new scan avx2 gcc162)
passes=${PASSES:-5}
for ((pass=1; pass<=passes; pass++)); do
  for ((step=0; step<5; step++)); do
    build=${builds[$(((step+pass)%5))]}
    if ((pass%2)); then engines="rt16blk classicblk"; else engines="classicblk rt16blk"; fi
    for engine in $engines; do
      taskset -c 2 $W/replay_bench.$build $REQ variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/max_${build}_${engine}_$pass.csv > $OUT/max_${build}_${engine}_$pass.txt 2>&1; echo "exit $? max $build $engine $pass"
      if ((pass<=3)) && [ -z "$TRIAL" ]; then taskset -c 2 $W/replay_bench.$build $REQ variants=$engine from=15:50:00 to=16:05:00 speed=10 max_gap=1ms csv=$OUT/s10_${build}_${engine}_$pass.csv > $OUT/s10_${build}_${engine}_$pass.txt 2>&1; echo "exit $? s10 $build $engine $pass"; fi
      taskset -c 2 $W/lob_bench.$build 500 amend=0.2 seed=$pass only=$engine csv=$OUT/lob_${build}_${engine}_$pass.csv > $OUT/lob_${build}_${engine}_$pass.txt 2>&1; echo "exit $? lob $build $engine $pass"
      [ -n "$TRIAL" ] && exit 0
    done
  done
  date
done
