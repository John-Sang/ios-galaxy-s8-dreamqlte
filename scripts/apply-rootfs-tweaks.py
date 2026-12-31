#!/usr/bin/env python3
import os, sys, plistlib, stat

root = sys.argv[1]
assert os.path.isdir(os.path.join(root, 'System/Library/xpc')), root

def link_or_copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.lexists(dst):
        return False
    if os.path.islink(src):
        os.symlink(os.readlink(src), dst)
    else:
        os.link(src, dst)
    return True

# 1. dyld shared cache hardlinks
cache_rel = 'private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld'
src_cache = os.path.join(root, cache_rel)
dst_cache = os.path.join(root, 'System/Library/Caches/com.apple.dyld')
os.makedirs(dst_cache, exist_ok=True)
n = 0
if os.path.isdir(src_cache):
    for name in os.listdir(src_cache):
        if link_or_copy(os.path.join(src_cache, name), os.path.join(dst_cache, name)):
            n += 1
print('dyld cache links', n)

# 2. cryptex files missing from OS root
nlink = 0
for c in ('OS', 'App'):
    croot = os.path.join(root, 'private/preboot/Cryptexes', c)
    if not os.path.isdir(croot):
        continue
    for dp, dn, fn in os.walk(croot):
        rel = os.path.relpath(dp, croot)
        if rel == '.':
            rel = ''
        if rel.startswith('System/Library/Caches/com.apple.dyld'):
            continue
        for name in fn:
            r = os.path.join(rel, name) if rel else name
            dst = os.path.join(root, r)
            if not os.path.lexists(dst):
                if link_or_copy(os.path.join(dp, name), dst):
                    nlink += 1
print('cryptex extra links', nlink)

# 3. logd stores
db = os.path.join(root, 'private/var/db')
for rel, mode in (('diagnostics', 0o751), ('uuidtext', 0o755), ('diagnostics/timesync', 0o755)):
    p = os.path.join(db, rel)
    os.makedirs(p, exist_ok=True)
    os.chown(p, 272, 272)
    os.chmod(p, mode)
for rel in ('diagnostics', 'uuidtext', 'diagnostics/timesync'):
    p = os.path.join(db, rel, '.migrated')
    with open(p, 'wb'):
        pass
    os.chown(p, 272, 272)
    os.chmod(p, 0o644)

# 4. system keybag
kbdir = os.path.join(root, 'private/var/keybags')
os.makedirs(kbdir, exist_ok=True)
os.chown(kbdir, 0, 0)
os.chmod(kbdir, 0o700)
kb = os.path.join(kbdir, 'systembag.kb')
content = (b'<?xml version="1.0" encoding="UTF-8"?>\n'
           b'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
           b'<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>\n')
with open(kb, 'wb') as f:
    f.write(content)
os.chown(kb, 0, 0)
os.chmod(kb, 0o600)

# 5. final sanity
for p in ('sbin/launchd', 'System/Library/CoreServices/SpringBoard.app/SpringBoard',
          'System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64'):
    full = os.path.join(root, p)
    print(p, 'OK' if os.path.exists(full) else 'MISSING')
    assert os.path.exists(full), p
print('apply-rootfs-tweaks DONE')