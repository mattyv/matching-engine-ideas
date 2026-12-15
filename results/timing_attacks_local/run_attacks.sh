#!/bin/bash
P=/tmp/claude-1000/s/036148300217/scratchpad/security_review/poc
PS="/usr/bin/python3 $HOME/.local/bin/powerswitch"
restore() { sudo -n /usr/bin/tuna include -c 2,14; $PS --performance off; }
trap restore EXIT
[ "$(cat /sys/class/power_supply/A*/online)" = 1 ] || { echo on battery; exit 1; }
$PS --performance on; sudo -n /usr/bin/tuna isolate -c 2,14; sleep 2
for seed in 1 2 3 4 5; do date; taskset -c 2 $P/timing_attacks seed=$seed csv=$P/attack_$seed.csv > $P/attack_$seed.txt 2>&1; echo "seed $seed exit $?"; done
date
