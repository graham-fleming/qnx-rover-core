
# Rover Core

**A robot's motor software crashes mid-drive, and the robot doesn't even notice.**

Rover Core is a small fault-tolerant rover control stack for **QNX 8.0**. A resource manager simulates four drive motors, a 10 ms real-time control loop keeps each wheel on target, and a watchdog brings the motor service back within milliseconds after a `kill -9`, with its state intact. A telemetry bridge streams it all to a live web view you can drive with the keyboard.

Entry for the [QNX Global Hackathon 2026](https://qnx.devpost.com/), Robotics & Medical category. Demo video: [watch on YouTube](https://www.youtube.com/watch?v=EWiNX7jpJNc)

## What it shows

- **Everything is a file, and every file is a process.** `/dev/rover/motor/{fl,fr,rl,rr}` are served by `motor_svc`, a QNX resource manager. `echo "speed 150" > /dev/rover/motor/fl` drives a wheel.
- **Hard timing.** `rover_ctl` runs at SCHED_FIFO priority 50, woken by a QNX timer pulse every 10 ms. It stays on time with CPU hogs running, and falls apart if you drop it to their priority.
- **Crash recovery.** `rover_wd` restarts `motor_svc` after `kill -9` (or a hang) in about 11–27 ms in our QEMU runs. State lives in POSIX shared memory, so encoder ticks keep counting.
- **QNX native message passing.** `rover_wd` keeps the last 8 recoveries (PIDs, detect/respawn/total ms, encoder ticks before and after) and serves them on a named channel, `name_attach("rover/wd_history")` + `MsgReceive()` / `MsgReply()`. `rover_telemetry` and the `rover_history` tool fetch them with `name_open()` + `MsgSend()`, so the web view's recovery cards survive a page refresh.
- **Live view.** `rover_telemetry` streams JSON over TCP; a zero-dependency Node relay serves a one-column web view (made to be screen-recorded square or tall) over WebSocket: Kill / CPU Hogs / Priority buttons, recovery cards, a control-loop timing graph. A **Demo** button (tap `D`, or open `?demo=1`) loops through five ~6 s scenarios with a caption strip: steady drive, kill `motor_svc` mid-drive, CPU hogs at loop priority 50, loop dropped to priority 10, then restored. Any manual control stops it and returns to hogs off, priority 50.

## Architecture

```
 browser ──WebSocket──► web/relay.mjs (host) ──TCP 8080 (QEMU port forward)──► rover_telemetry (QNX, prio 10)
                                                                                  │ reads          │ "speed N" writes
                                                                                  ▼                ▼
   rover_wd (prio 55) ──spawn / waitpid / heartbeat──►  motor_svc  /dev/rover/motor/*  ◄── rover_ctl (prio 50, 10 ms PI)
      │ history thread (prio 30): name_attach("rover/wd_history")  ◄── MsgSend ── rover_telemetry / rover_history
                                                           │
                                                           ▼
                                                shared memory /rover_state
```

| Program | Role |
|---|---|
| `src/motor_svc.c` | Resource manager for `/dev/rover/motor/*`; simulated motors (first-order lag, encoder ticks); 10 ms heartbeat |
| `src/rover_ctl.c` | 10 ms timer-pulse control loop, PI per wheel, jitter statistics |
| `src/rover_wd.c` | Watchdog: crash detection via `waitpid`, hang detection via heartbeat, respawn; recovery history served over QNX messages |
| `src/rover_telemetry.c` | TCP server: JSON state at 20 Hz out, drive / kill / hog / priority commands in; queries the watchdog's history with `MsgSend` |
| `src/rover_history.c` | Small CLI that prints the watchdog's recovery history (`name_open` + `MsgSend`) |
| `src/rover_killtest.c` | Measures `kill -9` → recovery time |
| `web/relay.mjs`, `web/index.html` | Host relay (TCP → WebSocket) and the live view |

## Requirements

- **QNX version:** QNX Software Development Platform (SDP) 8.0 (`com.qnx.qnx800`), free non-commercial licence via QNX Everywhere.
- **Target:** QEMU x86_64 VM built with `mkqnximage` (no hardware needed). Tested with QEMU in software emulation (TCG) on Debian 13. Should also work with KVM or on a Raspberry Pi 5 with a rebuild (untested).
- **Toolchain:** `qcc -Vgcc_ntox86_64` from SDP 8.0 (host: Linux).
- **Host:** Node.js 18+ for the relay (no npm packages), any modern browser.

## Build and run

```bash
# Host: environment and VM image (once)
source ~/qnx800/qnxsdp-env.sh
mkqnximage --type=qemu --arch=x86_64 --ram=1G --cpu=2 --ssh-ident=$HOME/.ssh/id_ed25519.pub \
           --graphics=no --hostname=rovercore --build --noprompt
# Start QEMU with ssh on 2222 and telemetry on 8080 forwarded: VM_DIR=<build dir> host-setup/start-vm.sh  (which runs:)
#   -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:8080-:8080

# Host: build and copy to the VM
make            # qcc -Vgcc_ntox86_64 -> bin/
make deploy     # scp to /data/rover in the VM

# VM (ssh -p 2222 root@127.0.0.1)
cd /data/rover && ./rover-start.sh
./drive.sh 150                    # all wheels to 150 RPM
./rover_killtest 5                # kill -9 the motor service 5 times, timed
./rover_history                   # the watchdog's recovery history, fetched over QNX messages

# Host: live view
node web/relay.mjs                # then open http://127.0.0.1:8090  (W A S D / arrows, Space = stop; K kill, H hogs, P priority; tap D or the Demo button = demo kiosk loop, hold D = turn right)
```

## Results (QEMU, software emulation, 10 Dec 2026)

| Measurement | Result |
|---|---|
| `kill -9` → new motor service answering (10 rounds) | min 11.52 ms, avg 15.85 ms, max 26.87 ms; ticks kept every round |
| Control period within ±0.5 ms of 10 ms, idle (60 s) | 99.90 % |
| … with two CPU hogs at priority 10 (60 s) | 99.82 % |
| … with the loop dropped to the hogs' priority | 0 % (average period 20.4 ms) |

QEMU ran without KVM on a virtualised host, so rare large outliers come from the emulator, not QNX.

## License

MIT. Copyright (c) 2026 Graham Fleming. See [`LICENSE`](LICENSE).
