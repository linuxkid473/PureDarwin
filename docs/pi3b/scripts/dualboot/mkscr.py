# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# wraps a U-Boot script in the legacy image header. usage: mkscr.py <in.cmd> <out.scr>
import struct, sys, zlib
body = open(sys.argv[1], 'rb').read()
data = struct.pack('>II', len(body), 0) + body
def header(hcrc):
    return struct.pack('>7I4B32s', 0x27051956, hcrc, 0, len(data), 0, 0, zlib.crc32(data), 5, 22, 6, 0, b'boot menu')
open(sys.argv[2], 'wb').write(header(zlib.crc32(header(0))) + data)
