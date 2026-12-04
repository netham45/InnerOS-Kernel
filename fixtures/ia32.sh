#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Run on a reference Linux build host, then copy the output directory into LKL.
# Requires binutils, gcc-multilib and libc6-dev-i386 (Ubuntu package names).
set -eu
mode=${1:-build}
out=${2:-/tmp/lkl-ia32-fixtures}
case "$mode" in
build)
    src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    mkdir -p "$out"
    as --32 "$src/ia32_hello.S" -o "$out/hello.o"
    ld -m elf_i386 -static "$out/hello.o" -o "$out/hello-static"
    as --32 "$src/ia32_entry.S" -o "$out/entry.o"
    ld -m elf_i386 -static "$out/entry.o" -o "$out/entry"
    as --32 "$src/ia32_exec.S" -o "$out/exec64.o"
    ld -m elf_i386 -static "$out/exec64.o" -o "$out/exec64"
    as --32 "$src/ia32_signal.S" -o "$out/signal.o"
    ld -m elf_i386 -static "$out/signal.o" -o "$out/signal"
    as --32 "$src/ia32_vdso_bridge.S" -o "$out/vdso-bridge.o"
    ld -m elf_i386 -static "$out/vdso-bridge.o" -o "$out/vdso-bridge"
    "${CC:-gcc}" -m64 -O2 -g -Wall -Wextra -Werror -static \
        "$src/ia32_trace.c" -o "$out/ia32-trace"
    "${CC:-gcc}" -m64 -O2 -g -Wall -Wextra -Werror \
        "$src/forkbench.c" -o "$out/forkbench64"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror -pthread \
        "$src/ia32_process.c" -o "$out/process-dynamic"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror -pthread -static \
        "$src/ia32_process.c" -o "$out/process-static"
    "${CC:-gcc}" -m32 -O1 -g -Wall -pthread "$src/ia32_tls3.c" -o "$out/ia32-tls3"
    "${CC:-gcc}" -m32 -O1 -Wall -static -nostdlib -fno-stack-protector -fno-pic -no-pie "$src/ia32_tls3_raw.c" -o "$out/ia32-tls3-raw"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror -pthread \
        "$src/ia32_migrate.c" -o "$out/ia32-migrate"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror \
        "$src/ia32_layout.c" -o "$out/abi-layout32"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror -D_TIME_BITS=64 \
        "$src/ia32_layout.c" -o "$out/abi-layout32-time64"
    "${CC:-gcc}" -m64 -O2 -g -Wall -Wextra -Werror \
        "$src/ia32_layout.c" -o "$out/abi-layout64"
    "${CC:-gcc}" -m32 -O2 -g -Wall -Wextra -Werror -static \
        "$src/ia32_uid16.c" -o "$out/ia32-uid16"
    for bits in 32 64; do
        for fixture in ldt_read_efault exec_txtbsy exec_noexec exec_txtbsy_leak; do
            "${CC:-gcc}" -m$bits -O2 -g -Wall -Wextra -Werror -static \
                "$src/$fixture.c" -o "$out/$fixture$bits"
        done
    done
    for bits in 32 64; do
        "${CC:-gcc}" -m$bits -O2 -g -Wall -Wextra -Werror \
            "$src/exec_txtbsy_leak.c" -o "$out/exec_txtbsy_leak${bits}d"
    done
    rm -f "$out/hello.o" "$out/entry.o" "$out/exec64.o" "$out/signal.o" "$out/vdso-bridge.o"
    ;;
build-windows)
    src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    mkdir -p "$out"
    "${MINGW32_CC:-i686-w64-mingw32-gcc}" -O2 -g -Wall -Wextra -Werror -static \
        "$src/ia32_win_hello.c" -o "$out/hello.exe"
    ;;
run)
    "$out/hello-static"
    "$out/entry"
    "$out/process-static" exec-entry "$out/entry"
    "$out/signal"
    "$out/vdso-bridge"
    "$out/exec64"
    "$out/ia32-trace" "$out/exec64"
    "$out/ia32-trace" --entry "$out/entry"
    "$out/process-dynamic" hello
    "$out/process-dynamic" vdso-clock
    "$out/process-dynamic"
    "$out/process-static"
    "$out/ia32-tls3" all
    "$out/ia32-tls3" ldtalias
    "$out/ia32-tls3-raw"
    "$out/abi-layout32"
    "$out/abi-layout32-time64"
    "$out/abi-layout64"
    for ld in /lib/i386-linux-gnu/ld-linux.so.2 /lib/ld-linux.so.2; do [ -x "$ld" ] && { "$ld" --version; break; }; done
    # ABI-compat regressions that need root (16-bit uid ids, exec text denial, LDT reads, ENOEXEC); IA32_SUDO='' when already root
    ${IA32_SUDO-sudo -n} "$out/ia32-uid16"
    for bits in 32 64; do
        ${IA32_SUDO-sudo -n} "$out/ldt_read_efault$bits"
        ${IA32_SUDO-sudo -n} "$out/exec_txtbsy$bits"
        ${IA32_SUDO-sudo -n} "$out/exec_noexec$bits"
        ${IA32_SUDO-sudo -n} "$out/exec_txtbsy_leak$bits"
        ${IA32_SUDO-sudo -n} "$out/exec_txtbsy_leak${bits}d"
    done
    ;;
native-gs)
    exec "$out/process-dynamic" native-gs-sigreturn
    ;;
bridge)
    exec "$out/vdso-bridge"
    ;;
*) echo "usage: sh fixtures/ia32.sh build|build-windows|run|native-gs|bridge [output-directory]" >&2; exit 2 ;;
esac
