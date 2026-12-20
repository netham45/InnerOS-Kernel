#!/usr/bin/env python3
"""Build and run tests/hf_dirstream_host.c (core/include/hf_dirstream.h against a synthetic large FreeBSD 11 directory).  Run on kvmhost.
Writes build/hf-dirstream/result.json with the real exit status.  Usage: tests/hf_dirstream_host.py [--asan] [--timeout N]"""
import argparse, json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "hf-dirstream")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "hf_dirstream_host")
    cc = ["gcc", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "core", "host"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.asan:
        cc += ["-fsanitize=address,undefined"]
    cc += [os.path.join(ROOT, "tests", "hf_dirstream_host.c"), "-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    result = dict(build_exit=b.returncode, build_stderr=b.stderr[-4000:])
    if b.returncode == 0:
        try:
            r = subprocess.run([exe], capture_output=True, text=True, timeout=a.timeout)
            result.update(exit_status=r.returncode, timed_out=False, stdout=r.stdout, stderr=r.stderr[-4000:])
        except subprocess.TimeoutExpired:
            result.update(exit_status=None, timed_out=True)
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    print(json.dumps(result))
    sys.exit(0 if result.get("build_exit") == 0 and result.get("exit_status") == 0 else 1)


if __name__ == "__main__":
    main()
