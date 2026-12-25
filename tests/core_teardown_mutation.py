#!/usr/bin/env python3
"""Mutation check of the HALT/teardown fixes of the P-LIFE work (core/entry/boot.c lkl_core_teardown, core/host/host_stack.c lkl_host_stack_abandon).

The control build must pass; every mutant must make its host test FAIL (a failed CHECK line, not a build error) or hang (killed at the bound).
  * tests/core_entry_k1_host.c  test_teardown_refusals : every refusal named in the ring (once per change, repeat line every 64), the leaked-stack abandon decided BEFORE the RAM is
    released and only when the proc layer is stopped (R39/R43t: RAM released, then lkl_host_fini refused on every retry in <1 ms for ever)
  * tests/core_host_ops_host.c  test_stack_abandon     : lkl_host_fini completes after the abandon, the next init starts with clean accounting

Usage: tests/core_teardown_mutation.py        (exit 0 only if the control passes and every mutant dies; writes build/core-teardown-mutation.json)
"""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BOOT = "core/entry/boot.c"
STK = "core/host/host_stack.c"
ENTRY = ("tests/core_entry_host.py", ["python3", "tests/core_entry_host.py", "out.json"])
HOSTOPS = ("tests/core_host_ops_host.py", ["python3", "tests/core_host_ops_host.py"])
TEST_FILES = ["tests/core_entry_host.py", "tests/core_entry_host.c", "tests/core_entry_k1_host.c", "tests/core_host_mock.h",
              "tests/core_host_ops_host.py", "tests/core_host_ops_host.c"]
# Not a mutant: dropping `!proc_up` from the abandon condition is equivalent (the proc stage above returns EBUSY before this point unless proc_up was cleared); test_teardown_refusals
# still proves that a busy proc layer is refused as 'proc' and nothing is abandoned.
M = [
    (BOOT, ENTRY, "leaked stacks never abandoned (HALT refused for ever by lkl_host_fini)", "            (void)lkl_host_stack_abandon();\n", "            (void)0;\n"),
    (BOOT, ENTRY, "abandon after the guest RAM was released (the refusal comes after the release again)",
     "            (void)lkl_host_stack_abandon();\n        }\n        if (host_thread_fini() != 0) {\n            TEARDOWN_BUSY(\"host-anchor\", 0, 0);\n            return LKL_EBUSY;\n        }\n        e = lkl_host_mem_release();\n",
     "        }\n        if (host_thread_fini() != 0) {\n            TEARDOWN_BUSY(\"host-anchor\", 0, 0);\n            return LKL_EBUSY;\n        }\n        e = lkl_host_mem_release();\n        if (hs.ntask_stack != 0 && !lkl_ld32(&lkl_keep.proc_up))\n            (void)lkl_host_stack_abandon();\n"),
    (BOOT, ENTRY, "refusals not written to the ring (the production behaviour of R39/R43t)", "#define TEARDOWN_BUSY(what, a, b) teardown_busy(what, a, b)", "#define TEARDOWN_BUSY(what, a, b) ((void)(a), (void)(b), (void)teardown_busy)"),
    (BOOT, ENTRY, "identical refusals logged every time (ring flooded at 10 retries per second)", "int changed = td_last_what != what || td_last_a != a || td_last_b != b;", "int changed = 1;"),
    (BOOT, ENTRY, "no repeat line (a stuck teardown looks dead)", "} else if (++td_same % TD_REPEAT_EVERY != 0) {", "} else if (1) {"),
    (BOOT, ENTRY, "no detail line (nkthread/nparked/ntask_stack/proc balance missing)", "    if (changed && what[0] != 'f' /* frame */ && what[0] != 'c' /* console */)\n        teardown_detail();", "    (void)teardown_detail;"),
    (BOOT, ENTRY, "spare kthreads not stopped before the kthread wait (FINI of a PREPAREd core refused after its whole bound)", "        lkl_host_spare_stop();\n", ""),
    (BOOT, ENTRY, "spare kthreads told to stop only after the kthread wait (the wait runs out before they are told)",
     "        lkl_host_spare_stop();\n        for (;;) {\n            host_rec_for_each(reap_one, (void *)0);\n            lkl_host_stats(&hs);\n            if (hs.nkthread <= lkl_host_irq_pump_count()) /* the IRQ pumps remain until host_thread_fini */\n                break;\n            if (!teardown_left(start_ns, timeout_ms)) {\n                TEARDOWN_BUSY(\"kthreads\", hs.nkthread, hs.nparked);\n",
     "        for (;;) {\n            host_rec_for_each(reap_one, (void *)0);\n            lkl_host_stats(&hs);\n            if (hs.nkthread <= lkl_host_irq_pump_count()) /* the IRQ pumps remain until host_thread_fini */\n                break;\n            if (!teardown_left(start_ns, timeout_ms)) {\n                TEARDOWN_BUSY(\"kthreads\", hs.nkthread, hs.nparked);\n                lkl_host_spare_stop();\n"),
    (STK, HOSTOPS, "abandon does not release the accounting (host_fini still refuses)", "    H_STORE(&abandoned, 1);\n    return n;", "    (void)abandoned;\n    return n;"),
    (STK, HOSTOPS, "abandon flag survives the next init (clean accounting lost)", "    H_STORE(&abandoned, 0);\n    H_STORE(&hw_task_max, 0);", "    H_STORE(&hw_task_max, 0);"),
    (STK, HOSTOPS, "the guest's RAM is released under a kernel thread's stack", "    return H_LOAD(&nkthread) != 0 || host_stack_live() != 0;", "    return host_stack_live() != 0;"),
]


def snapshot(dst):
    shutil.copytree(os.path.join(ROOT, "core"), os.path.join(dst, "core"))
    os.makedirs(os.path.join(dst, "kernel", "arch", "lkl"))
    shutil.copytree(os.path.join(ROOT, "kernel", "arch", "lkl", "include"), os.path.join(dst, "kernel", "arch", "lkl", "include"))
    os.makedirs(os.path.join(dst, "tests"))
    for f in TEST_FILES:
        shutil.copy(os.path.join(ROOT, f), os.path.join(dst, f))


def run(cmd, cwd, bound=240):
    try:
        r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=bound)
        return r.returncode, r.stdout + r.stderr, False
    except subprocess.TimeoutExpired as e:
        return -9, (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or ""), True


def main():
    res = []
    surv = 0
    with tempfile.TemporaryDirectory(prefix="td-mut-") as d:
        ctl = os.path.join(d, "control")
        snapshot(ctl)
        for name, (_, cmd) in (("entry", ENTRY), ("host_ops", HOSTOPS)):
            rc, out, to = run(cmd, ctl)
            ok = rc == 0 and not to
            res.append({"control": name, "exit": rc, "status": "PASS" if ok else "CONTROL_FAILED", "tail": out[-300:]})
            if not ok:
                surv += 1
        for i, (fn, (_, cmd), name, old, new) in enumerate(M):
            root = os.path.join(d, "m%d" % i)
            snapshot(root)
            p = os.path.join(root, fn)
            base = open(p).read()
            if base.count(old) != 1:
                res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"})
                surv += 1
                continue
            open(p, "w").write(base.replace(old, new))
            rc, out, to = run(cmd, root)
            failed_check = "FAIL " in out or "failures" in out and "0 failures" not in out and ' "failures":0' not in out
            build_err = "error:" in out and "FAIL " not in out
            if to or (rc != 0 and not build_err):
                status = "KILLED(timeout)" if to else "KILLED"
            elif rc != 0:
                status = "BUILD_ERROR"
                surv += 1
            else:
                status = "SURVIVED"
                surv += 1
            first = next((l for l in out.splitlines() if "FAIL" in l), "")
            res.append({"mutant": name, "status": status, "exit": rc, "first_fail": first[:200]})
            shutil.rmtree(root)
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    with open(os.path.join(ROOT, "build", "core-teardown-mutation.json"), "w") as f:
        json.dump({"survivors_or_errors": surv, "results": res}, f, indent=1)
    for r in res:
        print(r.get("control") or r.get("mutant"), "->", r["status"], r.get("first_fail", ""))
    print("survivors/errors:", surv)
    return 0 if surv == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
