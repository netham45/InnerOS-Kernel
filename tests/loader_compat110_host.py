#!/usr/bin/env python3
"""Build and run tests/loader_compat110_host.c (kmod/lkl_loader/lkl_compat110.h against stand-in FreeBSD definitions) as stock 11.0 (1100122), 11.4 (1104001) and
14.4 (1400000), plain and under ASan+UBSan.  Each run writes a NEW directory build/loader-compat110-host/<UTC time>-<pid>/result.json (never overwrites a receipt).
Usage: tests/loader_compat110_host.py"""
import datetime, json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "loader-compat110-host", datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S") + "-" + str(os.getpid()))


def main():
    os.makedirs(OUT, exist_ok=False)
    runs, ok = [], True
    for ver in (1100122, 1104001, 1400000):
        for name, flags in (("plain", ["-O1"]), ("asan", ["-O1", "-fsanitize=address,undefined"])):
            exe = os.path.join(OUT, f"t_{ver}_{name}")
            b = subprocess.run(["gcc", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", f"-DFREEBSD_VERSION={ver}", *flags,
                                os.path.join(ROOT, "tests", "loader_compat110_host.c"), "-o", exe], capture_output=True, text=True)
            rec = {"freebsd_version": ver, "variant": name, "build_exit": b.returncode, "build_stderr": b.stderr[-1200:]}
            if b.returncode == 0:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                rec.update(exit=r.returncode, stdout=r.stdout.strip().splitlines()[-1:], stderr_tail=r.stderr.strip().splitlines()[-4:])
                ok = ok and r.returncode == 0
            else:
                ok = False
            runs.append(rec)
    # The loader's REAL offset lists from core/include/lkl_kabi.h through the loader's X macro (LKL_OFF), expanded separately: the REQUIRED list (LKL_KABI_OFFSETS) must
    # expand exactly like the old `__offsetof(struct s, f)` form on every tier with no LKL_KABI_ABSENT at all; the OPTIONAL list (LKL_KABI_OPTIONAL_OFFSETS) must contain
    # thread.td_sa and fork_req.fr_flags2 (KABI 11: optional, absent only with LKL_KABI_CAP_STACK_SYSCALL_ARGS) and on stock 11.0 exactly those two become
    # LKL_KABI_ABSENT, on 11.4/14.4 none.  (The required and the optional list share no field.)
    import re
    expand = {}
    for ver in (1100122, 1104001, 1400000):
        res_lists = {}
        for lst in ("LKL_KABI_OFFSETS", "LKL_KABI_OPTIONAL_OFFSETS"):
            src = os.path.join(OUT, f"expand_{lst}_{ver}.c")
            open(src, "w").write(f"#define __FreeBSD_version {ver}\n#define __offsetof(t, f) OFFSETOF(t, f)\n#define LKL_COMPAT110_NO_SYSPROTO 1\n"
                                 f'#include "kmod/lkl_loader/lkl_compat110.h"\n#include "core/include/lkl_kabi.h"\n'
                                 f"#define X(s, f) k->s##_##f = LKL_OFF(s, f);\n{lst}(X)\n")
            a = subprocess.run(["gcc", "-E", "-P", "-I", ROOT, "-I", os.path.join(ROOT, "core/include"), src], capture_output=True, text=True, cwd=ROOT)
            res_lists[lst] = (a.returncode, re.findall(r"k->(\w+) = ([^;]*);", a.stdout))
        legacy = os.path.join(OUT, f"legacy_{ver}.c")
        open(legacy, "w").write('#define __offsetof(t, f) OFFSETOF(t, f)\n#include "core/include/lkl_kabi.h"\n#define X(s, f) k->s##_##f = __offsetof(struct s, f);\nLKL_KABI_OFFSETS(X)\n')
        l = subprocess.run(["gcc", "-E", "-P", "-I", ROOT, "-I", os.path.join(ROOT, "core/include"), legacy], capture_output=True, text=True, cwd=ROOT)
        legacy_assigns = re.findall(r"k->(\w+) = ([^;]*);", l.stdout)
        rc_req, req = res_lists["LKL_KABI_OFFSETS"]
        rc_opt, opt = res_lists["LKL_KABI_OPTIONAL_OFFSETS"]
        req_absent = sorted(n for n, v in req if "0xffffffffu" in v)
        opt_absent = sorted(n for n, v in opt if "0xffffffffu" in v)
        same = [(n, re.sub(r"[()\s]", "", v)) for n, v in req] == [(n, re.sub(r"[()\s]", "", v)) for n, v in legacy_assigns]
        opt_names = {n for n, _ in opt}
        req_names = {n for n, _ in req}
        two = {"fork_req_fr_flags2", "thread_td_sa"}
        want = sorted(two) if ver < 1101000 else []
        good = (rc_req == 0 and rc_opt == 0 and l.returncode == 0 and len(req) == len(legacy_assigns) > 40 and req_absent == [] and opt_absent == want and same
                and two <= opt_names and not (two & req_names) and not (opt_names & req_names))
        expand[str(ver)] = {"required_fields": len(req), "required_absent": req_absent, "optional_fields": len(opt), "optional_absent": opt_absent,
                            "td_sa_fr_flags2_optional_only": bool(two <= opt_names and not (two & req_names)), "same_as_legacy_for_required": same, "ok": good}
        ok = ok and good
    res = {"test": "loader_compat110_host", "runs": runs, "x_list_expansion": expand, "ok": ok, "receipt": os.path.join(OUT, "result.json")}
    json.dump(res, open(res["receipt"], "w"), indent=1)
    print(json.dumps(res))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
