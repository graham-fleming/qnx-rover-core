#!/bin/sh
# drive.sh <fl> <fr> <rl> <rr>  - set all four wheel targets (RPM), then show them.
# drive.sh 120 = all four at 120.
if [ $# -eq 1 ]; then set -- $1 $1 $1 $1; fi
echo "speed $1" > /dev/rover/motor/fl
echo "speed $2" > /dev/rover/motor/fr
echo "speed $3" > /dev/rover/motor/rl
echo "speed $4" > /dev/rover/motor/rr
sleep 1
cat /dev/rover/motor/fl /dev/rover/motor/fr /dev/rover/motor/rl /dev/rover/motor/rr
