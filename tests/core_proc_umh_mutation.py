#!/usr/bin/env python3
"""Mutation check of core/proc/proc_umh.c (and its hooks in proc_spawn.c / proc_core.c) against core/proc/test/proc_host.c (t_umh: WAIT_EXEC / NO_WAIT / WAIT_PROC,
exec and pre-exec failures, the nested case where SPAWN's exec requests a helper while holding launcher_lock, the helper-exec child's own request, DEAD-free
lifecycle).  Every mutant must make the host test fail or hang (60 s bound = killed).  Exit 0 only if all die.  Writes build/core-proc-umh-mutation.json."""
import json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
U = "core/proc/proc_umh.c"
M = [
    # ---- the deadlock-freedom invariant: the serving thread must never need launcher_lock
    (U, "umh thread takes launcher_lock around a serve (the deadlock)", "            (void)proc_call_nounwind(umh_serve_body, &run);",
     "            PHOST->mutex_lock(proc_g.launcher_lock);\n            (void)proc_call_nounwind(umh_serve_body, &run);\n            PHOST->mutex_unlock(proc_g.launcher_lock);"),
    (U, "umh drain takes launcher_lock", "                (void)proc_call_nounwind(umh_drain_body, NULL);",
     "            { PHOST->mutex_lock(proc_g.launcher_lock); (void)proc_call_nounwind(umh_drain_body, NULL); PHOST->mutex_unlock(proc_g.launcher_lock); }"),
    (U, "helper cloned from the SPAWN launcher", "lkl_external_task_clone(umh.launcher, 0, LKL_ET_SIGCHLD, comm, &child);", "lkl_external_task_clone(proc_g.launcher, 0, LKL_ET_SIGCHLD, comm, &child);"),
    # ---- cancellation at stop / DEAD (t_umh_cancel)
    (U, "queued requests not cancelled at stop", "        if (!lkl_host_is_dead())\n            umh_finish(r, -E_CANCELED);\n    for (;;) {", "        (void)r;\n    for (;;) {"),
    (U, "queued requests cancelled with the wrong errno", "            umh_finish(r, -E_CANCELED);\n    for (;;) {", "            umh_finish(r, -E_NXIO);\n    for (;;) {"),
    (U, "queued requests completed with success when cancelled", "            umh_finish(r, -E_CANCELED);\n    for (;;) {", "            umh_finish(r, 0);\n    for (;;) {"),
    (U, "queued requests cancelled even after DEAD", "        if (!lkl_host_is_dead())\n            umh_finish(r, -E_CANCELED);\n    for (;;) {", "        umh_finish(r, -E_CANCELED);\n    for (;;) {"),
    (U, "PROC waiters not cancelled at stop", "        if (!lkl_host_is_dead())\n            umh_finish(w->req, -E_CANCELED);\n        proc_free(w);", "        proc_free(w);"),
    (U, "PROC waiters cancelled with the wrong errno", "            umh_finish(w->req, -E_CANCELED);\n        proc_free(w);", "            umh_finish(w->req, -E_NXIO);\n        proc_free(w);"),
    (U, "PROC waiters cancelled even after DEAD", "        if (!lkl_host_is_dead())\n            umh_finish(w->req, -E_CANCELED);\n        proc_free(w);", "        umh_finish(w->req, -E_CANCELED);\n        proc_free(w);"),
    (U, "cancelled waiter leaked", "            umh_finish(w->req, -E_CANCELED);\n        proc_free(w);", "            umh_finish(w->req, -E_CANCELED);"),
    (U, "queue served after DEAD", "            if (lkl_host_is_dead())\n                continue;                       /* no Linux after DEAD: nobody to complete */", "            (void)0;"),
    (U, "stopping ignored by the serving loop (queued requests served at stop)", "r = __atomic_load_n(&umh.stopping, __ATOMIC_ACQUIRE) ? NULL : umh_pop();", "r = umh_pop();"),
    (U, "helpers not counted (events never drain)", "    __atomic_add_fetch(&umh.nlive, 1, __ATOMIC_ACQ_REL);\n    err = lkl_endpoint_create(", "    err = lkl_endpoint_create("),
    (U, "event gate inverted", "__atomic_load_n(&umh.nlive, __ATOMIC_ACQUIRE) == 0)", "__atomic_load_n(&umh.nlive, __ATOMIC_ACQUIRE) != 0)"),
    (U, "events drain only for UMH_WAIT_PROC helpers (the NO_WAIT / WAIT_EXEC zombie leak)", "__atomic_load_n(&umh.nlive, __ATOMIC_ACQUIRE) == 0)", "__atomic_load_n(&umh.nwaits, __ATOMIC_ACQUIRE) == 0)"),
    # ---- request flow
    (U, "launch does not queue", "    if (umh.q_tail != NULL)\n        umh.q_tail->core = req;\n    else\n        umh.q_head = req;\n    umh.q_tail = req;\n", ""),
    (U, "launch does not wake", "    PHOST->sem_up(umh.sem);\n    return 0;\n}\n\nstatic struct lkl_umh_req *\numh_pop", "    return 0;\n}\n\nstatic struct lkl_umh_req *\numh_pop"),
    (U, "launch refused while running", "if (!__atomic_load_n(&umh.running, __ATOMIC_ACQUIRE) || __atomic_load_n(&umh.stopping, __ATOMIC_ACQUIRE))\n        return -E_NXIO;", "if (1)\n        return -E_NXIO;"),
    (U, "queue pops the tail side wrongly", "        umh.q_head = r->core;\n        if (umh.q_head == NULL)\n            umh.q_tail = NULL;", "        umh.q_head = NULL;\n        umh.q_tail = NULL;"),
    (U, "child comm not the base name", "    const char *base = umh_base(r->path);", "    const char *base = r->path;"),
    (U, "wrong exit signal for the clone", "lkl_external_task_clone(umh.launcher, 0, LKL_ET_SIGCHLD, comm, &child);", "lkl_external_task_clone(umh.launcher, 0, 0, comm, &child);"),
    (U, "plain exec instead of lkl_umh_exec (no pre-exec work)", "x = lkl_umh_exec(child, r, (const char *const *)r->argv, (const char *const *)r->envp);", "x = lkl_ext_user_exec(child, r->path, (const char *const *)r->argv, (const char *const *)r->envp);"),
    (U, "exec failure not completed", "        umh_log(\"exec failed\", pid, e);\n        umh_finish(r, e);", "        umh_log(\"exec failed\", pid, e);"),
    (U, "exec failure completes with 0", "        umh_log(\"exec failed\", pid, e);\n        umh_finish(r, e);", "        umh_log(\"exec failed\", pid, e);\n        umh_finish(r, 0);"),
    (U, "exec failure leaves the task alive", "        umh_kill_task(child, 127 << 8);\n        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);\n        umh_log(\"exec failed\"", "        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);\n        umh_log(\"exec failed\""),
    (U, "kill does not release the handle", "    (void)lkl_external_task_release(task);\n}\n\nstatic const char *", "}\n\nstatic const char *"),
    (U, "image-ready test inverted", "    if (x != LKL_EXT_USER_EXEC_IMAGE_READY) {\n        int e", "    if (x == LKL_EXT_USER_EXEC_IMAGE_READY) {\n        int e"),
    (U, "WAIT_EXEC not completed after the endpoint", "    if (w == NULL)\n        umh_finish(r, 0);", "    if (w == NULL)\n        (void)0;"),
    (U, "WAIT_PROC completed at once", "    if (w == NULL)\n        umh_finish(r, 0);", "    umh_finish(r, 0);"),
    (U, "wait bit wrong", "#define UMH_WAIT_PROC_BIT 0x02", "#define UMH_WAIT_PROC_BIT 0x01"),
    (U, "waiter not registered", "        w->next = umh.waits;\n        umh.waits = w;\n", "        w->next = NULL;\n"),
    (U, "waiter matched by the wrong pid", "            if (w->pid == pid) {", "            if (w->pid == pid + 1) {"),
    (U, "wait status lost", "            lkl_umh_done(umh.launcher, w->req, res.wait_status);", "            lkl_umh_done(umh.launcher, w->req, 0);"),
    (U, "waiter never removed on completion", "                *pp = w->next;\n                __atomic_sub_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);\n                break;\n            }\n        proc_unlock();\n        if (w != NULL) {", "                __atomic_sub_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);\n                break;\n            }\n        proc_unlock();\n        if (w != NULL) {"),
    (U, "drain not triggered by events", "    __atomic_store_n(&umh.drain_req, 1, __ATOMIC_RELEASE);\n    PHOST->sem_up(umh.sem);\n}", "}"),
    (U, "drain request ignored", "if (__atomic_exchange_n(&umh.drain_req, 0, __ATOMIC_ACQ_REL) != 0 && !lkl_host_is_dead())", "if (0)"),
    (U, "completion without a Linux context", "    if (lkl_external_task_bind(umh.launcher) == 0) {\n        lkl_umh_done(umh.launcher, req, retval);\n        (void)lkl_external_task_unbind(umh.launcher);", "    {\n        lkl_umh_done(umh.launcher, req, retval);"),
    (U, "launcher never created", "    r = lkl_external_task_clone(init, 0, LKL_ET_SIGCHLD, \"lkl-umh\", &h);", "    r = -1;"),
    (U, "launcher not a kthread", "        r = lkl_external_task_set_kthread(h);", "        r = 0;"),
    (U, "ops never registered", "    if (lkl_ext_user_register_umh_ops(&umh_ops) != 0)", "    if (0)"),
    (U, "ops not cleared at stop", "        (void)lkl_ext_user_register_umh_ops(NULL);\n    __atomic_store_n(&umh.stopping", "        (void)0;\n    __atomic_store_n(&umh.stopping"),
    (U, "thread not joined at stop", "        if (PHOST->thread_join(umh.tid) != 0)\n            return 1;\n        umh.tid = 0;", "        umh.tid = 0;"),
    (U, "stop does not wake the thread", "    __atomic_store_n(&umh.running, 0, __ATOMIC_RELEASE);\n    PHOST->sem_up(umh.sem);\n    if (umh.tid != 0) {", "    __atomic_store_n(&umh.running, 0, __ATOMIC_RELEASE);\n    if (umh.tid != 0) {"),
    ("core/proc/proc_spawn.c", "umh launcher not prepared", "    proc_umh_prepare(init);", "    (void)0;"),
    ("core/proc/proc_spawn.c", "serving not started", "    else\n        proc_umh_start();", "    else\n        (void)0;"),
    ("core/proc/proc_core.c", "unbind event does not reap helpers", "    proc_umh_event();", "    (void)0;"),
    ("core/proc/proc_core.c", "fini does not stop the umh thread", "    if (proc_umh_stop() != 0)", "    if (0)"),
]


def main():
    res, surv = [], 0
    global ROOT
    # Freeze the sources ONCE: the sandbox of every mutant is copied from this snapshot, so edits made to the live tree while the (long) run is going cannot leak into it.
    snap = tempfile.mkdtemp(prefix="umh-mut-snap-")
    shutil.copytree(os.path.join(ROOT, "core"), os.path.join(snap, "core"))
    os.makedirs(os.path.join(snap, "kernel", "arch", "lkl"))
    shutil.copytree(os.path.join(ROOT, "kernel", "arch", "lkl", "include"), os.path.join(snap, "kernel", "arch", "lkl", "include"))
    out_root, ROOT = ROOT, snap
    for fn, name, old, new in M:
        base = open(os.path.join(ROOT, fn)).read()
        if base.count(old) != 1:
            res.append({"mutant": name, "status": "PATTERN_NOT_FOUND" if base.count(old) == 0 else "PATTERN_AMBIGUOUS"}); surv += 1; continue
        with tempfile.TemporaryDirectory() as d:
            root = os.path.join(d, "r")
            shutil.copytree(os.path.join(ROOT, "core"), os.path.join(root, "core"))
            os.makedirs(os.path.join(root, "kernel", "arch", "lkl"))
            shutil.copytree(os.path.join(ROOT, "kernel", "arch", "lkl", "include"), os.path.join(root, "kernel", "arch", "lkl", "include"))
            open(os.path.join(root, fn), "w").write(base.replace(old, new, 1))
            exe = os.path.join(d, "t")
            srcs = [os.path.join(root, "core/proc", f) for f in sorted(os.listdir(os.path.join(root, "core/proc"))) if f.startswith("proc_") and f.endswith(".c")]
            srcs += [os.path.join(root, "core/vec", f) for f in sorted(os.listdir(os.path.join(root, "core/vec"))) if f.startswith("vec_") and f.endswith(".c")]
            cmd = ["cc", "-std=gnu11", "-O1", "-w", "-DLKL_VEC_TEST", "-DLKL_PROC_TEST", "-DLKL_CORE_TEST=1", "-DMOCK_14"] + \
                  ["-I" + os.path.join(root, p) for p in ("core/include", "core/host", "core/vec", "core/vec/test", "core/mm", "core/dev", "core/proc", "kernel/arch/lkl/include")] + \
                  srcs + [os.path.join(root, "core/dev/dev_errno.c"), os.path.join(root, "core/host/host_ft.c"), os.path.join(root, "core/proc/test/proc_host.c"), "-lpthread", "-o", exe]
            b = subprocess.run(cmd, capture_output=True, text=True)
            if b.returncode != 0:
                res.append({"mutant": name, "status": "BUILD_FAILED", "stderr": b.stderr[-300:]}); surv += 1; continue
            try:
                killed = subprocess.run([exe], capture_output=True, text=True, timeout=90).returncode != 0
            except subprocess.TimeoutExpired:
                killed = True
            res.append({"mutant": name, "status": "killed" if killed else "SURVIVED"})
            surv += 0 if killed else 1
        print(res[-1]["status"], "-", name, flush=True)
    os.makedirs(os.path.join(out_root, "artifacts", "contract-umh"), exist_ok=True)
    import time; out = os.path.join(out_root, "artifacts", "contract-umh", "core-proc-umh-mutation-%s.json" % time.strftime("%Y%m%dT%H%M%S")); json.dump({"mutants": res, "survivors": surv, "build_failed": sum(1 for r in res if r["status"] == "BUILD_FAILED"), "killed": sum(1 for r in res if r["status"] == "killed")}, open(out, "w"), indent=1); print("receipt:", out)
    print("survivors:", surv)
    shutil.rmtree(snap, ignore_errors=True)
    return 1 if surv else 0


if __name__ == "__main__":
    sys.exit(main())
