#!/bin/bash
# usage: refresh-and-boot.sh <build-log> <run-name> [wait-seconds]
# copies the ramdisk build's kernel+boot-args out of the VM, repacks the initrd, boots it in the patched QEMU and prints the console
B=/Volumes/Untitled/PD-pi3-port; LOG=$1; RUN=$2; WAIT=${3:-90}
OUT=$(grep -B1 "^NIX_EXIT=0" $LOG | grep "^/nix/store" | head -1)
echo "ramdisk out=$OUT"
orb -m puredarwin-build bash -c "cp -L $OUT/kernel $OUT/boot-args.txt $B/artifacts/ramdisk-bcm2837/ && chmod u+w $B/artifacts/ramdisk-bcm2837/*"
$B/vm/scripts/make-initrd.sh $B/artifacts/ramdisk-bcm2837 $B/artifacts/ramdisk-bcm2837/initrd.cpio | tail -1 | cut -c1-100
D=$B/vm/runs/$RUN; rm -rf $D
$B/vm/scripts/run-pi3b-direct.sh $D -display none > $D.err 2>&1 &
QPID=$!
sleep $WAIT
python3 $B/vm/scripts/qmon.py $D/mon.sock "shot:$D/screen.png"
(printf 'info registers\n'; sleep 2) | nc -U $D/mon.sock 2>/dev/null | tr -d '\r' | grep -E "^ ?PC=" | head -1
echo "qemu pid $QPID (left running: kill $QPID)"
