#!/bin/sh
# Host-side mock-import unit test of core/dev.  Usage: core/dev/test/run.sh [extra cc flags, e.g. -fsanitize=address,undefined]
# Two builds: the default one (write-through, every tier but the PS5) and the write-back one (-DLKL_TARGET_BLK_WB_BYTES, -DWB_TESTS: the write-back cache tests).
# Prints the cc/exit status; exit status is the test's.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${DEV_TEST_OUT:-/tmp/lkl-dev-host-test}
mkdir -p "$out"
build() {
    name=$1; shift
    cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_DEV_TEST "$@" \
       -I"$root/core/include" -I"$root/core/host" -I"$root/core/dev" -I"$root/core/bridge" -I"$root/kernel/arch/lkl/include" "$root/core/host/host_ft.c" \
       "$root"/core/dev/dev_*.c "$root/core/host/host_mw.c" "$here/dev_blk_host.c" -lpthread -o "$out/$name"
}
build dev_blk_host "$@"
build dev_blk_host_wb -DLKL_TARGET_BLK_WB_BYTES=131072 -DWB_TESTS -Wno-unused-function "$@"
"$out/dev_blk_host_wb"
exec "$out/dev_blk_host"
