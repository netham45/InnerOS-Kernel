#!/bin/bash
# Builds a foreground-app diagnostic ELF that links the generic module-loader client library (ml_lib) from a PATCHED loader source tree
# (patch 89-ml-lib applied: build/ps5loader-<label>/src), with ps5_wayland's SDK + compat archive (read-only use; nothing written in ~/ps5_wayland).
# usage: [EXTRA="-DMODE_G1 -I/dir ... extra.c"] build_app.sh <loader src dir> <app.c> <out.elf>
set -euo pipefail
PSW=$HOME/ps5_wayland
SRC=$(realpath "$1"); APP=$(realpath "$2"); OUT=$(realpath -m "$3")
mkdir -p "$(dirname "$OUT")"
nice -n 19 "$PSW/.sdk/bin/prospero-clang" -O2 -g -Wall -Wextra -Wno-unused-function -Werror=implicit-function-declaration -pthread \
  -I"$PSW/common/ps5log" -I"$SRC/include" -I"$SRC" \
  ${EXTRA:-} "$APP" "$SRC/ml_lib1060.c" "$SRC/phase2_router1060.c" "$SRC/phase3_module1060.c" "$SRC/firmware_profile1060.c" "$SRC/loader_fw_table.c" "$SRC/kdlsym.c" "$SRC/paging.c" "$SRC/util.c" \
  "$PSW/common/ps5log/ps5log.c" -pthread -lkernel_sys -lSceSystemService \
  "$PSW/build/ps5/runtime/libps5wl-fd-compat.a" \
  -Wl,--wrap=fcntl,--wrap=dup3,--wrap=open,--wrap=openat,--wrap=shm_open -Wl,--wrap=socket,--wrap=socketpair,--wrap=accept4,--wrap=recvmsg,--wrap=mkostemp,--wrap=pipe2,--wrap=ppoll \
  -o "$OUT"
sha256sum "$OUT"
