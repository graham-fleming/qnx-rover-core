#!/bin/bash
# Start the QNX 8.0 x86_64 VM headless with user-mode networking (ssh on localhost:2222, telemetry on localhost:8080).
# Run from (or set VM_DIR to) the mkqnximage build directory that contains output/ifs.bin and output/disk-qemu.vmdk.
cd "${VM_DIR:-.}" || exit 1
if [ -f output/qemu.pid ] && kill -0 "$(cat output/qemu.pid)" 2>/dev/null; then echo "already running (pid $(cat output/qemu.pid))"; exit 0; fi
# Software emulation (TCG) by default; set USE_KVM=1 on a host with working KVM.
KVM="-cpu max"; [ "$USE_KVM" = 1 ] && KVM="-enable-kvm -cpu host"
exec qemu-system-x86_64 -smp 2 $KVM -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:8080-:8080 -device virtio-net-pci,netdev=net0,mac=52:54:00:2b:77:6e \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -kernel output/ifs.bin -display none -serial file:output/qemu.out -monitor none \
  -pidfile output/qemu.pid -daemonize
