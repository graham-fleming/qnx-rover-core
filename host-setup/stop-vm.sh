#!/bin/bash
cd "${VM_DIR:-.}" || exit 1
[ -f output/qemu.pid ] && kill "$(cat output/qemu.pid)" && rm -f output/qemu.pid && echo stopped || echo "not running"
