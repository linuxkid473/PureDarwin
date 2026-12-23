#!/bin/bash
# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# Turns a copy of the image-arm64-bcm2837-desktop disk into one a real Pi 3B boots (macOS host).
# The Pi firmware starts the pi3 loader Image directly with an initrd, as QEMU -kernel does; no UEFI.
#
# usage: make-sdcard-boot.sh <in.img> <out.img> <xnu-loader.Image> <kernel-collection> <boot-args.txt> <firmware-dir>
# firmware-dir: bootcode.bin start.elf fixup.dat bcm2710-rpi-3-b.dtb (for example from the pftf RPi3 release zip)
# boot-args.txt: the image's boot-args (with boot-uuid=), without cpus=1 to use all four cores
# Then write <out.img> to the whole card, e.g. sudo dd if=<out.img> of=/dev/rdiskN bs=4m
set -e
[ $# -eq 6 ] || { sed -n '2,11p' "$0"; exit 2; }
IN=$1; OUT=$2; LOADER=$3; KC=$4; ARGS=$5; FW=$6
W=$(mktemp -d); DEV=
trap '[ -n "$DEV" ] && diskutil eject "$DEV" >/dev/null; rm -rf "$W"' EXIT
mkdir -p "$W/ird/EFI/BOOT"
cp "$KC" "$W/ird/EFI/BOOT/kernel"
cp "$ARGS" "$W/ird/EFI/BOOT/boot-args.txt"
(cd "$W/ird" && find EFI | sort | cpio -o --format newc --quiet) > "$W/initrd.cpio"
# gpio=14,15=a0 puts the PL011 (the kernel's serial console) on header pins 8 and 10
printf '%s\n' arm_64bit=1 kernel=kernel8.img 'initramfs initrd.cpio 0x08000000' 'gpio=14,15=a0' \
    hdmi_force_hotplug=1 disable_overscan=1 force_turbo=1 hdmi_group=1 hdmi_mode=4 gpu_mem=128 > "$W/config.txt"
cp -c "$IN" "$OUT" 2>/dev/null || cp "$IN" "$OUT"
DEV=/dev/$(diskutil image attach --noMount "$OUT" | awk '/disk[0-9]/{print $1; exit}' | sed 's|^/dev/||')
diskutil mount "${DEV}s1" >/dev/null
MP=$(diskutil info "${DEV}s1" | sed -n 's/.*Mount Point: *//p')
cp "$FW/bootcode.bin" "$FW/start.elf" "$FW/fixup.dat" "$W/config.txt" "$W/initrd.cpio" "$MP/"
cp "$LOADER" "$MP/kernel8.img"
# the GPU node is disabled in the stock tree and the loader leaves such nodes out
python3 -I "$(dirname "$0")/enable-v3d-dtb.py" "$FW/bcm2710-rpi-3-b.dtb" "$MP/bcm2710-rpi-3-b.dtb"
sync
diskutil unmount "${DEV}s1" >/dev/null
diskutil eject "$DEV" >/dev/null; DEV=
# hybrid MBR: the Pi 3 boot ROM cannot read GPT. Entry 1 is the ESP (FAT32 LBA), entry 2 protects the GPT.
python3 -I - "$OUT" <<'P'
import struct, sys
with open(sys.argv[1], 'r+b') as f:
    m = bytearray(f.read(512))
    chs = b'\xfe\xff\xff'
    def entry(boot, kind, start, size):
        return struct.pack('<B3sB3sII', boot, chs, kind, chs, start, size)
    start, size = struct.unpack_from('<QQ', (f.seek(1024 + 32), f.read(16))[1])
    esp = (start, size - start + 1)
    m[446:510] = entry(0x80, 0x0c, *esp) + entry(0, 0xee, 1, esp[0] - 1) + bytes(32)
    f.seek(0)
    f.write(m)
P
echo "wrote $OUT"
