#!/usr/bin/env python3
"""Build and run tests/core_fd_acct_host.c (core/host/fd_acct.c over core/host/host_str.c)."""
import os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-fd-acct-host")
HOST = os.path.join(ROOT, "core", "host")


def main():
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "core_fd_acct_host")
    cc = ["gcc", "-O1", "-g", "-Wall", "-Wextra", "-std=gnu11", "-DLKL_HOST_TEST", "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include"),
          os.path.join(ROOT, "tests", "core_fd_acct_host.c"), os.path.join(HOST, "fd_acct.c"), os.path.join(HOST, "host_str.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    if b.returncode:
        sys.stderr.write(b.stdout + b.stderr)
        return 1
    r = subprocess.run([exe], capture_output=True, text=True)
    sys.stdout.write(r.stdout + r.stderr)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
