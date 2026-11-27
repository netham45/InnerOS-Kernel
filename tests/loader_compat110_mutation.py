#!/usr/bin/env python3
"""Mutation check for tests/loader_compat110_host.c: each mutant of kmod/lkl_loader/lkl_compat110.h (private temp copy; the real header is never touched) must make the
stock-11.0 host test FAIL (or not build).  Writes a NEW build/loader-compat110-mutation/<UTC time>-<pid>/result.json.  Usage: tests/loader_compat110_mutation.py"""
import datetime, json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "loader-compat110-mutation", datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S") + "-" + str(os.getpid()))
HDR = "kmod/lkl_loader/lkl_compat110.h"
MUTANTS = {
    "fsync_wrong_fd": ("uap.fd = fd;", "uap.fd = fd + 1;"),
    "socket_args_swapped": ("uap.domain = domain;\n\tuap.type = type;", "uap.domain = type;\n\tuap.type = domain;"),
    "listen_backlog_dropped": ("uap.backlog = backlog;", ""),
    "shutdown_how_dropped": ("uap.how = how;", ""),
    "padding_not_zeroed": ("\tstruct shutdown_args uap;\n\n\tbzero(&uap, sizeof(uap));", "\tstruct shutdown_args uap;\n"),
    "c_catch_nonzero": ("#define C_CATCH 0", "#define C_CATCH 0x0800"),
    "td_sa_not_absent": ("#define LKL_ABS_thread_td_sa_ ,\n", ""),
    "fr_flags2_not_absent": ("#define LKL_ABS_fork_req_fr_flags2_ ,\n", ""),
    "stock_gate_too_wide": ("#define LKL_STOCK_11_0 (__FreeBSD_version < 1101000)", "#define LKL_STOCK_11_0 (__FreeBSD_version < 1500000)"),
    "sbttons_wrong": ("return ((1000000000 * _sbt) >> 32);", "return ((100000000 * _sbt) >> 32);"),
}


def main():
    os.makedirs(OUT, exist_ok=False)
    src = open(os.path.join(ROOT, HDR)).read()
    results = {}
    for name, (old, new) in MUTANTS.items():
        if old not in src:
            results[name] = {"error": "pattern not found", "caught": False}
            continue
        with tempfile.TemporaryDirectory(prefix="c110-mut-") as d:
            os.makedirs(os.path.join(d, os.path.dirname(HDR))); os.makedirs(os.path.join(d, "tests"))
            open(os.path.join(d, HDR), "w").write(src.replace(old, new, 1))
            shutil.copy(os.path.join(ROOT, "tests/loader_compat110_host.c"), os.path.join(d, "tests/loader_compat110_host.c"))
            caught = False; detail = []
            for ver in (1100122, 1104001):
                exe = os.path.join(d, f"t{ver}")
                b = subprocess.run(["gcc", "-O1", "-std=gnu11", "-w", f"-DFREEBSD_VERSION={ver}", os.path.join(d, "tests/loader_compat110_host.c"), "-o", exe], capture_output=True, text=True)
                if b.returncode:
                    caught = True; detail.append((ver, "build failed")); continue
                r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
                detail.append((ver, r.returncode))
                caught = caught or r.returncode != 0
            results[name] = {"caught": caught, "detail": detail}
    ok = all(v.get("caught") for v in results.values())
    rec = {"test": "loader_compat110_mutation", "mutants": results, "ok": ok, "receipt": os.path.join(OUT, "result.json")}
    json.dump(rec, open(rec["receipt"], "w"), indent=1)
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
