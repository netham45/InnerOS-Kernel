#!/usr/bin/env python3
"""Mutation check of the LKL_PROC_STEPS counters (core/proc/proc_start.c proc_step_*, their hooks in proc_core.c / proc_thread.c) against core/proc/test/proc_host.c
(t_spawn_failures STEP_CASE / t_threads): the build WITH the knob (-DLKL_PROC_STEPS=1) is the control and must pass; every mutant must make the host test fail (a failed CHECK line)
or hang (bounded kill).  Also builds the control with the knob OFF (default): it must pass too and leave every counter zero (the test asserts that branch).
Exit 0 only if both controls pass and every mutant dies; writes build/core-proc-steps-mutation.json."""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
C = "core/proc/proc_core.c"
S = "core/proc/proc_start.c"
T = "core/proc/proc_thread.c"
M = [
    (C, "a failing fork1 is not counted", "spawn_fail(ep, proc_start_failed(PS_FORK1, err != 0 ? err : LKL_EINVAL));", "spawn_fail(ep, err != 0 ? err : LKL_EINVAL);"),
    (C, "the task stack refusal is not counted", "        proc_step_note(PS_EP_STACK, LKL_ENOMEM);\n", ""),
    (C, "the process record refusal is filed under the endpoint record", "        proc_step_note(PS_EP_PR, LKL_ENOMEM);", "        proc_step_note(PS_EP_REC, LKL_ENOMEM);"),
    (C, "the endpoint record refusal is not counted", "        proc_step_note(PS_EP_REC, LKL_ENOMEM);\n        return NULL;", "        return NULL;"),
    (C, "the done semaphore refusal is not counted", "        proc_step_note(PS_EP_SEM, LKL_ENOMEM);\n", ""),
    (C, "fork1 duration not recorded", "        proc_step_fork1(ft0, err != 0 || p2 == NULL);\n", ""),
    (C, "creations asked are not counted", "    proc_step_asked(0);\n", ""),
    (T, "kern_thr_alloc refusal is not counted", "        proc_step_note(PS_THR_ALLOC, err);\n", ""),
    (T, "thread requests asked are not counted", "    proc_step_asked(1);\n", ""),
    (S, "the failing step's errno is not kept", "    __atomic_store_n(&psteps.last_err[step], error, __ATOMIC_RELAXED);", "    __atomic_store_n(&psteps.last_err[step], 0, __ATOMIC_RELAXED);"),
    (S, "the live process count is not snapshotted", "    psteps.last.live_proc = __atomic_load_n(&proc_g.nlive, __ATOMIC_RELAXED);", "    psteps.last.live_proc = 0;"),
    (S, "the live stack count is not snapshotted", "    psteps.last.live_stacks = hs.ntask_stack;", "    psteps.last.live_stacks = 0;"),
    (S, "the failing call's duration is not kept apart", "    if (error != 0)\n        pstep_max(&psteps.fork1_fail_max, d);", "    (void)error;"),
    (S, "the child's vmspace_exec refusal is not named", "        proc_step_note(PS_VM_EXEC, err);\n", ""),
]
CC = ["cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-DLKL_VEC_TEST", "-DLKL_PROC_TEST", "-DLKL_CORE_TEST=1", "-DMOCK_14"]


def build_run(root, knob, out):
    exe = os.path.join(out, "ph")
    cmd = CC + ["-DLKL_PROC_STEPS=%d" % knob] + ["-I" + os.path.join(root, d) for d in ("core/include", "core/host", "core/vec", "core/vec/test", "core/mm", "core/dev", "core/proc", "kernel/arch/lkl/include")]
    srcs = [os.path.join(root, "core/proc", f) for f in sorted(os.listdir(os.path.join(root, "core/proc"))) if f.startswith("proc_") and f.endswith(".c")]
    srcs += [os.path.join(root, "core/vec", f) for f in sorted(os.listdir(os.path.join(root, "core/vec"))) if f.startswith("vec_") and f.endswith(".c")]
    srcs += [os.path.join(root, "core/dev/dev_errno.c"), os.path.join(root, "core/host/host_ft.c"), os.path.join(root, "core/proc/test/proc_host.c")]
    b = subprocess.run(cmd + srcs + ["-lpthread", "-o", exe], capture_output=True, text=True)
    if b.returncode != 0:
        return "BUILD_ERROR", b.stderr[-400:]
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=200)
    except subprocess.TimeoutExpired as e:
        return "TIMEOUT", ""
    txt = r.stdout + r.stderr
    first = next((l for l in txt.splitlines() if l.startswith("FAIL")), "")
    return ("PASS" if r.returncode == 0 else "FAIL"), (first or txt[-200:])


def main():
    res, bad = [], 0
    with tempfile.TemporaryDirectory(prefix="steps-mut-") as d:
        snap = os.path.join(d, "snap")
        os.makedirs(snap)
        shutil.copytree(os.path.join(ROOT, "core"), os.path.join(snap, "core"))
        os.makedirs(os.path.join(snap, "kernel/arch/lkl"))
        shutil.copytree(os.path.join(ROOT, "kernel/arch/lkl/include"), os.path.join(snap, "kernel/arch/lkl/include"))
        for knob in (0, 1):
            st, info = build_run(snap, knob, d)
            res.append({"control": "knob=%d" % knob, "status": st, "info": info[:200]})
            bad += st != "PASS"
        for i, (fn, name, old, new) in enumerate(M):
            root = os.path.join(d, "m%d" % i)
            shutil.copytree(snap, root)
            p = os.path.join(root, fn)
            base = open(p).read()
            if base.count(old) != 1:
                res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"})
                bad += 1
                continue
            open(p, "w").write(base.replace(old, new))
            st, info = build_run(root, 1, root)
            ok = st in ("FAIL", "TIMEOUT")
            res.append({"mutant": name, "status": "KILLED" if ok else ("SURVIVED" if st == "PASS" else st), "first_fail": info[:200]})
            bad += not ok
            shutil.rmtree(root)
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    with open(os.path.join(ROOT, "build", "core-proc-steps-mutation.json"), "w") as f:
        json.dump({"survivors_or_errors": bad, "results": res}, f, indent=1)
    for r in res:
        print(r.get("control") or r.get("mutant"), "->", r["status"], r.get("first_fail", r.get("info", "")))
    print("survivors/errors:", bad)
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
