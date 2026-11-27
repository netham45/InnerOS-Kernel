#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${LKLFB_PS5_BUILD_ENV:-} != 1 ]]; then
    exec "$root/ps5/env/run" "$0" "$@"
fi
compiler=$1
shift
sdk=${PS5_PAYLOAD_SDK:-$root/.sdk}
compat_include=$root/ps5/compat/include
link=1
shared=0
for arg in "$@"; do
    case "$arg" in
        -c|-S|-E|-M|-MM|-fsyntax-only|--version|-dump*|-print-*|--print-*) link=0 ;;
        -shared|--shared|-Wl,-shared|-Wl,--shared) shared=1 ;;
    esac
done
if (( ! link )); then exec "$sdk/bin/$compiler" -I"$compat_include" "$@"; fi
"$root/ps5/cross/bootstrap-compat.sh"
mapfile -t syscall_wrap_flags < "$root/build/ps5/syscall-wrap.flags"
loader_flags=()
if (( shared )); then
    loader_flags+=("-Wl,--dynamic-list=$root/ps5/cross/public-loader.dyn")
fi
exec "$sdk/bin/$compiler" -I"$compat_include" "$@" "${loader_flags[@]}" "$root/build/ps5/libps5compat.a" \
    "${syscall_wrap_flags[@]}" \
    -Wl,--wrap=fcntl,--wrap=dup3,--wrap=open,--wrap=openat,--wrap=shm_open,--wrap=shm_unlink,--wrap=memfd_create \
    -Wl,--wrap=socket,--wrap=socketpair,--wrap=accept4,--wrap=recvmsg,--wrap=mkostemp,--wrap=pipe2,--wrap=kqueue1,--wrap=ppoll
