#!/usr/bin/env python3
"""Build and run tests/core_usbip_host.c (core/dev/dev_usbip.c (+ the real core/host) against mocked kernel imports and a fake usbipd).

Writes build/core-usbip-host/result[-tsan|-asan].json with the real exit status, timed_out and the program's JSON summary line.
Usage: tests/core_usbip_host.py [--repeat N] [--tsan] [--asan]   (run on kvmhost like the other tests/core_*_host.py)
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-usbip-host")
HOST = os.path.join(ROOT, "core", "host")
SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
       "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=150)
    a = ap.parse_args()
    if a.asan and a.tsan:
        ap.error("--asan and --tsan cannot be combined")
    os.makedirs(OUT, exist_ok=True)
    variant = "-tsan" if a.tsan else "-asan" if a.asan else ""
    exe = os.path.join(OUT, "core_usbip_host" + variant.replace("-", "_"))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=1", "-DLKL_TARGET_USBIP=1", "-std=gnu11",
          "-I" + os.path.join(ROOT, "core", "dev"), "-I" + os.path.join(ROOT, "core", "net"), "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer"))
    cc += [os.path.join(ROOT, "tests", "core_usbip_host.c"), os.path.join(ROOT, "core", "dev", "dev_usbip.c")] + [os.path.join(HOST, s) for s in SRC] + ["-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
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
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-12:]})
    rec = {"test": "core_usbip_host", "variant": variant or "plain", "build_exit": b.returncode, "build_stderr": b.stderr[-4000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result" + variant + ".json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
