#!/bin/sh
# Build the release PS5 core blob from this tree with ps5/release/core.env.
# usage: [LKL_SOURCE=/path/to/lkl/linux] [CORE_JOBS=N] [CORE_SMP=0|1] [INNEROS_PROFILE=profiled|release] ps5/release/build-core.sh OUT_NAME
# output: build/OUT_NAME/lkl-core-ps5.blob; CORE_SMP defaults to 1 in core.env
# LKL_SOURCE must be github.com/lkl/linux checked out at the commit in kernel/.upstream (default: ~/lkl-freebsd/vendor/lkl).
set -eu
[ $# -ge 1 ] && [ $# -le 2 ] || { echo "usage: $0 OUT_NAME [core-kernel-identity]" >&2; exit 2; }
case ${2:-core-blob} in core-blob|core-kernel-identity) ;; *) exit 2 ;; esac
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
. ps5/release/core.env
src=${LKL_SOURCE:-$HOME/lkl-freebsd/vendor/lkl}
want=$(cat kernel/.upstream)
have=$(git -C "$src" rev-parse HEAD)
[ "$have" = "$want" ] || { echo "LKL source $src is at $have, kernel/.upstream wants $want" >&2; exit 2; }
exec make "${2:-core-blob}" PRIVATE= CORE_LKL_SOURCE="$src" CORE_JOBS="${CORE_JOBS:-8}" CORE_CC=gcc CORE_LD=ld CORE_OBJCOPY=objcopy \
  LKL_TARGET="$LKL_TARGET" PS5_CORE_STAGES="$PS5_CORE_STAGES" CORE_SMP="$CORE_SMP" \
  LKL_CORE_TEST="$LKL_CORE_TEST" CORE_CONTAINERS="$CORE_CONTAINERS" CORE_USBIP="$CORE_USBIP" INNEROS_PROFILE="$INNEROS_PROFILE" \
  CORE_OBJDUMP=objdump CORE_CONTAINER_IMAGE="${CORE_CONTAINER_IMAGE:-localhost/lklfb-ps5-build:latest}" \
  CORE_DIAG="$CORE_DIAG" KCFLAGS="$KCFLAGS" CORE_KERNEL_CACHE="${CORE_KERNEL_CACHE:-$HOME/.cache/lkl-core/kernel-v1}" CORE_KERNEL_CACHE_GB="${CORE_KERNEL_CACHE_GB:-12}" \
  CORE_BUILD="build/$1" PS5_EXTRA_CFLAGS="$PS5_EXTRA_CFLAGS"
