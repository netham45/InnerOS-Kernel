#!/usr/bin/env python3
"""Build and run tests/fault_log_host.c (the real kernel/arch/lkl/kernel/ext_user/fault_log.h ring + x86 emitter against stubs), plain and under
ThreadSanitizer/ASan+UBSan.  Writes build/fault-log-host/result.json.  Usage: tests/fault_log_host.py"""
import json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# every run writes a NEW directory (never overwrites a cited receipt): build/fault-log-host/<UTC time>-<pid>/ or --out DIR
import datetime
OUT = os.path.join(ROOT, "build", "fault-log-host", datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S") + "-" + str(os.getpid()))
if "--out" in sys.argv:
    OUT = sys.argv[sys.argv.index("--out") + 1]


def main():
    os.makedirs(OUT, exist_ok=False)
    runs = []
    ok = True
    for name, flags in (("plain", ["-O1"]), ("tsan", ["-O1", "-fsanitize=thread"]), ("asan", ["-O1", "-fsanitize=address,undefined"])):
        exe = os.path.join(OUT, "fault_log_host_" + name)
        b = subprocess.run(["gcc", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", *flags, os.path.join(ROOT, "tests", "fault_log_host.c"), "-o", exe, "-lpthread"],
                           capture_output=True, text=True)
        rec = {"variant": name, "build_exit": b.returncode, "build_stderr": b.stderr[-1500:]}
        if b.returncode == 0:
            t0 = time.time()
            r = subprocess.run((['setarch', '-R', exe] if name == 'tsan' else [exe]), capture_output=True, text=True, timeout=300)
            rec.update(exit=r.returncode, seconds=round(time.time() - t0, 2), stdout=r.stdout.strip().splitlines()[-1:], stderr_tail=r.stderr.strip().splitlines()[-4:])
            ok = ok and r.returncode == 0
        else:
            ok = False
        runs.append(rec)
    res = {"test": "fault_log_host", "runs": runs, "ok": ok}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(res, f, indent=1)
    res["receipt"] = os.path.join(OUT, "result.json")
    print(json.dumps(res))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
