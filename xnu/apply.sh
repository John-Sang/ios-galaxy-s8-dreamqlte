#!/bin/bash
# Apply the dreamqlte XNU changes onto a clean xnu-8796.141.3 tree.
# usage: ./apply.sh /path/to/xnu-8796.141.3
set -euo pipefail
XNU_DIR=${1:?usage: apply.sh /path/to/xnu-8796.141.3}
HERE=$(cd "$(dirname "$0")" && pwd)
(
  cd "$XNU_DIR"
  if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git apply --whitespace=nowarn "$HERE/patches/0001-xnu-8796-sweet-dreamqlte.patch"
  else
    patch -p1 --forward < "$HERE/patches/0001-xnu-8796-sweet-dreamqlte.patch"
  fi
)
cp -a "$HERE/files/." "$XNU_DIR/"
echo "applied dreamqlte changes to $XNU_DIR"
