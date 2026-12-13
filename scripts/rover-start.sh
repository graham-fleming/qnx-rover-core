#!/bin/sh
# Start Rover Core on the QNX target: watchdog (which starts motor_svc), then the control loop.
# Logs: /tmp/rover_wd.log (watchdog + motor_svc), /tmp/rover_ctl.out (control loop), /tmp/rover_ctl.log (timing lines)
cd /data/rover
./rover_wd > /tmp/rover_wd.log 2>&1 &
sleep 1
./rover_ctl -q > /tmp/rover_ctl.out 2>&1 &
sleep 1
ls /dev/rover/motor
echo "Rover Core running. Try:  echo speed 150 > /dev/rover/motor/fl ; cat /dev/rover/motor/fl"
./rover_telemetry > /tmp/rover_telemetry.log 2>&1 &
sleep 1
echo "Telemetry on tcp 8080 (host: node web/relay.mjs, then http://127.0.0.1:8090)"
