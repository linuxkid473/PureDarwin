#!/bin/bash
# usage: sercmd.sh <run-dir> "text to type" [seconds-to-wait]   sends the text + newline, prints what the guest printed meanwhile
D=$1; T=$2; W=${3:-3}
START=$(wc -c < $D/console.log)
python3 - "$D/ctl.sock" "$T" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall((sys.argv[2] + "\r").encode()); s.close()
PY
sleep $W
tail -c +$((START+1)) $D/console.log | tr -d '\r' | cat -v | cut -c1-220
