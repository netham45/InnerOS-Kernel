#!/usr/bin/env python3
"""Fetch the pinned Debian lmbench3 source and build the static guest subset."""

import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "build/ps5-lmbench"
ARCHIVE = WORK / "lmbench-source.tar.gz"
SOURCE = WORK / "source"
OUTPUT = WORK / "lmbench.tar.xz"
TOOLS = (
    "lat_syscall", "lat_sig", "lat_pipe", "lat_unix", "lat_tcp",
    "lat_connect", "lat_udp", "lat_proc", "lat_ctx", "lat_mmap",
    "lat_pagefault", "lat_fs", "lat_select", "lat_fcntl", "bw_pipe",
    "bw_unix", "bw_mem", "bw_file_rd", "hello",
)
GUEST_SIGNAL_TEST = "guest-signal-return"


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def fetch(lock):
    WORK.mkdir(parents=True, exist_ok=True)
    if (not ARCHIVE.exists()
            or ARCHIVE.stat().st_size != lock["archive_size_bytes"]
            or sha256(ARCHIVE) != lock["sha256"]):
        temporary = ARCHIVE.with_suffix(".tmp")
        temporary.unlink(missing_ok=True)
        with urllib.request.urlopen(lock["url"], timeout=60) as response:
            temporary.write_bytes(response.read())
        observed = sha256(temporary)
        if (temporary.stat().st_size != lock["archive_size_bytes"]
                or observed != lock["sha256"]):
            observed_size = temporary.stat().st_size
            temporary.unlink()
            raise SystemExit(
                f"lmbench source size/SHA-256 {observed_size}/{observed} "
                f"does not match lock {lock['archive_size_bytes']}/"
                f"{lock['sha256']}"
            )
        temporary.replace(ARCHIVE)


def extract():
    shutil.rmtree(SOURCE, ignore_errors=True)
    SOURCE.mkdir()
    with tarfile.open(ARCHIVE, "r:gz") as archive:
        members = archive.getmembers()
        roots = {member.name.split("/", 1)[0] for member in members}
        if len(roots) != 1 or any(
            member.name.startswith("/") or ".." in Path(member.name).parts
            for member in members
        ):
            raise SystemExit("lmbench source archive has an unsafe layout")
        root = roots.pop()
        for member in members:
            relative = Path(member.name).relative_to(root)
            if relative == Path("."):
                continue
            member.name = str(relative)
            archive.extract(member, SOURCE, filter="data")


def write_rpc_compatibility_headers():
    include = WORK / "compat/rpc"
    include.mkdir(parents=True, exist_ok=True)
    (include / "rpc.h").write_text(
        "#ifndef PS5_LMBENCH_RPC_H\n"
        "#define PS5_LMBENCH_RPC_H\n"
        "#include <netinet/in.h>\n"
        "typedef int bool_t;\n"
        "typedef unsigned long u_long;\n"
        "static inline int pmap_unset(u_long p,u_long v)"
        "{(void)p;(void)v;return 0;}\n"
        "static inline int pmap_set(u_long p,u_long v,u_long r,unsigned short n)"
        "{(void)p;(void)v;(void)r;(void)n;return 0;}\n"
        "static inline unsigned short pmap_getport(struct sockaddr_in *a,"
        "u_long p,u_long v,unsigned int r)"
        "{(void)a;(void)p;(void)v;(void)r;return 0;}\n"
        "#endif\n",
        encoding="ascii",
    )
    (include / "types.h").write_text(
        "#ifndef PS5_LMBENCH_RPC_TYPES_H\n"
        "#define PS5_LMBENCH_RPC_TYPES_H\n"
        "#include \"rpc.h\"\n"
        "#endif\n",
        encoding="ascii",
    )


def build():
    write_rpc_compatibility_headers()
    output = SOURCE / "bin/linux"
    output.mkdir(parents=True)
    cflags = " ".join((
        "-O2", "-fcommon", "-D_GNU_SOURCE", f"-I{WORK / 'compat'}",
        "-DHAVE_uint", "-DHAVE_uint64_t", "-DHAVE_int64_t",
        "-DHAVE_DRAND48", "-DHAVE_SCHED_SETAFFINITY", "-DHAVE_socklen_t",
    ))
    command = [
        "make", "-C", str(SOURCE / "src"), "OS=linux", "CC=gcc",
        "O=../bin/linux", f"CFLAGS={cflags}", "LDFLAGS=-static",
        "LDLIBS=-lm",
    ]
    command.extend(f"../bin/linux/{tool}" for tool in TOOLS)
    subprocess.run(command, check=True)
    subprocess.run([
        "gcc", "-O2", "-static", "-Wall", "-Wextra", "-Werror",
        "-o", str(output / GUEST_SIGNAL_TEST),
        str(ROOT / "fixtures/ps5-lmbench/guest-signal-return.c"),
    ], check=True)
    for tool in (*TOOLS, GUEST_SIGNAL_TEST):
        binary = output / tool
        headers = subprocess.run(
            ["readelf", "-l", str(binary)], check=True, text=True,
            stdout=subprocess.PIPE,
        ).stdout
        if " INTERP " in headers:
            raise SystemExit(f"lmbench output is dynamically linked: {binary}")


def package():
    temporary = OUTPUT.with_suffix(".tmp")
    temporary.unlink(missing_ok=True)
    with tarfile.open(temporary, "w:xz", preset=9) as archive:
        for name in sorted((*TOOLS, GUEST_SIGNAL_TEST, "run-lmbench")):
            source = (ROOT / "fixtures/ps5-lmbench/run-lmbench.sh"
                      if name == "run-lmbench" else SOURCE / "bin/linux" / name)
            info = tarfile.TarInfo(name)
            info.size = source.stat().st_size
            info.mode = 0o755
            info.uid = info.gid = 0
            info.uname = info.gname = "root"
            info.mtime = 0
            with source.open("rb") as contents:
                archive.addfile(info, contents)
    temporary.replace(OUTPUT)


def main():
    lock = json.loads((ROOT / "sources.lock.json").read_text(
        encoding="utf-8"))["lmbench"]
    fetch(lock)
    extract()
    build()
    package()
    print(OUTPUT)


if __name__ == "__main__":
    main()
