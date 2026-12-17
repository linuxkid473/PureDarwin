#!/bin/bash
# Direct boot of the Pi 3 xnu-loader Linux Image in the patched QEMU raspi3b (no UEFI, no SD card).
# usage: run-pi3b-direct.sh <run-dir> [extra qemu args]   writes <run-dir>/uart0.log (PL011) and uart1.log (mini UART)
B=/Volumes/Untitled/PD-pi3-port
D=$1; shift; mkdir -p "$D"; rm -f "$D/mon.sock"
exec $B/tools/qemu-build/qemu-system-aarch64 -M raspi3b -m 1G -no-reboot \
  -kernel $B/artifacts/loader-pi3-image/xnu-loader.Image \
  -dtb $B/vm/rpi3-uefi/extracted/bcm2710-rpi-3-b.dtb \
  -initrd ${INITRD:-$B/artifacts/ramdisk-bcm2837/initrd.cpio} \
  -serial file:"$D/uart0.log" -serial file:"$D/uart1.log" \
  -monitor unix:"$D/mon.sock",server,nowait "$@"
