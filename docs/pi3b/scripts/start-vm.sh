#!/bin/bash
# usage: start-vm.sh <run-name> [extra qemu args]  boots the Pi 3 image with an interactive serial console (see sercmd.sh)
B=/Volumes/Untitled/PD-pi3-port; N=$1; shift; D=$B/vm/runs/$N; rm -rf $D; mkdir -p $D
: > $D/console.log
$B/tools/qemu-build/qemu-system-aarch64 -M raspi3b -m 1G -no-reboot -display none \
  -kernel $B/artifacts/loader-pi3-image/xnu-loader.Image -dtb $B/vm/rpi3-uefi/extracted/bcm2710-rpi-3-b.dtb \
  -initrd ${INITRD:-$B/artifacts/ramdisk-bcm2837/initrd.cpio} \
  -serial unix:$D/uart0.sock,server,nowait -serial file:$D/uart1.log \
  -monitor unix:$D/mon.sock,server,nowait "$@" > $D.err 2>&1 &
echo $! > $D/qemu.pid
python3 $B/vm/scripts/serial-daemon.py $D > $D/daemon.log 2>&1 &
echo $! > $D/daemon.pid
echo "started $N: qemu $(cat $D/qemu.pid) daemon $(cat $D/daemon.pid)"
