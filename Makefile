# Rover Core - build with the QNX SDP 8.0 toolchain.
#   source ~/qnx800/qnxsdp-env.sh && make            # build for x86_64 (QEMU VM)
#   make deploy                                       # stop anything running, copy to the VM at /data/rover
CC      = qcc -Vgcc_ntox86_64
CFLAGS  = -O2 -Wall -Wextra -std=gnu11
LDLIBS  = -lm
BIN     = bin
PROGS   = $(BIN)/motor_svc $(BIN)/rover_ctl $(BIN)/rover_wd $(BIN)/rover_killtest $(BIN)/rover_telemetry $(BIN)/rover_history
VM_SSH  = ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@127.0.0.1
VM_SCP  = scp -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -P 2222

all: $(PROGS)

$(BIN)/rover_telemetry: LDLIBS += -lsocket

$(BIN)/%: src/%.c src/common.c src/rover.h | $(BIN)
	$(CC) $(CFLAGS) -o $@ $< src/common.c $(LDLIBS)

$(BIN):
	mkdir -p $(BIN)

deploy: all
	$(VM_SSH) 'mkdir -p /data/rover; [ -x /data/rover/rover-stop.sh ] && /data/rover/rover-stop.sh >/dev/null 2>&1; sleep 1; true'
	$(VM_SCP) $(PROGS) scripts/*.sh root@127.0.0.1:/data/rover/
	$(VM_SSH) 'chmod +x /data/rover/*'

clean:
	rm -rf $(BIN)

.PHONY: all deploy clean
