#!/bin/bash
set -euo pipefail
BASE=/home/user/work/ios-s8/out/iosroot-build
W=$BASE/work
IMG=$BASE/iosroot-16.7.16-final.hfs
H=$BASE/hfsmnt
GF=(sudo -E env LD_PRELOAD=/tmp/nolock.so LIBGUESTFS_BACKEND=direct LIBGUESTFS_BACKEND_SETTINGS=force_tcg)

echo "[$(date)] ensure APFS mounts"
for n in sysos appos; do
  mkdir -p "$W/$n"
  mountpoint -q "$W/$n" || sudo /home/user/work/apfs-fuse/build/apfs-fuse "$W/${n}.dmg" "$W/$n"
done

echo "[$(date)] create cryptex directories"
printf 'mkdir-p /private/preboot/Cryptexes/OS\nmkdir-p /private/preboot/Cryptexes/App\n' > /tmp/gfmkdir
"${GF[@]}" guestfish --rw -a "$IMG" -m /dev/sda:/:force -f /tmp/gfmkdir

echo "[$(date)] stream SystemOS cryptex"
sudo tar -C "$W/sysos/root" -cf - . | "${GF[@]}" guestfish --rw -a "$IMG" -m /dev/sda:/:force tar-in /dev/stdin /private/preboot/Cryptexes/OS

echo "[$(date)] stream AppOS cryptex"
sudo tar -C "$W/appos/root" -cf - . | "${GF[@]}" guestfish --rw -a "$IMG" -m /dev/sda:/:force tar-in /dev/stdin /private/preboot/Cryptexes/App

echo "[$(date)] guestmount HFS image"
mkdir -p "$H"
"${GF[@]}" guestmount --rw -a "$IMG" -m /dev/sda:/:force "$H"

echo "[$(date)] apply links/logd/keybag"
sudo python3 /home/user/work/ios-s8/apply-rootfs-tweaks.py "$H"

echo "[$(date)] sweet-root-tweaks"
sudo python3 /home/user/work/iosxs8/tools/sweet-root-tweaks.py "$H"

echo "[$(date)] sync and unmount"
sync
sudo fusermount -u "$H" || sudo umount "$H" || true
for i in 1 2 3 4 5; do
  mount | grep -q " $H " || break
  sleep 2
done
if mount | grep -q " $H "; then
  echo "still mounted: $H" >&2
  exit 1
fi

echo "[$(date)] fsck hfs+"
fsck.hfsplus -f -y "$IMG" | grep -v 'Illegal name' || true
fsck.hfsplus -f -n "$IMG"

echo "[$(date)] finish DONE"
ls -lh "$IMG"
du -h "$IMG"