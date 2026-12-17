#!/usr/bin/env python3
"""Tiny QEMU monitor client: qmon.py SOCKET cmd... ; 'type:TEXT' types TEXT with sendkey, 'wait:SECONDS' sleeps,
'shot:FILE.png' saves a screenshot (via screendump + sips). Everything else is sent as a raw monitor command."""
import socket, sys, time, subprocess, os
KEYMAP = {' ':'spc','-':'minus','.':'dot','/':'slash','\\':'backslash',':':'shift-semicolon','=':'equal','_':'shift-minus','\n':'ret','>':'shift-dot'}
def main():
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(2)
    def send(c):
        s.sendall((c+"\n").encode()); time.sleep(0.15)
        try: s.recv(65536)
        except Exception: pass
    time.sleep(0.3)
    for a in sys.argv[2:]:
        if a.startswith("type:"):
            for ch in a[5:]:
                k = KEYMAP.get(ch, ch.lower() if ch.islower() or ch.isdigit() else ('shift-'+ch.lower() if ch.isalpha() else ch))
                send("sendkey "+k)
        elif a.startswith("wait:"): time.sleep(float(a[5:]))
        elif a.startswith("shot:"):
            png = a[5:]; ppm = png.rsplit(".",1)[0]+".ppm"
            send('screendump "%s"' % ppm); time.sleep(1)
            subprocess.run(["sips","-s","format","png",ppm,"--out",png],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        else: send(a)
main()
