#!/usr/bin/env python3
"""Build and run tests/uaccess_fair_host.c (the real kernel/arch/lkl/kernel/ext_user/uaccess_fair.h barrier against an rwsem simulator).

Writes build/uaccess-fair-host/result.json with the real exit status and the program's JSON summary line.  Usage: tests/uaccess_fair_host.py"""
import json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "uaccess-fair-host")


def main():
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, "uaccess_fair_host")
    b = subprocess.run(["gcc", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", os.path.join(ROOT, "tests", "uaccess_fair_host.c"), "-o", exe],
                       capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        t0 = time.time()
        try:
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            rc, out, err, to = r.returncode, r.stdout, r.stderr, False
        except subprocess.TimeoutExpired as e:
            rc, out, err, to = -9, e.stdout or "", e.stderr or "", True
        runs.append({"exit": rc, "timed_out": to, "seconds": round(time.time() - t0, 2), "stdout": out.strip().splitlines()[-1:],
                     "stderr_tail": err.strip().splitlines()[-5:]})
    # Build-time mutants: each premise the lockless path rests on must stop the build when it is violated (BUILD_BUG_ON in uaccess_fair.h).
    mutants = {}
    for opt in ("SMP", "PREEMPT", "PREEMPT_DYNAMIC", "PREEMPT_RT", "PER_VMA_LOCK"):
        m = subprocess.run(["gcc", "-DCONFIG_%s=1" % opt, "-std=gnu11", "-c", os.path.join(ROOT, "tests", "uaccess_fair_host.c"), "-o", os.devnull],
                           capture_output=True, text=True)
        mutants[opt] = m.returncode != 0 and "BUILD_BUG_ON" in m.stderr
    smp_exe = os.path.join(OUT, "uaccess_fair_smp_host")
    smp_b = subprocess.run(["gcc", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-Wno-unused-variable", "-std=gnu11",
                            os.path.join(ROOT, "tests", "uaccess_fair_smp_host.c"), "-o", smp_exe],
                           capture_output=True, text=True)
    smp_run = None
    if smp_b.returncode == 0:
        smp_run = subprocess.run([smp_exe], capture_output=True, text=True, timeout=60)
    rec = {"test": "uaccess_fair_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs, "build_mutants_rejected": mutants,
           "smp_build_exit": smp_b.returncode, "smp_build_stderr": smp_b.stderr[-2000:],
           "smp_run": None if smp_run is None else {"exit": smp_run.returncode, "stdout": smp_run.stdout.strip().splitlines()[-1:],
                                                    "stderr_tail": smp_run.stderr.strip().splitlines()[-5:]},
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs) and all(mutants.values())
                 and smp_b.returncode == 0 and smp_run is not None and smp_run.returncode == 0}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
