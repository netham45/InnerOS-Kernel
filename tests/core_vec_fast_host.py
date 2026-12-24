#!/usr/bin/env python3
"""Build and run tests/core_vec_fast_host.c: core/vec/vec_fast_calc.h against the real generic vDSO (tests/core_vec_fast_ref.c,
kernel/lib/vdso/gettimeofday.c over the pinned LKL source) at a deterministic TSC.

The kernel source tree is found through $LKL_KERNEL_SRC, then build/core/kernel-src, then ~/lkl-freebsd/vendor/lkl (any tree with
include/vdso/datapage.h and lib/vdso/gettimeofday.c at the pinned 6.12 level).  Writes build/core-vec-fast-host/result.json with the
real exit statuses.  Usage: tests/core_vec_fast_host.py [--repeat N] [--asan]
"""
import argparse, json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-fast-host")


def kernel_src():
    cands = [os.environ.get("LKL_KERNEL_SRC"), os.path.join(ROOT, "build", "core", "kernel-src"),
             os.path.expanduser("~/lkl-freebsd/vendor/lkl")]
    for c in cands:
        if c and os.path.exists(os.path.join(c, "include", "vdso", "datapage.h")) and \
                os.path.exists(os.path.join(c, "lib", "vdso", "gettimeofday.c")):
            return c
    sys.exit("no kernel source tree with the generic vDSO found (set LKL_KERNEL_SRC)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--timeout", type=int, default=300)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    src = kernel_src()
    gccinc = subprocess.run(["gcc", "-print-file-name=include"], capture_output=True, text=True).stdout.strip()
    ref_o = os.path.join(OUT, "core_vec_fast_ref.o")
    exe = os.path.join(OUT, "core_vec_fast_host" + ("_asan" if a.asan else ""))
    ref = ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-nostdinc", "-isystem", gccinc,
           "-DCONFIG_TIME_NS=1", "-DCONFIG_ARCH_HAS_VDSO_DATA=1", "-DCONFIG_GENERIC_GETTIMEOFDAY=1", "-DCONFIG_HZ=100",
           "-DCONFIG_PAGE_SHIFT=12", "-DCONFIG_GENERIC_VDSO_TIME_NS=1",
           "-I" + os.path.join(ROOT, "tests", "vdso_ref_shim"), "-I" + os.path.join(ROOT, "kernel", "arch", "lkl", "include"),
           "-I" + os.path.join(ROOT, "kernel", "include"), "-I" + os.path.join(src, "include"), "-I" + os.path.join(src, "include", "uapi"),
           "-c", os.path.join(ROOT, "tests", "core_vec_fast_ref.c"), "-o", ref_o]
    br = subprocess.run(ref, capture_output=True, text=True)
    runs = []
    bt = None
    if br.returncode == 0:
        cc = ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-I" + os.path.join(ROOT, "core", "vec"),
              "-I" + os.path.join(ROOT, "core", "include")]
        if a.asan:
            cc += ["-fsanitize=address,undefined"]
        cc += [os.path.join(ROOT, "tests", "core_vec_fast_host.c"), ref_o, "-o", exe]
        bt = subprocess.run(cc, capture_output=True, text=True)
        if bt.returncode == 0:
            for _ in range(a.repeat):
                t0 = time.time()
                timed_out = False
                try:
                    r = subprocess.run([exe], capture_output=True, text=True, timeout=a.timeout)
                    rc, out, err = r.returncode, r.stdout, r.stderr
                except subprocess.TimeoutExpired as e:
                    rc, out, err, timed_out = -9, e.stdout or "", e.stderr or "", True
                runs.append({"exit": rc, "timed_out": timed_out, "seconds": round(time.time() - t0, 2),
                             "stdout": out.strip().splitlines()[-1:], "stderr_tail": err.strip().splitlines()[-5:]})
    ok = br.returncode == 0 and bt is not None and bt.returncode == 0 and bool(runs) and \
        all(r["exit"] == 0 and not r["timed_out"] for r in runs)
    rec = {"test": "core_vec_fast_host", "kernel_src": src, "ref_build_exit": br.returncode, "ref_build_stderr": br.stderr[-2000:],
           "build_exit": None if bt is None else bt.returncode, "build_stderr": "" if bt is None else bt.stderr[-2000:],
           "runs": runs, "ok": ok}
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
