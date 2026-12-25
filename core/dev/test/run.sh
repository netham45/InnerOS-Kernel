#!/bin/sh
# Host-side mock-import unit test of core/dev.  Usage: core/dev/test/run.sh [extra cc flags, e.g. -fsanitize=address,undefined]
# Every build takes the console's options (core/include/lkl_target.h) except where said here.  Three builds: the write-through one (-DLKL_TARGET_BLK_WB_BYTES=0: its cases check
# that each write is in the backend before the guest is answered, which the console's 4 MiB write-back ring does not do), the write-back one (a 128 KiB ring, so the tests can fill
# it, and -DWB_TESTS: the write-back cache tests) and the per-disk
# profile one (write-through, as its counters' cases expect; -DLKL_TARGET_PROF_BLK=1, -DPROF_TESTS: the blkdiag counters of the whole-block writer).
# Prints the cc/exit status; exit status is the test's.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${DEV_TEST_OUT:-/tmp/lkl-dev-host-test}
mkdir -p "$out"
build() {
    name=$1; shift
    cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_DEV_TEST -DLKL_CORE_TEST=1 "$@" \
       -I"$root/core/include" -I"$root/core/host" -I"$root/core/dev" -I"$root/core/bridge" -I"$root/core/net" -I"$root/kernel/arch/lkl/include" "$root/core/host/host_ft.c" \
       "$root"/core/dev/dev_*.c "$root/core/host/host_mw.c" "$here/dev_blk_host.c" -lpthread -o "$out/$name"
}
build dev_blk_host -DLKL_TARGET_BLK_WB_BYTES=0 "$@"
build dev_blk_host_wb -DLKL_TARGET_BLK_WB_BYTES=131072 -DWB_TESTS -Wno-unused-function "$@"
build dev_blk_host_prof -DLKL_TARGET_BLK_WB_BYTES=0 -DLKL_TARGET_PROF_BLK=1 -DPROF_TESTS -Wno-unused-function "$@"
"$out/dev_blk_host_prof"
"$out/dev_blk_host_wb"
exec "$out/dev_blk_host"
