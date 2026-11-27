#!/usr/bin/env python3
"""Runs tests/futex_wake_stress_host.c: the real protocol must show 0 lost wakeups; the variants without a fence are only informative on this host (x86 store->load reordering is
rare and scheduling dependent: the exhaustive proof is tests/futex_wake_tso_model.py), reported but not required."""
import os, re, subprocess, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "futex-wake-stress-host"); os.makedirs(OUT, exist_ok=True)

def build(name, *flags):
    exe = os.path.join(OUT, name)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", *flags, os.path.join(ROOT, "tests", "futex_wake_stress_host.c"), "-lpthread", "-o", exe], check=True)
    return exe

def run(exe):
    out = subprocess.run([exe], capture_output=True, text=True, timeout=300).stdout
    return int(re.search(r"violations=(\d+)", out).group(1))

def main():
    good = run(build("good"))
    print("protocol: violations", good)
    for name, flag in (("no-waker-fence", "-DNO_WAKER_FENCE"), ("no-waiter-fence", "-DNO_WAITER_FENCE")):
        print(name + ": violations", run(build(name, flag)), "(informative)")
    return 1 if good else 0

if __name__ == "__main__":
    sys.exit(main())
