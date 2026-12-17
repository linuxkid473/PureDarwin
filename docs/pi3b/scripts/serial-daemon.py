#!/usr/bin/env python3
"""Holds QEMU's UART0 unix socket: appends all output to <run>/console.log and forwards each line received on
<run>/ctl.sock to the guest's serial port. usage: serial-daemon.py <run-dir>"""
import os, socket, sys, threading, time
run = sys.argv[1]
uart = os.path.join(run, "uart0.sock"); ctl = os.path.join(run, "ctl.sock"); log = open(os.path.join(run, "console.log"), "ab", buffering=0)
for _ in range(100):
    if os.path.exists(uart): break
    time.sleep(0.2)
s = socket.socket(socket.AF_UNIX); s.connect(uart)
def reader():
    while True:
        d = s.recv(4096)
        if not d: break
        log.write(d)
threading.Thread(target=reader, daemon=True).start()
if os.path.exists(ctl): os.unlink(ctl)
c = socket.socket(socket.AF_UNIX); c.bind(ctl); c.listen(4)
while True:
    conn, _ = c.accept()
    data = b""
    while True:
        d = conn.recv(4096)
        if not d: break
        data += d
    for ch in data:           # a small gap per byte: the guest's console is polled
        s.sendall(bytes([ch])); time.sleep(0.02)
    conn.close()
