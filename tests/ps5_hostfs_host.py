#!/usr/bin/env python3
"""Build and run tests/ps5_hostfs_host.c: the PS5 host file tree / program backend over a mock of Sony's entries.  Run on kvmhost.
Writes build/ps5-hostfs/result.json with the real exit status.  Usage: tests/ps5_hostfs_host.py [--asan] [--timeout N]"""
import argparse, json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "ps5-hostfs")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=60)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "ps5_hostfs_host")
    cc = ["gcc", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-std=gnu11",
          "-fno-builtin", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=0", "-DLKL_TARGET_PS5=1", "-DPS5_HOST_TEST=1"]
    cc += ["-I" + os.path.join(ROOT, d) for d in ("core/include", "core/entry", "core/host", "core/target/ps5", "kernel/arch/lkl/include")]
    if a.asan:
        cc += ["-fsanitize=address,undefined"]
    cc += [os.path.join(ROOT, "tests", "ps5_hostfs_host.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    result = dict(build_exit=b.returncode, build_stderr=b.stderr[-4000:])
    if b.returncode == 0:
        try:
            r = subprocess.run([exe], capture_output=True, text=True, timeout=a.timeout, cwd=OUT)
            result.update(exit_status=r.returncode, timed_out=False, stdout=r.stdout, stderr=r.stderr[-4000:])
        except subprocess.TimeoutExpired:
            result.update(exit_status=None, timed_out=True)
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    print(json.dumps(result))
    sys.exit(0 if result.get("build_exit") == 0 and result.get("exit_status") == 0 else 1)


if __name__ == "__main__":
    main()
