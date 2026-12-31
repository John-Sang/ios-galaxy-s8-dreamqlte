#!/bin/bash
set -euo pipefail
BASE=/home/user/work/ios-s8/out/iosroot-build
STAGE=$BASE/stage
WORK=$BASE/work
DMG=/home/user/work/ipsw/ios16.7.16
APFS=/home/user/work/apfs-fuse/build/apfs-fuse
mkdir -p "$STAGE" "$WORK"
mounts=()
cleanup() {
  set +e
  for m in "${mounts[@]}"; do
    mountpoint -q "$m" && sudo fusermount -u "$m"
  done
}
trap cleanup EXIT

mount_apfs() {
  local img=$1 name=$2
  ln -sf "$img" "$WORK/$name.dmg"
  mkdir -p "$WORK/$name"
  sudo "$APFS" "$WORK/$name.dmg" "$WORK/$name"
  mounts+=("$WORK/$name")
  sleep 0.2
}

echo "[$(date)] mount APFS dmgs"
mount_apfs "$DMG/087-86698-044.dmg" os
mount_apfs "$DMG/087-86593-047.dmg" sysos
mount_apfs "$DMG/087-86715-047.dmg" appos

echo "[$(date)] copy OS root"
sudo rsync -aH --numeric-ids "$WORK/os/root/" "$STAGE/"

echo "[$(date)] copy SystemOS cryptex"
sudo mkdir -p "$STAGE/private/preboot/Cryptexes/OS"
sudo rsync -aH --numeric-ids "$WORK/sysos/root/" "$STAGE/private/preboot/Cryptexes/OS/"

echo "[$(date)] copy AppOS cryptex"
sudo mkdir -p "$STAGE/private/preboot/Cryptexes/App"
sudo rsync -aH --numeric-ids "$WORK/appos/root/" "$STAGE/private/preboot/Cryptexes/App/"

echo "[$(date)] hardlink shared cache"
sudo mkdir -p "$STAGE/System/Library/Caches/com.apple.dyld"
for f in "$STAGE/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld"/*; do
  [ -e "$f" ] || continue
  sudo ln -f "$f" "$STAGE/System/Library/Caches/com.apple.dyld/${f##*/}"
done

echo "[$(date)] hardlink extra cryptex files"
for c in OS App; do
  (cd "$STAGE/private/preboot/Cryptexes/$c" && sudo find . ! -type d ! -path './System/Library/Caches/com.apple.dyld/*') |
  while IFS= read -r f; do
    f=${f#./}
    if ! sudo test -e "$STAGE/$f" && ! sudo test -L "$STAGE/$f"; then
      sudo mkdir -p "$STAGE/$(dirname "$f")"
      src="$STAGE/private/preboot/Cryptexes/$c/$f"
      if sudo test -L "$src"; then
        sudo cp -P "$src" "$STAGE/$f"
      else
        sudo ln "$src" "$STAGE/$f"
      fi
    fi
  done
done

echo "[$(date)] logd stores + keybag"
db="$STAGE/private/var/db"
sudo mkdir -p "$db/diagnostics/timesync" "$db/uuidtext"
sudo chown 272:272 "$db/diagnostics" "$db/uuidtext" "$db/diagnostics/timesync"
sudo chmod 0751 "$db/diagnostics"
sudo chmod 0755 "$db/uuidtext" "$db/diagnostics/timesync"
for d in diagnostics uuidtext diagnostics/timesync; do
  sudo touch "$db/$d/.migrated"
  sudo chown 272:272 "$db/$d/.migrated"
  sudo chmod 0644 "$db/$d/.migrated"
done
sudo mkdir -p "$STAGE/private/var/keybags"
sudo chown 0:0 "$STAGE/private/var/keybags"
sudo chmod 0700 "$STAGE/private/var/keybags"
printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' \
  '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
  '<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>' |
  sudo tee "$STAGE/private/var/keybags/systembag.kb" >/dev/null
sudo chown 0:0 "$STAGE/private/var/keybags/systembag.kb"
sudo chmod 0600 "$STAGE/private/var/keybags/systembag.kb"

echo "[$(date)] tweaks"
sudo python3 /home/user/work/iosxs8/tools/sweet-root-tweaks.py "$STAGE"

echo "[$(date)] verify"
sudo test -f "$STAGE/sbin/launchd"
sudo test -f "$STAGE/System/Library/CoreServices/SpringBoard.app/SpringBoard"
sudo test -f "$STAGE/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
sudo du -sh "$STAGE"
echo "[$(date)] stage DONE"