#!/usr/bin/env python3
"""Types text into the guest through PDSerialHID's SOH 'k MODS K1..' lines: python3 hidtype.py <run-dir> 'text'"""
import socket, sys
M = {}
for i, c in enumerate("abcdefghijklmnopqrstuvwxyz"): M[c] = (0, 4 + i)
for i, c in enumerate("1234567890"): M[c] = (0, 30 + i)
M.update({" ": (0, 0x2c), "\n": (0, 0x28), "-": (0, 0x2d), ".": (0, 0x37), "/": (0, 0x38), ";": (0, 0x33)})
for i, c in enumerate("ABCDEFGHIJKLMNOPQRSTUVWXYZ"): M[c] = (2, 4 + i)
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1] + "/ctl.sock")
out = b""
for ch in sys.argv[2]:
    m, u = M[ch]
    out += b"\x01k %d %d\r" % (m, u) + b"\x01k 0 0\r"
s.sendall(out); s.close()
