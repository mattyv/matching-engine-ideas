#!/bin/bash
# Did templating the engine change rt16's speed? The last commit's benchmarks ($1: a directory with
# replay_bench and lob_bench built from it) against this tree's, rt16 and classic, 5 passes, order alternated.
cd "$(dirname "$0")/../../.." || exit 1
OUT=results/rt32_local/before_after
. scripts/power_state.sh
BIN=$(mktemp -d) && mkdir "$BIN/before" "$BIN/now" && cp "$1"/{replay_bench,lob_bench} "$BIN/before/" && cp build/{replay_bench,lob_bench} "$BIN/now/" || exit 1
PROFILE="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 2,14; $PROFILE --performance off; }
trap restore EXIT
$PROFILE --performance on
sudo -n /usr/bin/tuna isolate -c 2,14 || exit 1
sleep 3
timed() {  # timed NAME COMMAND...
  local name=$1; shift
  power_state "before $name" 2
  taskset -c 2 "$@" > "$OUT/$name.txt" 2>&1
  echo "exit $? $name"
  power_state "after $name" 2
}
for pass in 1 2 3 4 5; do
  if ((pass % 2)); then trees="before now"; engines="rt16blk classicblk"; else trees="now before"; engines="classicblk rt16blk"; fi
  for engine in $engines; do for tree in $trees; do
    name=${tree}_${engine}_$pass
    timed es_$name "$BIN/$tree/replay_bench" ~/data/replay/es_2026-11-05 variants=$engine from=15:50:00 to=16:05:00 speed=max csv=$OUT/es_$name.csv
    timed gen_$name "$BIN/$tree/lob_bench" 500 amend=0.2 seed=$pass only=$engine csv=$OUT/gen_$name.csv
  done; done
done
