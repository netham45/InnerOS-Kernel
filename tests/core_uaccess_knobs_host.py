#!/usr/bin/env python3
"""Host test of kernel/arch/lkl/kernel/ext_user/uaccess_knobs.h: the uaccess-cache test knob is OFF in a default (production) compile, ON only with -DLKL_TEST_NO_UACCESS_CACHE=1,
and uaccess.c consults it in front of the cache hit (so the knob really bypasses the cache).  Also proves the production build tooling does not pass the knob:
no scripts/ or core/build/ file enables it by default.  Exit 0 = all checks pass.  Writes build/core-uaccess-knobs-host/result.json."""
import json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KDIR = os.path.join(ROOT, "kernel", "arch", "lkl", "kernel", "ext_user")
PROBE = '#include <stdio.h>\n#include "uaccess_knobs.h"\nint main(void){printf("%d\\n", lkl_uaccess_cache_enabled());return 0;}\n'
res = []


def check(name, ok, detail=""):
    res.append({"check": name, "ok": bool(ok), "detail": detail})


def run(flags):
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "p.c"); open(src, "w").write(PROBE)
        exe = os.path.join(d, "p")
        b = subprocess.run(["gcc", "-std=gnu11", "-Wall", "-Werror", "-I" + KDIR] + flags + [src, "-o", exe], capture_output=True, text=True)
        if b.returncode:
            return "build-failed: " + b.stderr[-200:]
        return subprocess.run([exe], capture_output=True, text=True).stdout.strip()


check("default compile: cache enabled", run([]) == "1", run([]))
check("-DLKL_TEST_NO_UACCESS_CACHE=1: cache bypassed", run(["-DLKL_TEST_NO_UACCESS_CACHE=1"]) == "0")
check("-DLKL_TEST_NO_UACCESS_CACHE (no value): cache bypassed", run(["-DLKL_TEST_NO_UACCESS_CACHE"]) == "0")
src = open(os.path.join(KDIR, "uaccess.c")).read()
check("uaccess.c includes the knob header", '#include "uaccess_knobs.h"' in src)
check("the cache hit is gated by lkl_uaccess_cache_enabled()", re.search(r"if \(lkl_uaccess_cache_enabled\(\) && lkl_uaccess_cache\.page &&", src) is not None)
check("the knob is not referenced anywhere else in uaccess.c", src.count("LKL_TEST_NO_UACCESS_CACHE") == 0)
leaks = []
for base in ("scripts", os.path.join("core", "build"), "Makefile", "config"):
    p = os.path.join(ROOT, base)
    files = [p] if os.path.isfile(p) else [os.path.join(dp, f) for dp, _, fs in os.walk(p) for f in fs if f.endswith((".py", ".mk", ".sh", ".config", "Makefile"))] if os.path.isdir(p) else []
    for f in files:
        try:
            t = open(f, errors="replace").read()
        except Exception:
            continue
        for m in re.finditer(r"LKL_TEST_NO_UACCESS_CACHE", t):
            leaks.append(os.path.relpath(f, ROOT))
check("no default build script/config sets the knob", not leaks, ",".join(sorted(set(leaks))))
os.makedirs(os.path.join(ROOT, "build", "core-uaccess-knobs-host"), exist_ok=True)
json.dump(res, open(os.path.join(ROOT, "build", "core-uaccess-knobs-host", "result.json"), "w"), indent=1)
for r in res:
    print(("ok   " if r["ok"] else "FAIL ") + r["check"] + (" " + r["detail"] if r["detail"] and not r["ok"] else ""))
sys.exit(0 if all(r["ok"] for r in res) else 1)
