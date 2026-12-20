#!/usr/bin/env python3
"""Build and run tests/core_nofault_host.c (kernel/arch/lkl/include/asm/lkl_nofault.h, the copy_from_kernel_nofault_allowed predicate).
Usage: [--asan].  Writes $CORE_NOFAULT_TEST_OUT (default build/core-nofault-host)/result.json; exit status = the test's."""
import argparse, json, os, re, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from _src import read_source

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.environ.get("CORE_NOFAULT_TEST_OUT") or os.path.join(ROOT, "build", "core-nofault-host")   # distinct dirs for the plain and ASan runs in the suite


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    src = read_source(ROOT, "kernel/arch/lkl/kernel/stacktrace.c")
    hook = re.search(r"bool copy_from_kernel_nofault_allowed\(const void \*unsafe_src, size_t size\)\s*\{\s*return lkl_nofault_addr_ok\(\(unsigned long\)unsafe_src, size\);\s*\}", src)
    if not hook or "#include <asm/lkl_nofault.h>" not in src:
        print("FAIL: stacktrace.c does not install copy_from_kernel_nofault_allowed -> lkl_nofault_addr_ok")
        return 1
    exe = os.path.join(OUT, "nofault" + ("_asan" if a.asan else ""))
    extra = ["-fsanitize=address,undefined"] if a.asan else []
    cmd = ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra"] + extra + [os.path.join(ROOT, "tests", "core_nofault_host.c"), "-o", exe]
    b = subprocess.run(cmd, capture_output=True, text=True)
    res = {"build_rc": b.returncode, "build_stderr": b.stderr[-2000:]}
    rc = b.returncode
    if rc == 0:
        t0 = time.time()
        r = subprocess.run([exe], capture_output=True, text=True, timeout=a.timeout)
        res.update(rc=r.returncode, stdout=r.stdout[-2000:], stderr=r.stderr[-2000:], seconds=round(time.time() - t0, 2))
        rc = r.returncode
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(res, f, indent=1)
    print(res.get("stdout", res["build_stderr"]).strip())
    return rc


if __name__ == "__main__":
    sys.exit(main())
