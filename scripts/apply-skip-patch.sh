#!/bin/sh
# usage: adb push rootfs-skip-patch.bin /tmp/ then adb shell sh /tmp/apply-skip-patch.sh
set -e
DEV=/dev/block/bootdevice/by-name/userdata
P=/tmp/rootfs-skip-patch.bin
i=0
for blk in 0 59 183681 1917115 1917116 2009516 2012114 2012115; do
  dd if=$P of=$DEV bs=4096 skip=$i seek=$blk count=1 conv=notrunc 2>/dev/null
  i=$((i+1))
done
sync
echo PATCHED
