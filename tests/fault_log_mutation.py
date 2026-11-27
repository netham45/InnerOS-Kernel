#!/usr/bin/env python3
"""Mutation check for tests/fault_log_host.c: each mutant of fault_log.h, built in a private temp copy (the real header is never touched), must make the
host test FAIL.  Writes build/fault-log-mutation/result.json (separate from build/fault-log-host/result.json).  Usage: tests/fault_log_mutation.py"""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# every run writes a NEW directory (never overwrites a cited receipt): build/fault-log-mutation/<UTC time>-<pid>/ or --out DIR
import datetime
OUT = os.path.join(ROOT, "build", "fault-log-mutation", datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S") + "-" + str(os.getpid()))
if "--out" in sys.argv:
    OUT = sys.argv[sys.argv.index("--out") + 1]
HDR = "kernel/arch/lkl/kernel/ext_user/fault_log.h"
MUTANTS = {
    "drop_not_counted": ("\t\tr->drops++;\n", ""),
    "capacity_off_by_one": (">= LKL_FAULT_LOG_SLOTS) {", "> LKL_FAULT_LOG_SLOTS) {"),
    "pop_newest": ("*out = r->rec[r->tail & (LKL_FAULT_LOG_SLOTS - 1u)];\n\tr->tail++;", "*out = r->rec[(r->head - 1u) & (LKL_FAULT_LOG_SLOTS - 1u)];\n\tr->tail++;"),
    "recorded_not_counted": ("\tr->recorded++;\n", ""),
    "emit_wrong_level": ("(rec->flags & LKL_FAULT_F_INIT) ? LKL_FAULT_EMERG : LKL_FAULT_INFO", "LKL_FAULT_INFO"),
    "emit_mapref_wrong_level": ("LKL_FAULT_ERR, (int)rec->error", "LKL_FAULT_INFO, (int)rec->error"),
    "emit_no_code_line": ('\t\tLKL_FAULT_PRINTK("%sCode: %*ph\\n", lvl, (int)LKL_FAULT_LOG_CODE, rec->code);', "\t\t(void)lvl;"),
}


def main():
    os.makedirs(OUT, exist_ok=False)
    src = open(os.path.join(ROOT, HDR)).read()
    results = {}
    for name, (old, new) in MUTANTS.items():
        if old not in src:
            results[name] = {"error": "pattern not found"}
            continue
        with tempfile.TemporaryDirectory(prefix="fl-mut-") as d:
            os.makedirs(os.path.join(d, os.path.dirname(HDR)))
            os.makedirs(os.path.join(d, "tests"))
            open(os.path.join(d, HDR), "w").write(src.replace(old, new, 1))
            shutil.copy(os.path.join(ROOT, "tests/fault_log_host.c"), os.path.join(d, "tests/fault_log_host.c"))
            exe = os.path.join(d, "t")
            b = subprocess.run(["gcc", "-O1", "-std=gnu11", "-w", os.path.join(d, "tests/fault_log_host.c"), "-o", exe, "-lpthread"], capture_output=True, text=True)
            if b.returncode:
                results[name] = {"build_exit": b.returncode, "stderr": b.stderr[-300:], "caught": False}
                continue
            r = subprocess.run([exe], capture_output=True, text=True, timeout=300)
            results[name] = {"exit": r.returncode, "stdout": r.stdout.strip().splitlines()[-1:], "caught": r.returncode != 0}
    ok = all(v.get("caught") for v in results.values())
    rec = {"test": "fault_log_mutation", "mutants": results, "ok": ok}
    json.dump(rec, open(os.path.join(OUT, "result.json"), "w"), indent=1)
    rec["receipt"] = os.path.join(OUT, "result.json")
    print(json.dumps(rec))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
