#!/usr/bin/env python3
"""Build and run tests/ps5_app_donate_host.c: the foreground app's donation library (ps5/app/ps5wl_donate.c) against a fake direct-memory allocator and a fake core."""
import json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "ps5-app-donate-host")


def main():
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "ps5_app_donate_host")
    cc = ["gcc", "-O1", "-g", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "ps5", "app"),
          os.path.join(ROOT, "tests", "ps5_app_donate_host.c"), os.path.join(ROOT, "ps5", "app", "ps5wl_donate.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    rec = {"test": "ps5_app_donate_host", "build_exit": b.returncode, "build_stderr": b.stderr[-3000:]}
    if b.returncode == 0:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        rec.update(exit=r.returncode, stdout=r.stdout.strip().splitlines()[-3:])
    rec["ok"] = b.returncode == 0 and rec.get("exit") == 0
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
