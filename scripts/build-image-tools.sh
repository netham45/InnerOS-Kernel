#!/bin/sh
# Reference-host data provisioning only; never executes the Linux runtime.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
[ "$(uname -s)" = Linux ] || { echo 'image tools: Linux provisioning host required' >&2; exit 1; }
python3 "$ROOT/scripts/source-fetch.py" --image-tools
OUTPUT=$ROOT/build/image-tools
mkdir -p "$OUTPUT"
python3 -c 'import ctypes; ctypes.CDLL("libarchive.so.13")'
# Upstream supports dlopen without development headers. Select that path
# explicitly when the host has only the versioned runtime library.
(cd "$OUTPUT" && CPPFLAGS="-DCONFIG_DLOPEN_LIBARCHIVE=1" \
    "$ROOT/vendor/e2fsprogs/configure" \
    --enable-nls --enable-libuuid --enable-libblkid --with-libarchive)
make -C "$OUTPUT" -j4
"$OUTPUT/misc/mke2fs" -V
