#!/bin/bash
# Are the 0.2-0.5 ms stalls caused by building Aeron with GCC 16.2? The same end-to-end run with
# Aeron and aeron_e2e built by Ubuntu's GCC 16 and by GCC 16.2, five passes, order alternated.
# Run it on a quiet desktop. Both builds must exist: make e2e; make e2e E2E_CXX=g++-16
cd "$(dirname "$0")/../.." || exit 1
OUT=results/gcc162_local
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 1-3,13-15; $PROFILE --performance off; $PROFILE --status; }
trap restore EXIT
$PROFILE --performance on; $PROFILE --status
sudo -n /usr/bin/tuna isolate -c 1-3,13-15; sleep 3
for pass in 1 2 3 4 5; do
  if ((pass%2)); then builds="snapshot gcc162"; engines=rt16blk,classicblk; else builds="gcc162 snapshot"; engines=classicblk,rt16blk; fi
  for build in $builds; do
    if [ $build = snapshot ]; then export E2E_CXX=g++-16; else unset E2E_CXX; fi
    scripts/e2e_run.sh /dev/shm/aeron-stalls 500 load=1M,10M burst=1,100,1000 amend=0.2 seed=$pass only=$engines csv=$OUT/stalls_${build}_$pass.csv > $OUT/stalls_${build}_$pass.txt 2>&1
    echo "exit $? $build $pass $(date +%T)"
  done
done
