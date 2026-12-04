#!/usr/bin/env bash
# Builds m4rvm.so and the Linux package: dist/m4board-rvm-linux-<version>.tar.gz
#   linux/build-linux.sh /path/to/M4ROM.ROM  packs the ROM in (as the release does)
#   linux/build-linux.sh                     without the ROM: install.sh asks for it
# Needs gcc. The package holds install.sh, the README and the lua/ tree with the library (and ROM).
set -euo pipefail
rom=${1:-}
[ -z "$rom" ] || [ -f "$rom" ] || { echo "ROM not found: $rom" >&2; exit 1; }
top=$(cd "$(dirname "$0")/.." && pwd)
ver=$(sed -n 's/^VERSION=//p' "$top/linux/install.sh")
name=m4board-rvm-linux-$ver
build=$top/build/linux
stage=$build/$name
misc=lua/rvm/machine/amstradcpc/devices/misc

rm -rf "$stage"
mkdir -p "$stage/$misc/m4" "$top/dist"
gcc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -shared -fPIC -fvisibility=hidden \
    -o "$build/m4rvm.so" "$top/src/m4rvm.c" -ldl -lpthread
cp -r "$top/lua/rvm" "$stage/lua/"
cp "$build/m4rvm.so" "$stage/$misc/m4/m4rvm.so"
[ -z "$rom" ] || cp "$rom" "$stage/$misc/m4/M4ROM.ROM"
cp "$top/linux/install.sh" "$stage/install.sh"
cp "$top/README.md" "$stage/README.md"
# Lua and shell files may have been edited on Windows
find "$stage" -type f \( -name '*.lua' -o -name '*.sh' -o -name '*.md' \) -exec sed -i 's/\r$//' {} +
chmod 755 "$stage/install.sh"
tar -C "$build" -czf "$top/dist/$name.tar.gz" "$name"
echo "Built $top/dist/$name.tar.gz"
