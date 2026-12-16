#!/bin/bash
# rt32 (32-bit running totals) against rt16 and classic, in process, on CPU 2.
#   es      real ES order flow, 5 Nov 15:50-16:05 UTC, back to back: small orders
#   small   generated orders, the usual size mixes (wide=0)
#   big     the same, with 95% of adds and match sizes at 65,536-262,143 lots (wide=0.95)
# Five passes (a new seed each for the generated runs); one process per engine, order rotated.
cd "$(dirname "$0")/../.." || exit 1
OUT=results/rt32_local
. scripts/power_state.sh  # added after the 16 Dec run: logs the power state around each run
BIN=$(mktemp -d -p "${TMPDIR:-/tmp}") && cp build/replay_bench build/lob_bench "$BIN" || exit 1
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 2,14; $PROFILE --performance off; $PROFILE --status; }
trap restore EXIT
$PROFILE --performance on; $PROFILE --status
[ "$(cat /sys/class/power_supply/AC*/online | head -1)" = 1 ] || { echo "not on AC"; exit 1; }
sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
sleep 3
orders=("rt16blk rt32blk classicblk" "rt32blk classicblk rt16blk" "classicblk rt16blk rt32blk" "rt32blk rt16blk classicblk" "classicblk rt32blk rt16blk")
for pass in 1 2 3 4 5; do
  for engine in ${orders[$((pass - 1))]}; do
    power_state "before run $pass $engine" 2
    taskset -c 2 "$BIN/replay_bench" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/es_${engine}_$pass.csv > $OUT/es_${engine}_$pass.txt 2>&1
    echo "exit $? es $engine $pass $(date +%T)"
    power_state "after run $pass $engine" 2
  done
  for load in small:0 big:0.95; do for engine in ${orders[$((pass - 1))]}; do
    name=${load%:*}_${engine}_$pass
    power_state "before run $pass $engine" 2
    taskset -c 2 "$BIN/lob_bench" 500 amend=0.2 wide=${load#*:} seed=$pass only=$engine csv=$OUT/$name.csv > $OUT/$name.txt 2>&1
    echo "exit $? $name $(date +%T)"
    power_state "after run $pass $engine" 2
  done; done
done
