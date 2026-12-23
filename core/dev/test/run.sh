#!/bin/sh
# Host-side mock-import unit test of core/dev.  Usage: core/dev/test/run.sh [extra cc flags, e.g. -fsanitize=address,undefined]
# Three builds: the default one (write-through, every tier but the PS5), the write-back one (-DLKL_TARGET_BLK_WB_BYTES, -DWB_TESTS: the write-back cache tests) and the per-disk
# profile one (-DLKL_TARGET_PROF_BLK=1, -DPROF_TESTS: the blkdiag counters of the whole-block writer).
# Prints the cc/exit status; exit status is the test's.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${DEV_TEST_OUT:-/tmp/lkl-dev-host-test}
mkdir -p "$out"
build() {
    name=$1; shift
    cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_DEV_TEST -DLKL_CORE_TEST=1 -DBALLOON_TICK_MS=100u -DBALLOON_HOLD_SOFT=3u -DBALLOON_HOLD_HARD=6u -DBALLOON_REGROW_TICKS=12u \
       -DBALLOON_STUCK_TICKS=4u -DBALLOON_STALE_STATS_MS=600u -DBALLOON_STARVED_TICKS=30u -DBALLOON_THRASH_WINDOW_MS=300u -DBALLOON_THRASH_HOLD_MS=800u "$@" \
       -I"$root/core/include" -I"$root/core/host" -I"$root/core/dev" -I"$root/core/bridge" -I"$root/kernel/arch/lkl/include" "$root/core/host/host_ft.c" \
       "$root"/core/dev/dev_*.c "$root/core/host/host_mw.c" "$here/dev_blk_host.c" -lpthread -o "$out/$name"
}
build dev_blk_host "$@"
build dev_blk_host_wb -DLKL_TARGET_BLK_WB_BYTES=131072 -DWB_TESTS -Wno-unused-function "$@"
build dev_blk_host_prof -DLKL_TARGET_PROF_BLK=1 -DPROF_TESTS -Wno-unused-function "$@"
"$out/dev_blk_host_prof"
"$out/dev_blk_host_wb"
exec "$out/dev_blk_host"
