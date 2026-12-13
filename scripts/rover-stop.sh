#!/bin/sh
# Stop everything (watchdog first so it doesn't restart motor_svc).
slay -f rover_wd rover_ctl rover_telemetry 2>/dev/null
slay -f motor_svc 2>/dev/null
rm -f /dev/shmem/rover_state      # forget saved state (fresh start next time)
echo stopped
