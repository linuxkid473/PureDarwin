#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
"""Mark the VideoCore IV 3D node enabled in a Pi 3 device tree: enable-v3d-dtb.py in.dtb out.dtb

The stock tree has it status="disabled" and xnu-loader leaves disabled nodes out, so PDDRMvc4 would have
nothing to match."""
import struct
import sys


def enable(dtb):
    head = list(struct.unpack_from(">10I", dtb))
    magic, total, off_struct, off_strings = head[:4]
    size_strings, size_struct = head[8], head[9]
    if magic != 0xd00dfeed or off_strings < off_struct + size_struct:
        sys.exit("enable-v3d-dtb: not a device tree with the usual block order")
    i, path, found = off_struct, [], 0
    while True:
        token, = struct.unpack_from(">I", dtb, i)
        if token == 1:  # begin node
            end = dtb.index(b"\0", i + 4)
            path.append(dtb[i + 4:end])
            i = (end + 4) & ~3
        elif token == 2:  # end node
            path.pop()
            i += 4
        elif token == 3:  # property
            length, name_off = struct.unpack_from(">II", dtb, i + 4)
            start = off_strings + name_off
            name = dtb[start:dtb.index(b"\0", start)]
            nxt = i + 12 + ((length + 3) & ~3)
            if path[-1].startswith(b"v3d@") and name == b"status":
                value = b"okay\0"
                new = struct.pack(">III", 3, len(value), name_off) + value + b"\0" * (-len(value) % 4)
                grow = len(new) - (nxt - i)
                dtb = dtb[:i] + new + dtb[nxt:]
                head[1] += grow  # totalsize
                head[3] += grow  # strings block moves
                head[9] += grow  # struct block size
                off_strings += grow
                nxt = i + len(new)
                found += 1
            i = nxt
        elif token == 4:  # nop
            i += 4
        else:
            break
    if found != 1:
        sys.exit("enable-v3d-dtb: expected one v3d status property, found %d" % found)
    return struct.pack(">10I", *head) + dtb[40:]


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as f:
        out = enable(f.read())
    with open(sys.argv[2], "wb") as f:
        f.write(out)
