#!/usr/bin/env python3
"""Build and run tests/core_vec_fast_glue_host.c (core/vec/vec_fast.c gates/order/refusal against mocks).  Usage: [--repeat N] [--asan] [--tsan]
Writes build/core-vec-fast-glue-host/result.json."""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-fast-glue-host")


def cc_cmd(src_dir_override=None, extra=()):
    vec = src_dir_override or os.path.join(ROOT, "core", "vec")
    return (["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-pthread", "-DLKL_VEC_TEST", "-DLKL_FAST_TEST",
             "-I" + vec, "-I" + os.path.join(ROOT, "core", "include"), "-I" + os.path.join(ROOT, "core", "host"),
             "-I" + os.path.join(ROOT, "core", "vec"), "-I" + os.path.join(ROOT, "core", "vec", "test"),
             "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")] + list(extra) +
            [os.path.join(ROOT, "tests", "core_vec_fast_glue_host.c"), os.path.join(vec, "vec_fast.c")])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "glue" + ("_asan" if a.asan else "") + ("_tsan" if a.tsan else ""))
    extra = ["-fsanitize=address,undefined"] if a.asan else (["-fsanitize=thread"] if a.tsan else [])
    b = subprocess.run(cc_cmd(extra=extra) + ["-o", exe], capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = ["setarch", "-R", exe] if a.tsan else [exe]
        env = dict(os.environ)
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout, env=env)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-5:]})
    ok = b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)
    rec = {"test": "core_vec_fast_glue_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs, "ok": ok}
    json.dump(rec, open(os.path.join(OUT, "result.json"), "w"), indent=1)
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
