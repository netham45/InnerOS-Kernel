#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [[ ${LKLFB_PS5_BUILD_ENV:-} != 1 ]]; then
    exec "$root/ps5/env/run" "$0" "$@"
fi
out=$root/build/ps5/native-compat-test
mkdir -p "$out"
objects=()
wrappers=(fcntl dup3 open openat shm_open shm_unlink memfd_create socket socketpair accept4 recvmsg mkostemp pipe2 kqueue1)
flags=()
for name in "${wrappers[@]}"; do
    clang -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror \
        -I"$root/ps5/compat/include" -D"PS5WL_WRAP_${name^^}" -c "$root/ps5/compat/fd_compat.c" -o "$out/$name.o"
    objects+=("$out/$name.o")
    flags+=("-Wl,--wrap=$name")
done
clang -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -pthread \
    -I"$root/ps5/compat/include" -c "$root/ps5/compat/ppoll_compat.c" -o "$out/ppoll.o"
objects+=("$out/ppoll.o")
clang -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror \
    -I"$root/ps5/compat/include" -c "$root/ps5/compat/dprintf.c" \
    -o "$out/dprintf.o"
objects+=("$out/dprintf.o")
clang -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror \
    -I"$root/ps5/compat/include" -c "$root/ps5/compat/getline.c" \
    -o "$out/getline.o"
objects+=("$out/getline.o")
flags+=("-Wl,--wrap=ppoll")
llvm-ar rcs "$out/libps5compat.a" "${objects[@]}"
clang -std=c11 -O2 -Wall -Wextra -Werror -I"$root/ps5/compat/include" \
    "$root/ps5/compat/test_fd_compat.c" \
    "$out/libps5compat.a" "${flags[@]}" -o "$out/test-fd-compat"
"$out/test-fd-compat"
clang -std=c11 -O2 -Wall -Wextra -Werror -I"$root/ps5/compat/include" \
    "$root/ps5/compat/test_dprintf.c" "$out/libps5compat.a" \
    -o "$out/test-dprintf"
"$out/test-dprintf"
clang -std=c11 -O2 -Wall -Wextra -Werror -I"$root/ps5/compat/include" \
    "$root/ps5/compat/test_getline.c" "$out/getline.o" \
    -o "$out/test-getline"
"$out/test-getline"
clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    -I"$root/ps5/compat/include" "$root/ps5/compat/test_ppoll_compat.c" \
    "$out/libps5compat.a" "${flags[@]}" -ldl -o "$out/test-ppoll-compat"
"$out/test-ppoll-compat"
printf '#include <sys/syscall.h>\nlong bad = SYS_wait6;\n' >"$out/test-forbidden-syscall.c"
if clang -std=c11 -I"$root/ps5/compat/include" -c \
    "$out/test-forbidden-syscall.c" -o "$out/test-forbidden-syscall.o" \
    >"$out/test-forbidden-syscall.log" 2>&1; then
    echo "forbidden syscall overlay accepted SYS_wait6" >&2
    exit 1
fi
grep -q "array size is negative" "$out/test-forbidden-syscall.log"
printf '#include <unistd.h>\n#include <sys/syscall.h>\nint main(void) { return (int)syscall(600); }\n' \
    >"$out/test-forbidden-literal.c"
if clang -std=c11 -I"$root/ps5/compat/include" -c \
    "$out/test-forbidden-literal.c" -o "$out/test-forbidden-literal.o" \
    >"$out/test-forbidden-literal.log" 2>&1; then
    echo "forbidden syscall overlay accepted literal 600" >&2
    exit 1
fi
grep -q "firmware-private" "$out/test-forbidden-literal.log"
