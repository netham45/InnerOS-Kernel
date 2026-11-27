#!/bin/sh
# Host unit test of core/vec against mock FreeBSD structures; runs the 11.4 and 14.4 layout variants.
# vec_fast.c is not linked here (vec_host.c stubs vec_fast_try to drive the dispatcher's fast branch; tests/core_vec_fast_glue_host.c covers the real one).
# Usage: core/vec/test/run.sh [extra cc flags, e.g. -fsanitize=address,undefined]
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${VEC_TEST_OUT:-/tmp/lkl-vec-host-test}
mkdir -p "$out"
for variant in 11 14; do
  def=; [ $variant = 14 ] && def=-DMOCK_14
  cc -std=gnu11 -O1 -g -Wall -Wextra -DLKL_VEC_TEST $def "$@" \
     -I"$root/core/include" -I"$root/core/host" -I"$root/core/vec" -I"$root/core/dev" -I"$root/core/vec/test" -I"$root/kernel/arch/lkl/include" \
     $(ls "$root"/core/vec/vec_*.c | grep -v /vec_fast.c) "$root/core/dev/dev_errno.c" "$here/vec_host.c" -lpthread -o "$out/vec_host_$variant"
  "$out/vec_host_$variant"
done
