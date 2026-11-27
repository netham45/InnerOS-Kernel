#!/bin/bash
# Builds ps5_wayland's isolated foreground-app launch driver (launcher/diagnostic.c, the `launcher/test.sh --diagnostic-elf` flow) with
# OUR bounded diagnostic ELF embedded, entirely outside ~/ps5_wayland (read-only use of its sources, SDK and compat archive).
# usage: build_driver.sh <diagnostic.elf> <out driver.elf> [seconds]
set -euo pipefail
PSW=$HOME/ps5_wayland
DIAG=$(realpath "$1"); OUT=$(realpath -m "$2"); SECS=${3:-75}
W=$(dirname "$OUT")/driver-work; rm -rf "$W"; mkdir -p "$W"; cp "$DIAG" "$W/diagnostic.elf"
cd "$W"
nice -n 19 "$PSW/.sdk/bin/prospero-clang" -O2 -g -Wall -Wextra -pthread -I"$PSW/common/ps5log" -I"$PSW/launcher/vendor" -I"$PSW/launcher" -I"$W" \
  -DPS5WL_DIAGNOSTIC_SECONDS="$SECS" \
  "$PSW/launcher/diagnostic.c" "$PSW/launcher/hbldr.c" "$PSW/launcher/fs.c" "$PSW/launcher/vendor/elfldr.c" "$PSW/launcher/vendor/pt.c" "$PSW/common/ps5log/ps5log.c" \
  -pthread -lkernel_sys -lSceSystemService -lSceUserService -lSceAppInstUtil \
  "$PSW/build/ps5/runtime/libps5wl-fd-compat.a" \
  -Wl,--wrap=fcntl,--wrap=dup3,--wrap=open,--wrap=openat,--wrap=shm_open -Wl,--wrap=socket,--wrap=socketpair,--wrap=accept4,--wrap=recvmsg,--wrap=mkostemp,--wrap=pipe2,--wrap=ppoll \
  -o "$OUT"
sha256sum "$OUT" "$DIAG"
