#!/usr/bin/env python3
"""Mutation check of kernel/arch/lkl/kernel/ext_user/uaccess_policy.h against tests/core_vec_uaccess_policy_host.c.  Exit 0 only if every mutant dies.
Writes build/core-vec-uaccess-policy-host/mutation.json."""
import json, os, subprocess, sys, tempfile, shutil

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-uaccess-policy-host")
HDR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel", "ext_user", "uaccess_policy.h")
SRC = os.path.join(ROOT, "tests", "core_vec_uaccess_policy_host.c")

M = [
    ("active ignored", "\tif (active || io_marker)\n\t\treturn LKL_UA_MM;", "\tif (io_marker)\n\t\treturn LKL_UA_MM;"),
    ("io marker ignored", "\tif (active || io_marker)\n\t\treturn LKL_UA_MM;", "\tif (active)\n\t\treturn LKL_UA_MM;"),
    ("active routes raw", "\tif (active || io_marker)\n\t\treturn LKL_UA_MM;", "\tif (active || io_marker)\n\t\treturn LKL_UA_RAW;"),
    ("host call ignored (boot regression)", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_RAW;", "\tif (!has_user_mm)\n\t\treturn LKL_UA_RAW;"),
    ("host call beats a bound endpoint", "\tif (active || io_marker)\n\t\treturn LKL_UA_MM;\n\tif (hostcall", "\tif (hostcall)\n\t\treturn LKL_UA_RAW;\n\tif (active || io_marker)\n\t\treturn LKL_UA_MM;\n\tif (hostcall"),
    ("host call routed to MM", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_RAW;", "\tif (hostcall)\n\t\treturn LKL_UA_MM;\n\tif (!has_user_mm)\n\t\treturn LKL_UA_RAW;"),
    ("no mm routes MM", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_RAW;", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_MM;"),
    ("no mm denied", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_RAW;", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_DENY;"),
    ("no mm check dropped (the P0: user mm raw)", "\tif (hostcall || !has_user_mm)\n\t\treturn LKL_UA_RAW;\n\treturn mm_managed ? LKL_UA_MM : LKL_UA_DENY;", "\treturn LKL_UA_RAW;"),
    ("unbound user mm raw (the old rule)", "\treturn mm_managed ? LKL_UA_MM : LKL_UA_DENY;", "\treturn LKL_UA_RAW;"),
    ("unmanaged user mm raw", "\treturn mm_managed ? LKL_UA_MM : LKL_UA_DENY;", "\treturn mm_managed ? LKL_UA_MM : LKL_UA_RAW;"),
    ("managed user mm denied", "\treturn mm_managed ? LKL_UA_MM : LKL_UA_DENY;", "\treturn mm_managed ? LKL_UA_DENY : LKL_UA_MM;"),
    ("unmanaged user mm allowed through MM", "\treturn mm_managed ? LKL_UA_MM : LKL_UA_DENY;", "\treturn LKL_UA_MM;"),
]


def main():
    res, surv = [], 0
    base = open(HDR).read()
    for name, old, new in M:
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "uaccess_policy.h"), "w").write(base.replace(old, new, 1))
            exe = os.path.join(d, "t")
            b = subprocess.run(["gcc", "-std=gnu11", "-w", "-I" + d, SRC, "-o", exe], capture_output=True, text=True)
            if b.returncode != 0:
                res.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]}); surv += 1; continue
            killed = subprocess.run([exe], capture_output=True, text=True, timeout=60).returncode != 0
            res.append({"mutant": name, "status": "killed" if killed else "SURVIVED"})
            surv += 0 if killed else 1
    os.makedirs(OUT, exist_ok=True)
    json.dump({"mutants": res, "survivors": surv}, open(os.path.join(OUT, "mutation.json"), "w"), indent=1)
    for r in res:
        print(r["status"], "-", r["mutant"])
    print("survivors:", surv)
    return 1 if surv else 0


if __name__ == "__main__":
    sys.exit(main())
