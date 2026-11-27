#!/usr/bin/env python3
"""Generate x86-64 syscall names, build the sweep, and package syscall tools."""

import io
import os
from pathlib import Path
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[2]
TABLE_MEMBER = "arch/x86/entry/syscalls/syscall_64.tbl"
WORK = ROOT / "build/ps5-syscall-sweep"
HEADER = WORK / "syscall_names.h"
BINARY = WORK / "sweep"
ARCHIVE = WORK / "syscalls.tar.xz"
EXISTING_BENCH = ROOT / "build/ps5-syscall-bench/bench"


def pinned_table():
    source = Path(os.environ.get("CORE_LKL_SOURCE", ROOT / "vendor/lkl")).expanduser()
    if not source.is_absolute():
        source = ROOT / source
    if not source.is_dir():
        source = Path.home() / "lkl-freebsd/vendor/lkl"
    revision = (ROOT / "kernel/.upstream").read_text().strip()
    data = subprocess.check_output(["git", "-C", str(source), "archive", revision, TABLE_MEMBER])
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        return archive.extractfile(TABLE_MEMBER).read().decode("ascii")


def generate_names():
    names = {}
    for line in pinned_table().splitlines():
        fields = line.split()
        if fields and fields[0].isdigit() and fields[1] in ("common", "64"):
            names[int(fields[0])] = fields[2]
    maximum = max(names)
    lines = [
        "/* Generated from pinned LKL arch/x86/entry/syscalls/syscall_64.tbl. */",
        "#ifndef PS5_SYSCALL_NAMES_H",
        "#define PS5_SYSCALL_NAMES_H",
        f"#define SYSCALL_MAX {maximum}U",
        "static const char *const syscall_names[SYSCALL_MAX + 1] = {",
    ]
    lines.extend(f'    [{number}] = "{name}",' for number, name in sorted(names.items()))
    lines.extend(("};", "#endif", ""))
    HEADER.write_text("\n".join(lines), encoding="ascii")


def build():
    WORK.mkdir(parents=True, exist_ok=True)
    generate_names()
    subprocess.run([
        "gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-static", f"-I{WORK}",
        str(ROOT / "fixtures/ps5-syscall-sweep/sweep.c"), "-o", str(BINARY),
    ], check=True)
    headers = subprocess.run(
        ["readelf", "-l", str(BINARY)], check=True, text=True,
        stdout=subprocess.PIPE,
    ).stdout
    if " INTERP " in headers:
        raise SystemExit(f"syscall sweep is dynamically linked: {BINARY}")


def package():
    if not EXISTING_BENCH.is_file():
        raise SystemExit(f"existing syscall benchmark is missing: {EXISTING_BENCH}")
    temporary = ARCHIVE.with_suffix(".tmp")
    temporary.unlink(missing_ok=True)
    inputs = {
        "ps5-syscall-bench": EXISTING_BENCH,
        "ps5-syscall-sweep": BINARY,
    }
    with tarfile.open(temporary, "w:xz", preset=9) as archive:
        for name, source in sorted(inputs.items()):
            info = tarfile.TarInfo(name)
            info.size = source.stat().st_size
            info.mode = 0o755
            info.uid = info.gid = 0
            info.uname = info.gname = "root"
            info.mtime = 0
            with source.open("rb") as contents:
                archive.addfile(info, contents)
    temporary.replace(ARCHIVE)


def main():
    build()
    package()
    print(ARCHIVE)


if __name__ == "__main__":
    main()
