#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# Moves a card's backup GPT to the end of the card after an image smaller than the card was written to it, so the
# space after the last partition counts as free. usage: free-rest-of-card.py <disk or image> <disk size in bytes>
import struct, sys, zlib, os
dev, sectors = sys.argv[1], int(sys.argv[2]) // 512
fd = os.open(dev, os.O_RDWR)
def rd(lba, n): os.lseek(fd, lba * 512, 0); return os.read(fd, n * 512)
def wr(lba, b):
    b = bytes(b) + bytes(-len(b) % 512)
    os.lseek(fd, lba * 512, 0); assert os.write(fd, b) == len(b)
hdr = bytearray(rd(1, 1)[:92])
assert hdr[:8] == b'EFI PART'
lba, count, size = struct.unpack_from('<QII', hdr, 72)
nsec = (count * size + 511) // 512
entries = rd(lba, nsec)[:count * size]
def header(current, backup, table):
    h = bytearray(hdr)
    struct.pack_into('<QQ', h, 24, current, backup)
    struct.pack_into('<Q', h, 48, sectors - 34)
    struct.pack_into('<Q', h, 72, table)
    struct.pack_into('<I', h, 88, zlib.crc32(entries))
    struct.pack_into('<I', h, 16, 0)
    struct.pack_into('<I', h, 16, zlib.crc32(h))
    return h
wr(sectors - 1 - nsec, entries)
wr(sectors - 1, header(sectors - 1, 1, sectors - 1 - nsec))
wr(1, header(1, sectors - 1, lba))
os.fsync(fd)
print('partition table now spans', sectors, 'sectors')
