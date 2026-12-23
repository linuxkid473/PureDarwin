# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# Adds the Pi OS and PureDarwin-boot partitions to a card's GPT and hybrid MBR.
# usage: layout.py <disk or image> <disk bytes> [--check]
import os, struct, sys, uuid, zlib
dev, sectors = sys.argv[1], int(sys.argv[2]) // 512
fd = os.open(dev, os.O_RDONLY if '--check' in sys.argv else os.O_RDWR)
def rd(lba, n): os.lseek(fd, lba * 512, 0); return os.read(fd, n * 512)
def wr(lba, b):
    b = bytes(b) + bytes(-len(b) % 512); os.lseek(fd, lba * 512, 0); assert os.write(fd, b) == len(b)
hdr = bytearray(rd(1, 1)[:92]); assert hdr[:8] == b'EFI PART'
lba, count, size = struct.unpack_from('<QII', hdr, 72)
nsec = (count * size + 511) // 512
entries = bytearray(rd(lba, nsec)[:count * size])
def ent(i): return struct.unpack_from('<QQ', entries, i * size + 32)
esp, root = ent(0), ent(1)
PIBOOT, PDBOOT, PIROOT = 31250432, 32299008, 32823296
END = (sectors - 34) // 2048 * 2048 - 1
assert root[1] < PIBOOT, 'the PureDarwin root reaches into the new area'
assert esp[1] - esp[0] + 1 == 524288, 'unexpected boot partition size'
for i in range(2, 5):
    assert ent(i)[0] in (0, (PIBOOT, PDBOOT, PIROOT)[i - 2]), 'another partition is there already'
if '--check' in sys.argv:
    print('layout ok'); sys.exit(0)
FAT = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7').bytes_le
LINUX = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4').bytes_le
def put(i, kind, guid, first, last, name):
    e = kind + uuid.UUID(guid).bytes_le + struct.pack('<QQQ', first, last, 0) + name.encode('utf-16-le')
    entries[i * size:(i + 1) * size] = e + bytes(size - len(e))
put(2, FAT, '6b1d3c52-0f0e-4b8a-9a35-5e8f1c2a7d31', PIBOOT, PIBOOT + 1048575, 'pios-boot')
put(3, FAT, '2f8c1e70-9a44-4c1b-b0d2-7e35a1c9f864', PDBOOT, PDBOOT + 524287, 'pd-boot')
put(4, LINUX, '0d7a9e14-5c2b-4f63-8e1d-94b7a3c6f250', PIROOT, END, 'pios-root')
def header(current, backup, table):
    h = bytearray(hdr)
    struct.pack_into('<QQ', h, 24, current, backup); struct.pack_into('<Q', h, 48, sectors - 34)
    struct.pack_into('<Q', h, 72, table); struct.pack_into('<I', h, 88, zlib.crc32(entries))
    struct.pack_into('<I', h, 16, 0); struct.pack_into('<I', h, 16, zlib.crc32(h))
    return h
wr(sectors - 1 - nsec, entries); wr(sectors - 1, header(sectors - 1, 1, sectors - 1 - nsec))
wr(lba, entries); wr(1, header(1, sectors - 1, lba))
m = bytearray(rd(0, 1))
def mbr(boot, kind, start, n): return struct.pack('<B3sB3sII', boot, b'\xfe\xff\xff', kind, b'\xfe\xff\xff', start, n)
m[446:510] = (mbr(0x80, 0x0c, esp[0], 524288) + mbr(0, 0xee, 1, esp[0] - 1) + mbr(0, 0x0c, PIBOOT, 1048576)
              + mbr(0, 0x0c, PDBOOT, 524288))
wr(0, m); os.fsync(fd); print('partition tables written')
