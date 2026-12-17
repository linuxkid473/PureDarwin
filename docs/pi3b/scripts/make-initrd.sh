#!/bin/bash
# Packages the Pi 3 kernel collection, boot-args and gzipped ramdisk as the initrd cpio xnu-loader's Linux Image expects
# (same layout as bootimgArm64Sdm670 in nix/image-contents.nix). usage: make-initrd.sh <artifact-dir> <out.cpio>
set -e
A=$1; O=$2; W=$(mktemp -d /Volumes/Untitled/PD-pi3-port/work/initrd.XXXXXX)
mkdir -p $W/root/EFI/BOOT
cp "$A/kernel" $W/root/EFI/BOOT/kernel
cp "$A/boot-args.txt" $W/root/EFI/BOOT/boot-args.txt
gzip -9n < "$A/ramdisk.img" > $W/root/ramdisk.img.gz
(cd $W/root && find EFI ramdisk.img.gz | sort | cpio -o --format newc --quiet) > "$O"
rm -rf $W
ls -l "$O"
