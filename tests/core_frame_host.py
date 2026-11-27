#!/usr/bin/env python3
"""Build and run tests/core_frame_host.c (core/frame/frame.c against a fake Linux (DRM ioctls, mapping leases) and a fake host ops table).

Writes build/core-frame-host/result.json with the real exit status, timed_out and
the program's JSON summary line.  Usage: tests/core_frame_host.py [--repeat N] [--tsan]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-frame-host")
HOST = os.path.join(ROOT, "core", "host")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--timeout", type=int, default=150)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "core_frame_host" + ("_tsan" if a.tsan else ""))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-std=gnu11", "-I" + os.path.join(ROOT, "core", "frame"),
          "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.tsan:
        cc.append("-fsanitize=thread")
    cc += [os.path.join(ROOT, "tests", "core_frame_host.c"), os.path.join(ROOT, "core", "frame", "frame.c"), "-o", exe]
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
                         "stdout": out.strip().splitlines()[-1:] , "stderr_tail": err.strip().splitlines()[-5:]})
    rec = {"test": "core_frame_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
