# XNU changes for dreamqlte

- `patches/0001-xnu-8796-sweet-dreamqlte.patch` — diff of all modified tracked files against upstream `xnu-8796.141.3` (base commit `f439d12 upstream` in the build tree).
- `files/` — new files added to the tree (Sweet drivers, DREAMQLTE/A5XELTE configs and headers, crypto/pthread/HFS shims, etc.).
- `apply.sh` — applies both onto a clean XNU tree.

```sh
tar xzf xnu-8796.141.3.tar.gz
./apply.sh xnu-8796.141.3
```

Build with `../scripts/kbuild.sh` after fixing absolute paths in `scripts/env.sh` and `scripts/kbuild.sh`.
