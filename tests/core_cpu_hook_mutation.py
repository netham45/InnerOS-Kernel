#!/usr/bin/env python3
"""Mutation check of the lkl_host_cpu_hook call sites (PS5 LKL_TARGET_GAME_CORES_ONLY plumbing): the kthread start (core/host/host_thread.c, checked by tests/core_host_ops_host.c test_cpu_hook), the
fork child (core/proc/proc_core.c) and the clone thread (core/proc/proc_thread.c), checked by core/proc/test/proc_host.c t_threads.  The unmutated tree is the control and must pass; every mutant must make
its test fail.  Exit 0 only if the controls pass and every mutant dies; writes build/core-cpu-hook-mutation.json."""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
H = "core/host/host_thread.c"
C = "core/proc/proc_core.c"
T = "core/proc/proc_thread.c"
HOOK_K = "    if (lkl_host_cpu_hook != NULL)\n        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, host_curthread(), l->name);"
M = [
    (H, "the kthread start does not call the hook", HOOK_K, "    if (0)\n        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, host_curthread(), l->name);"),
    (H, "the kthread hook gets no name", "lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, host_curthread(), l->name);", "lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, host_curthread(), NULL);"),
    ("core/host/host.c", "fini does not clear the hook", "    lkl_host_cpu_hook = NULL;\n", ""),
    (C, "the fork child is not reported", "        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, td2, NULL);", "        (void)0;"),
    (C, "the fork child is reported with the creator's td", "(void)lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, td2, NULL);", "(void)lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, td, NULL);"),
    (T, "the clone thread is not reported", "        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, newtd, NULL);", "        (void)0;"),
    (T, "the clone thread is reported with the creator's td", "(void)lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, newtd, NULL);", "(void)lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, td, NULL);"),
]
PROC_CC = ["cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-DLKL_VEC_TEST", "-DLKL_PROC_TEST", "-DLKL_CORE_TEST=1", "-DMOCK_14"]


def run_proc(root, out):
    exe = os.path.join(out, "ph")
    cmd = PROC_CC + ["-I" + os.path.join(root, d) for d in ("core/include", "core/host", "core/vec", "core/vec/test", "core/mm", "core/dev", "core/proc", "kernel/arch/lkl/include")]
    srcs = [os.path.join(root, "core/proc", f) for f in sorted(os.listdir(os.path.join(root, "core/proc"))) if f.startswith("proc_") and f.endswith(".c")]
    srcs += [os.path.join(root, "core/vec", f) for f in sorted(os.listdir(os.path.join(root, "core/vec"))) if f.startswith("vec_") and f.endswith(".c")]
    srcs += [os.path.join(root, "core/dev/dev_errno.c"), os.path.join(root, "core/host/host_ft.c"), os.path.join(root, "core/proc/test/proc_host.c")]
    b = subprocess.run(cmd + srcs + ["-lpthread", "-o", exe], capture_output=True, text=True)
    if b.returncode != 0:
        return "BUILD_ERROR", b.stderr[-300:]
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=200)
    except subprocess.TimeoutExpired:
        return "TIMEOUT", ""
    txt = r.stdout + r.stderr
    first = next((l for l in txt.splitlines() if l.startswith("FAIL")), "")
    return ("PASS" if r.returncode == 0 else "FAIL"), (first or txt[-200:])


def run_host(root):
    r = subprocess.run([sys.executable, os.path.join(root, "tests/core_host_ops_host.py")], capture_output=True, text=True, timeout=400)
    try:
        d = json.loads(r.stdout.strip().splitlines()[-1])
    except Exception:
        return "BUILD_ERROR", (r.stdout + r.stderr)[-300:]
    run = (d.get("runs") or [{}])[0]
    return ("PASS" if d.get("ok") else "FAIL"), " ".join(run.get("stderr_tail", [])[:1]) or str(run.get("stdout"))


def check(fn, root, out):
    return run_proc(root, out) if fn.startswith("core/proc/") else run_host(root)


def main():
    res, bad = [], 0
    with tempfile.TemporaryDirectory(prefix="cpuhook-mut-") as d:
        snap = os.path.join(d, "snap")
        os.makedirs(snap)
        shutil.copytree(os.path.join(ROOT, "core"), os.path.join(snap, "core"))
        shutil.copytree(os.path.join(ROOT, "tests"), os.path.join(snap, "tests"))
        os.makedirs(os.path.join(snap, "kernel/arch/lkl"))
        os.makedirs(os.path.join(snap, "build"))
        shutil.copytree(os.path.join(ROOT, "kernel/arch/lkl/include"), os.path.join(snap, "kernel/arch/lkl/include"))
        for name, fn in (("control proc", "core/proc/x"), ("control host", "core/host/x")):
            st, info = check(fn, snap, d)
            res.append({"control": name, "status": st, "info": info[:200]})
            bad += st != "PASS"
        for i, (fn, name, old, new) in enumerate(M):
            root = os.path.join(d, "m%d" % i)
            shutil.copytree(snap, root)
            p = os.path.join(root, fn)
            base = open(p).read()
            if base.count(old) != 1:
                res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"})
                bad += 1
                shutil.rmtree(root)
                continue
            open(p, "w").write(base.replace(old, new))
            st, info = check(fn, root, root)
            ok = st in ("FAIL", "TIMEOUT")
            res.append({"mutant": name, "status": "KILLED" if ok else ("SURVIVED" if st == "PASS" else st), "first_fail": info[:200]})
            bad += not ok
            shutil.rmtree(root)
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    with open(os.path.join(ROOT, "build", "core-cpu-hook-mutation.json"), "w") as f:
        json.dump({"survivors_or_errors": bad, "results": res}, f, indent=1)
    for r in res:
        print(r.get("control") or r.get("mutant"), "->", r["status"], r.get("first_fail", r.get("info", "")))
    print("core_cpu_hook_mutation: %d survivor(s)/error(s)" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
