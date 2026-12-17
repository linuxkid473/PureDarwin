#!/bin/bash
# initrd for a Pi 3 image whose root lives on the SD card: just the kernel collection and the boot args (no ramdisk).
# usage: make-initrd-sdroot.sh <kernel> <boot-args.txt> <out.cpio>
set -e
K=$1; BA=$2; O=$3; W=$(mktemp -d /Volumes/Untitled/PD-pi3-port/work/initrd.XXXXXX)
mkdir -p $W/root/EFI/BOOT
cp "$K" $W/root/EFI/BOOT/kernel
cp "$BA" $W/root/EFI/BOOT/boot-args.txt
(cd $W/root && find EFI | sort | cpio -o --format newc --quiet) > "$O"
rm -rf $W
ls -l "$O"
