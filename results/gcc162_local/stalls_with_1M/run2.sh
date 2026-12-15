#!/bin/bash
# The 10 Dec code against today's, same Aeron, same compiler (Ubuntu GCC 16), 10M/s only.
cd /home/matt/Code/matching-engine-ideas || exit 1
S=/tmp/claude-1000/s/036148300217/scratchpad/stall_old; A=build/aeron-16.0.1-b84d2074
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 1-3,13-15; $PROFILE --performance off; $PROFILE --status; }
trap restore EXIT
$PROFILE --performance on; sudo -n /usr/bin/tuna isolate -c 1-3,13-15; sleep 3; $PROFILE --status
for pass in 1 2 3 4; do
  if ((pass%2)); then order="old new newshort"; engines=rt16blk,classicblk; else order="newshort new old"; engines=classicblk,rt16blk; fi
  for code in $order; do
    if [ $code = old ]; then program=$S/aeron_e2e_10dec; else program=build/e2e-16.0.1-b84d2074/aeron_e2e; fi
    if [ $code = newshort ]; then load=10M; else load=1M,10M; fi
    folder=/dev/shm/aeron-old-new-$code-$pass
    AERON_DIR=$folder AERON_THREADING_MODE=SHARED AERON_PRE_TOUCH_MAPPED_MEMORY=true AERON_DIR_DELETE_ON_START=true AERON_DRIVER_TIMEOUT=60000 taskset -c 5 $A/bin/aeronmd > $S/out2/driver.log 2>&1 & driver=$!; sleep 1
    AERON_DIR=$folder taskset -c 0-23 $program 500 load=$load burst=1,100,1000 amend=0.2 seed=$pass only=$engines csv=$S/out2/${code}_$pass.csv > $S/out2/${code}_$pass.txt 2>&1; echo "exit $? $code $pass $(date +%T)"
    kill $driver; wait $driver 2>/dev/null; rm -rf /dev/shm/aeron-old-new-$code-$pass
  done
done
