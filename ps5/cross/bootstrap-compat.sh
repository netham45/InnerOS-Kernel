#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${LKLFB_PS5_BUILD_ENV:-} != 1 ]]; then
    exec "$root/ps5/env/run" "$0" "$@"
fi
sdk=${PS5_PAYLOAD_SDK:-$root/.sdk}
identity=$sdk
if [[ -f $sdk/.ps5-sdk-sha256 ]]; then
    identity+=" $(<"$sdk/.ps5-sdk-sha256")"
fi
source_file=$root/ps5/compat/fd_compat.c
ppoll_source=$root/ps5/compat/ppoll_compat.c
include_dir=$root/ps5/compat/include
dprintf_source=$root/ps5/compat/dprintf.c
getline_source=$root/ps5/compat/getline.c
syscall_generator=$root/ps5/compat/generate_syscall_stubs.py
out=$root/build/ps5
mkdir -p "$out"
(
    flock 9
    archive=$out/libps5compat.a
    if [[ -s $archive && -s $out/syscall-wrap.flags &&
          -f $out/sdk.identity && $(<"$out/sdk.identity") == "$identity" &&
          $source_file -ot $archive && $ppoll_source -ot $archive &&
          $dprintf_source -ot $archive && $getline_source -ot $archive &&
          $include_dir/ps5compat.h -ot $archive &&
          $include_dir/sys/syscall.h -ot $archive &&
          $include_dir/sys/mman.h -ot $archive &&
          $include_dir/stdio.h -ot $archive &&
          $include_dir/sys/event.h -ot $archive &&
          $include_dir/spawn.h -ot $archive &&
          $syscall_generator -ot $archive &&
          $0 -ot $archive && $sdk/bin/prospero-clang -ot $archive ]]; then exit 0; fi
    stage=$(mktemp -d "$out/.compat.XXXXXX")
    trap 'rm -rf -- "$stage"' EXIT
    wrappers=(fcntl dup3 open openat shm_open shm_unlink memfd_create socket socketpair accept4 recvmsg mkostemp pipe2 kqueue1)
    objects=()
    for name in "${wrappers[@]}"; do
        object=$stage/$name.o
        "$sdk/bin/prospero-clang" -std=c11 -O2 -fPIC -fvisibility=hidden \
            -I"$include_dir" -D"PS5WL_WRAP_${name^^}" -c "$source_file" -o "$object"
        objects+=("$object")
    done
    "$sdk/bin/prospero-clang" -std=c11 -O2 -fPIC -fvisibility=hidden \
        -I"$include_dir" -c "$ppoll_source" -o "$stage/ppoll.o"
    objects+=("$stage/ppoll.o")
    "$sdk/bin/prospero-clang" -std=c11 -O2 -fPIC -fvisibility=hidden \
        -I"$include_dir" -c "$dprintf_source" -o "$stage/dprintf.o"
    objects+=("$stage/dprintf.o")
    "$sdk/bin/prospero-clang" -std=c11 -O2 -fPIC -fvisibility=hidden \
        -I"$include_dir" -c "$getline_source" -o "$stage/getline.o"
    objects+=("$stage/getline.o")
    python3 "$syscall_generator" \
        --nm "$sdk/bin/llvm-nm" \
        --archive "$sdk/target/lib/libc.a" \
        --header "$sdk/target/include/sys/syscall.h" \
        --output "$stage/syscalls.S" \
        --wrap-flags "$out/syscall-wrap.flags"
    "$sdk/bin/prospero-clang" -fPIC -c "$stage/syscalls.S" \
        -o "$stage/syscalls.o"
    objects+=("$stage/syscalls.o")
    "$sdk/bin/prospero-ar" rcs "$stage/libps5compat.a" "${objects[@]}"
    mv "$stage/libps5compat.a" "$archive"
    printf '%s' "$identity" > "$out/sdk.identity"
) 9>"$out/compat.lock"
