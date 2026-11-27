#!/usr/bin/env python3
"""Build and run tests/core_window_host.c (core/bridge/window.c (+ the real core/host) against mocked kernel imports).

Writes build/core-window-host/result.json with the real exit status, timed_out and
the program's JSON summary line.  Usage: tests/core_window_host.py [--repeat N] [--tsan]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-window-host")
HOST = os.path.join(ROOT, "core", "host")
SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
       "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_jmp.S"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--timeout", type=int, default=150)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    variants = [("", [])] if a.tsan else [("", []), ("_pool", ["-DLKL_TARGET_DMEM_POOL=1"])]   # the FreeBSD configuration (pool code absent) and the pool one (the PS5 value)
    runs, build_stderr, build_exit = [], "", 0
    for suffix, defs in variants:
        exe = os.path.join(OUT, "core_window_host" + suffix + ("_tsan" if a.tsan else ""))
        cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=1", "-std=gnu11", *defs, "-I" + os.path.join(ROOT, "core", "bridge"), "-I" + os.path.join(ROOT, "core", "net"),
              "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
              "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
        if a.tsan:
            cc.append("-fsanitize=thread")
        cc += [os.path.join(ROOT, "tests", "core_window_host.c")] + [os.path.join(HOST, s) for s in SRC] + [os.path.join(ROOT, "core", "bridge", "window.c")] + ["-o", exe]
        b = subprocess.run(cc, capture_output=True, text=True)
        build_stderr += b.stderr[-1000:]
        build_exit = build_exit or b.returncode
        if b.returncode != 0:
            continue
        cmd = ["setarch", "-R", exe] if a.tsan else [exe]
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"variant": suffix or "freebsd", "exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-5:]})
    rec = {"test": "core_window_host", "build_exit": build_exit, "build_stderr": build_stderr[-2000:], "runs": runs,
           "ok": build_exit == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
