#!/bin/bash
# ES replay: the same source built by Ubuntu's GCC 16 snapshot and by GCC 16.2, then both engines
# through Aeron on GCC 16.2. Five passes each, order alternated.
# OLD_REPLAY is the replay_bench built by g++-16.
cd "$(dirname "$0")/../.." || exit 1
OUT=results/gcc162_local
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
ISOLATED=""
restore() { [ -n "$ISOLATED" ] && sudo -n /usr/bin/tuna include -c $ISOLATED; $PROFILE --performance off; $PROFILE --status; }
trap restore EXIT
$PROFILE --performance on; $PROFILE --status
ISOLATED=2,14; sudo -n /usr/bin/tuna isolate -c $ISOLATED; sleep 3
for pass in 1 2 3 4 5; do
  if ((pass%2)); then builds="snapshot gcc162"; engines="rt16blk classicblk"; else builds="gcc162 snapshot"; engines="classicblk rt16blk"; fi
  for engine in $engines; do for build in $builds; do
    if [ $build = snapshot ]; then program=$OLD_REPLAY; else program=build/replay_bench; fi
    taskset -c 2 "$program" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max > $OUT/replay_${build}_${engine}_$pass.txt 2>&1
    echo "exit $? replay $build $engine $pass"
  done; done
done
sudo -n /usr/bin/tuna include -c $ISOLATED
ISOLATED=1-3,13-15; sudo -n /usr/bin/tuna isolate -c $ISOLATED; sleep 3
for pass in 1 2 3 4 5; do
  if ((pass%2)); then order=rt16blk,classicblk; else order=classicblk,rt16blk; fi
  scripts/e2e_run.sh /dev/shm/aeron-gcc162 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$pass only=$order csv=$OUT/aeron_$pass.csv > $OUT/aeron_$pass.txt 2>&1
  echo "exit $? aeron $pass $(date +%T)"
done
