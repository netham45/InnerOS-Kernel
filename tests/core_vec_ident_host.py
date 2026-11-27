#!/usr/bin/env python3
"""Build and run tests/core_vec_ident_host.c (the identity fast path's gate/snapshot protocol, kernel/arch/lkl/kernel/ident_gate.h).
Usage: [--repeat N] [--asan] [--tsan].  Writes build/core-vec-ident-host/result.json."""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-ident-host")
KDIR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel")


def cc_cmd(hdr_dir=None, extra=()):
    return (["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-pthread", "-I" + (hdr_dir or KDIR)] + list(extra) +
            [os.path.join(ROOT, "tests", "core_vec_ident_host.c")])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--timeout", type=int, default=180)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "ident" + ("_asan" if a.asan else "") + ("_tsan" if a.tsan else ""))
    extra = ["-fsanitize=address,undefined"] if a.asan else (["-fsanitize=thread"] if a.tsan else [])
    b = subprocess.run(cc_cmd(extra=extra) + ["-o", exe], capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = ["setarch", "x86_64", "-R", exe] if a.tsan else [exe]
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-5:]})
    ok = b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)
    rec = {"test": "core_vec_ident_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs, "ok": ok}
    json.dump(rec, open(os.path.join(OUT, "result.json"), "w"), indent=1)
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
