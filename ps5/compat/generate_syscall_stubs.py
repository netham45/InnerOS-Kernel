#!/usr/bin/env python3
"""Replace the SDK libc's raw syscall stubs with errno-correct stubs."""

import argparse
import pathlib
import re
import subprocess


def syscall_symbols(nm: pathlib.Path, archive: pathlib.Path) -> dict[str, int]:
    output = subprocess.run(
        [str(nm), "--defined-only", "--format=posix", str(archive)],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    symbols: dict[str, int] = {}
    in_syscalls = False
    for line in output.splitlines():
        if line.endswith(":"):
            in_syscalls = line == "syscalls.o:"
            continue
        if not in_syscalls or not line:
            continue
        fields = line.split()
        if len(fields) != 4 or fields[1] != "T":
            continue
        symbols[fields[0]] = int(fields[3], 16)
    if len(symbols) < 200:
        raise SystemExit(f"expected at least 200 SDK syscall stubs, found {len(symbols)}")
    for name, size in symbols.items():
        expected = 0x1B if name in {"syscall", "__syscall"} else 0xE
        if size != expected:
            raise SystemExit(
                f"SDK syscall stub {name} has unexpected size {size:#x}, expected {expected:#x}"
            )
    return symbols


def syscall_numbers(header: pathlib.Path) -> dict[str, int]:
    definitions: dict[str, int] = {}
    pattern = re.compile(r"^#define\s+SYS_([A-Za-z0-9_]+)\s+([0-9]+)\s*$")
    for line in header.read_text().splitlines():
        match = pattern.match(line)
        if match:
            definitions[match.group(1)] = int(match.group(2))
    return definitions


def ordinary_stub(name: str, number: int) -> list[str]:
    symbol = f"__wrap_{name}"
    success = f".Lsuccess_{name}"
    lines = [
        f'.section .text.{symbol},"ax",@progbits',
        ".p2align 4",
        f".globl {symbol}",
        f".type {symbol},@function",
        f"{symbol}:",
        f"    movq ${number}, %rax",
        "    movq %rcx, %r10",
        "    syscall",
        f"    jnc {success}",
        "    pushq %rax",
        "    callq __error@PLT",
        "    popq %rcx",
        "    movl %ecx, (%rax)",
        "    movq $-1, %rax",
        "    retq",
        f"{success}:",
    ]
    if name in {"fork", "vfork", "rfork"}:
        lines += [
            "    testq %rdx, %rdx",
            f"    jz .Lreturn_{name}",
            "    xorl %eax, %eax",
            f".Lreturn_{name}:",
        ]
    lines += ["    retq", f".size {symbol}, .-{symbol}", ""]
    return lines


def indirect_stub(name: str) -> list[str]:
    symbol = f"__wrap_{name}"
    success = f".Lsuccess_indirect_{name.replace('_', 'u')}"
    return [
        f'.section .text.{symbol},"ax",@progbits',
        ".p2align 4",
        f".globl {symbol}",
        f".type {symbol},@function",
        f"{symbol}:",
        "    movq %rdi, %rax",
        "    movq %rsi, %rdi",
        "    movq %rdx, %rsi",
        "    movq %rcx, %rdx",
        "    movq %r8, %r10",
        "    movq %r9, %r8",
        "    movq 8(%rsp), %r9",
        "    syscall",
        f"    jnc {success}",
        "    pushq %rax",
        "    callq __error@PLT",
        "    popq %rcx",
        "    movl %ecx, (%rax)",
        "    movq $-1, %rax",
        "    retq",
        f"{success}:",
        "    retq",
        f".size {symbol}, .-{symbol}",
        "",
    ]


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--nm", required=True, type=pathlib.Path)
    parser.add_argument("--archive", required=True, type=pathlib.Path)
    parser.add_argument("--header", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--wrap-flags", required=True, type=pathlib.Path)
    args = parser.parse_args()

    symbols = syscall_symbols(args.nm, args.archive)
    numbers = syscall_numbers(args.header)
    aliases = {"semctl": "__semctl"}
    for symbol, definition in aliases.items():
        if symbol in symbols and symbol not in numbers and definition in numbers:
            numbers[symbol] = numbers[definition]
    missing = sorted(
        name
        for name in symbols
        if name not in {"syscall", "__syscall"} and name not in numbers
    )
    if missing:
        raise SystemExit("SDK syscall stubs missing SYS_ definitions: " + ", ".join(missing))

    assembly = [
        "/* Generated from the pinned SDK libc syscalls.o. */",
        f"/* Audited and replaced {len(symbols)} carry-blind stubs. */",
        ".text",
        "",
    ]
    for name in sorted(symbols):
        if name in {"syscall", "__syscall"}:
            assembly += indirect_stub(name)
        else:
            assembly += ordinary_stub(name, numbers[name])
    assembly += ['.section .note.GNU-stack,"",@progbits', ""]
    args.output.write_text("\n".join(assembly))
    args.wrap_flags.write_text(
        "\n".join(f"-Wl,--wrap={name}" for name in sorted(symbols)) + "\n"
    )
    print(f"PS5_SYSCALL_STUB_AUDIT count={len(symbols)} status=pass")


if __name__ == "__main__":
    main()
