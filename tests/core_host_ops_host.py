#!/usr/bin/env python3
"""Build and run tests/core_host_ops_host.c (core/host/ against mocked kernel imports).

Writes build/core-host-ops/result[-ps5|-smp].json with the real exit status, timed_out and
the program's JSON summary line. Usage: tests/core_host_ops_host.py [--repeat N] [--tsan] [--asan] [--smp]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-host-ops")
HOST = os.path.join(ROOT, "core", "host")
SRC = ["host.c", "host_wait.c", "host_mw.c", "host_sem.c", "host_mutex.c", "host_dead.c", "host_thread.c",
       "host_tls.c", "host_timer.c", "host_mem.c", "host_log.c", "host_str.c", "host_ops.c", "host_stack.c", "host_obj.c", "host_ft.c", "host_selftest.c", "host_jmp.S"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--tsan", action="store_true")
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--smp", action="store_true", help="compile SMP host operations and exercise two-holder DEAD quiescence")
    ap.add_argument("--current-diag", action="store_true", help="cross-check the SMP native current record against the diagnostic radix")
    ap.add_argument("--target", choices=("freebsd", "ps5"), default="freebsd", help="compile the host layer for this lkl_target.h target (granule-checking mock pmap)")
    ap.add_argument("--pf-log", action="store_true", help="run only PF/text ring isolation checks")
    ap.add_argument("--timeout", type=int, default=150)
    a = ap.parse_args()
    if a.current_diag and not a.smp:
        ap.error("--current-diag needs --smp")
    if a.pf_log and a.target != "ps5":
        ap.error("--pf-log requires --target ps5")
    os.makedirs(OUT, exist_ok=True)
    variant = ("-ps5" if a.target == "ps5" else "") + ("-smp" if a.smp else "")
    if a.current_diag:
        variant += "-diag"
    exe = os.path.join(OUT, "core_host_ops_host" + ("_pf_log" if a.pf_log else "") + ("_tsan" if a.tsan else "") + ("_asan" if a.asan else "") + variant.replace("-", "_"))
    cc = ["gcc", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-DLKL_HOST_TEST", "-DLKL_CORE_TEST=1", "-std=gnu11",
          "-I" + HOST, "-I" + os.path.join(ROOT, "core", "include"),
          "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include")]
    if a.smp:
        cc.append("-DLKL_SMP=1")
    if a.current_diag:
        cc.append("-DLKL_CURRENT_DIAG=1")
    if a.target == "ps5":
        cc += ["-DLKL_TARGET_PS5=1", "-DLKL_PROF_GROUPS=12"]       # 12 = FT + MW: the PS5 default (0) compiles the missed-wake counters out, which this file asserts on (the FreeBSD tier's default is 12)
        cc += ["-I" + os.path.join(ROOT, "core", "target", "ps5"), "-I" + os.path.join(ROOT, "tests")]
    if a.pf_log:
        cc += ["-DLKL_PF=1", "-DLKL_TEST_PF_LOG_ONLY=1",
               "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
    if a.tsan:
        cc.append("-fsanitize=thread")
    if a.asan:
        cc.append("-fsanitize=address")
    cc += [os.path.join(ROOT, "tests", "core_host_ops_host.c")] + [os.path.join(HOST, s) for s in SRC]
    if a.target == "ps5":
        cc.append(os.path.join(ROOT, "tests", "core_host_ops_ps5_stubs.c"))      # the lkl_target_* hooks of core/target/ps5, stubbed (see the file)
        cc.append(os.path.join(ROOT, "core", "target", "ps5", "ps5_fw.c"))
    cc += ["-o", exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    runs = []
    if b.returncode == 0:
        cmd = ["setarch", "-R", exe] if a.tsan else [exe]
        golden = None
        if a.target == "ps5" and not a.pf_log:
            golden = os.path.join(OUT, "golden.bin")
            subprocess.run([sys.executable, os.path.join(ROOT, "tools", "ps5-fw-table-gen.py"),
                            "--check", "--golden-table", golden], check=True)
        for _ in range(a.repeat):
            t0 = time.time()
            timed_out = False
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout,
                                   env={**os.environ, "PS5_FW_GOLDEN_TABLE": golden} if golden else None)
                rc, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
            runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                         "stdout": out.strip().splitlines()[-1:] , "stderr_tail": err.strip().splitlines()[-5:]})
    rec = {"test": "core_host_ops_host", "build_exit": b.returncode, "build_stderr": b.stderr[-2000:], "runs": runs,
           "ok": b.returncode == 0 and bool(runs) and all(r["exit"] == 0 and not r["timed_out"] for r in runs)}
    with open(os.path.join(OUT, "result" + ("-pf-log" if a.pf_log else "") + variant + ".json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
