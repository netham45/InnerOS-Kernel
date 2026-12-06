#!/usr/bin/env python3
"""Build and run tests/core_wine_patch_host.c (kernel/arch/lkl/kernel/wine_patch.h).  Writes build/core-wine-patch-host/result.json."""
import json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-wine-patch-host")
KDIR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel")


def cc_cmd(hdr_dir=None, extra=()):
    return ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-I" + (hdr_dir or KDIR)] + list(extra) + [os.path.join(ROOT, "tests", "core_wine_patch_host.c")]


def main():
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "wine_patch")
    b = subprocess.run(cc_cmd(extra=["-fsanitize=address,undefined"]) + ["-o", exe], capture_output=True, text=True)
    run = None
    if b.returncode == 0:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        run = {"exit": r.returncode, "stdout": r.stdout.strip().splitlines()[-1:], "stderr_tail": r.stderr.strip().splitlines()[-5:]}
    ok = b.returncode == 0 and run is not None and run["exit"] == 0
    rec = {"test": "core_wine_patch_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "run": run, "ok": ok}
    json.dump(rec, open(os.path.join(OUT, "result.json"), "w"), indent=1)
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
