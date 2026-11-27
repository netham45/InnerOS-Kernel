#!/usr/bin/env python3
"""Build and run tests/core_pagealloc_ladder_host.c (the native contiguous page-run retry ladder against a model of FreeBSD's allocator).
Usage: tests/core_pagealloc_ladder_host.py [--asan]"""
import argparse, json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-pagealloc-ladder-host")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--asan", action="store_true")
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "ladder_host")
    cc = ["gcc", "-O1", "-g", "-Wall", "-Wextra", "-std=gnu11"] + (["-fsanitize=address,undefined"] if a.asan else [])
    b = subprocess.run(cc + [os.path.join(ROOT, "tests", "core_pagealloc_ladder_host.c"), "-o", exe], capture_output=True, text=True)
    runs = []
    # build 2: the FreeBSD 11.x constants (the header selects them by __FreeBSD_version < 1400000)
    exe11 = os.path.join(OUT, "ladder_host_11")
    b11 = subprocess.run(cc + ["-D__FreeBSD_version=1104001", "-DLKL_TEST_TIER11=1", os.path.join(ROOT, "tests", "core_pagealloc_ladder_host.c"), "-o", exe11], capture_output=True, text=True)
    if b11.returncode != 0:
        b = b11
    if b.returncode == 0:
        for e in (exe, exe11):
            r = subprocess.run([e], capture_output=True, text=True, timeout=60)
            runs.append({"exit": r.returncode, "stdout": r.stdout.strip().splitlines()[-1:], "stderr_tail": r.stderr.strip().splitlines()[-5:]})
    rec = {"test": "core_pagealloc_ladder_host", "build_exit": b.returncode, "build_stderr": b.stderr[-1500:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(x["exit"] == 0 for x in runs)}
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
