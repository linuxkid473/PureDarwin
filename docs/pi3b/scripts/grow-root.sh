#!/bin/bash
# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# Grows the ext4 root (partition 2, the last one) of a Pi 3B card image so the whole image is <bytes> long.
# Run on Linux, for the e2fsprogs tools. usage: grow-root.sh <card.img> <bytes>
set -e
[ $# -eq 2 ] || { sed -n '2,4p' "$0"; exit 2; }
IMG=$1; SECTORS=$(($2 / 512))
PART=$(mktemp "$IMG.root.XXXXXX")
trap 'rm -f "$PART"' EXIT
read START END < <(od -An -t u8 -j $((1024 + 128 + 32)) -N 16 "$IMG")
LAST=$((SECTORS - 34))
dd if="$IMG" of="$PART" bs=512 skip=$START count=$((END - START + 1)) status=none
truncate -s $(((LAST - START + 1) * 512)) "$PART"
e2fsck -fy "$PART" >/dev/null || [ $? -le 1 ]
resize2fs "$PART"
truncate -s $((SECTORS * 512)) "$IMG"
dd if="$PART" of="$IMG" bs=1M seek=$((START * 512)) oflag=seek_bytes conv=notrunc,sparse status=none
# the partition table: the root's new end, the table's new backup at the end of the image, fresh checksums
python3 -I - "$IMG" "$SECTORS" <<'P'
import struct, sys, zlib
img, sectors = sys.argv[1], int(sys.argv[2])
with open(img, 'r+b') as f:
    f.seek(512); hdr = bytearray(f.read(92))
    assert hdr[:8] == b'EFI PART'
    lba, count, size = struct.unpack_from('<QII', hdr, 72)
    f.seek(lba * 512); entries = bytearray(f.read(count * size))
    struct.pack_into('<Q', entries, size + 40, sectors - 34)
    def header(current, backup, table):
        h = bytearray(hdr)
        struct.pack_into('<QQ', h, 24, current, backup)
        struct.pack_into('<Q', h, 48, sectors - 34)
        struct.pack_into('<Q', h, 72, table)
        struct.pack_into('<I', h, 88, zlib.crc32(entries))
        struct.pack_into('<I', h, 16, 0)
        struct.pack_into('<I', h, 16, zlib.crc32(h))
        return h
    f.seek(lba * 512); f.write(entries)
    f.seek(512); f.write(header(1, sectors - 1, lba))
    table = sectors - 1 - (count * size + 511) // 512
    f.seek(table * 512); f.write(entries)
    f.seek((sectors - 1) * 512); f.write(header(sectors - 1, 1, table))
P
echo "grew the root of $IMG, image is $((SECTORS * 512)) bytes"
