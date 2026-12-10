#!/usr/bin/env python3
"""Build and run tests/core_net_host.c (core/net/ (+ the real core/host) against mocked kernel imports).

Writes build/core-net-host/result.json with the real exit status, timed_out and
the program's JSON summary line.  Usage: tests/core_net_host.py [--repeat N] [--tsan]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-net-host")
HOST = os.path.join(ROOT, "core", "host")
SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
       "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--icmp", type=int, choices=(0, 1), default=1, help="LKL_TARGET_NET_ICMP of the build under test (default-off knob: 0 builds the layer without the ICMP echo proxy)")
    ap.add_argument("--timeout", type=int, default=150)
    a = ap.parse_args()
    if a.asan and a.tsan:
        ap.error("--asan and --tsan cannot be combined")
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "core_net_host" + ("_tsan" if a.tsan else "_asan" if a.asan else "") + ("" if a.icmp else "_noicmp"))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=1", "-DLKL_TARGET_NET_ICMP=%d" % a.icmp, "-std=gnu11", "-I" + os.path.join(ROOT, "core", "net"),
          "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer"))
    cc += [os.path.join(ROOT, "tests", "core_net_host.c")] + [os.path.join(HOST, s) for s in SRC] + [os.path.join(ROOT, "core", "net", "net_xlate.c"), os.path.join(ROOT, "core", "net", "net_sock.c"), os.path.join(ROOT, "core", "net", "net_selftest.c")] + ["-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    symbols = None
    if b.returncode == 0:                       # the knob is compile-time: off builds carry no proxy code, on builds carry it
        nm = subprocess.run(["nm", exe], capture_output=True, text=True).stdout
        symbols = sum(1 for line in nm.splitlines() if " lkl_net_icmp_" in line or " icmp_pump" in line)
    if b.returncode == 0 and (symbols == 0) == (a.icmp == 0):
        cmd = ["setarch", "-R", exe] if a.tsan else [exe]
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:] , "stderr_tail": err.strip().splitlines()[-5:]})
    rec = {"test": "core_net_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs,
           "icmp": a.icmp, "icmp_symbols": symbols, "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
