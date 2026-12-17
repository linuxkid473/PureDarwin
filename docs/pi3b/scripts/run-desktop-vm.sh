#!/bin/bash
# boots the Pi 3B desktop image from an emulated SD card. usage: run-desktop-vm.sh <run-name> <sd.img> <initrd.cpio> [display: cocoa|none] [extra qemu args]
# The card is padded to a power of two (QEMU's SD model insists on it) in a private copy of the file's sparse tail.
B=/Volumes/Untitled/PD-pi3-port; N=$1; SD=$2; INITRD=$3; DISP=${4:-none}; shift 4 2>/dev/null || shift $#
D=$B/vm/runs/$N; rm -rf $D; mkdir -p $D
SZ=$(stat -f %z "$SD"); P=1; while [ $P -lt $SZ ]; do P=$((P*2)); done
[ $P -ne $SZ ] && truncate -s $P "$SD"
: > $D/console.log
$B/tools/qemu-build/qemu-system-aarch64 -M raspi3b -m 1G -no-reboot -display $DISP -name "Darwin 25 + Argon on Raspberry Pi 3B (QEMU)" \
  -kernel $B/artifacts/loader-pi3-image/xnu-loader.Image -dtb $B/vm/rpi3-uefi/extracted/bcm2710-rpi-3-b.dtb \
  -initrd $INITRD -drive file=$SD,if=sd,format=raw,cache=writeback \
  -device usb-hub,bus=usb-bus.0,port=1 -device usb-kbd,bus=usb-bus.0,port=1.1 -device usb-mouse,bus=usb-bus.0,port=1.2 \
  -serial unix:$D/uart0.sock,server,nowait -serial file:$D/uart1.log \
  -monitor unix:$D/mon.sock,server,nowait "$@" > $D.err 2>&1 &
echo $! > $D/qemu.pid
python3 $B/vm/scripts/serial-daemon.py $D > $D/daemon.log 2>&1 &
echo $! > $D/daemon.pid
echo "started $N: qemu $(cat $D/qemu.pid) daemon $(cat $D/daemon.pid)"
