/*
 * proc_exec.c - EXEC_IMAGE_READY from a syscall (plan 3.5): execve inside the Linux task completed; the BSD process
 * is reset IN PLACE (same pid, same proc, same thread): retire the sibling threads with thread_single(SINGLE_EXIT) (Linux killed them and
 * sent EXIT actions), vmspace_exec + a new placeholder, a new vmproj attached in place of the old one, start registers
 * from the lifecycle, p_comm updated.  A vfork child's exec releases the parent via lkl_external_task_exec_detach.
 */
#include "proc_internal.h"

/* Retire the other threads of the process exactly as execve does: thread_single(p, SINGLE_EXIT) (11.4 kern_exec.c
 * kern_execve -> exec_new_vmspace path, kern_thread.c thread_single).  Linux has already zapped every sibling, so they
 * are running their EXIT hooks (kern_thr_exit -> thread_exit); thread_exit wakes the single-threading thread when the
 * last one is gone (kern_thread.c thread_exit: P_SHOULDSTOP == P_STOPPED_SINGLE, p_numthreads == p_suspcount ->
 * thread_unsuspend_one) and thread_single also waits for p_exitthreads to drain, i.e. until the siblings have left the
 * CPU (cpu_throw) - no thread still runs on the old vmspace.  It leaves the process unthreaded (P_HADTHREADS cleared).
 * Returns 0, or a FreeBSD errno (EBUSY: someone else is single-threading the process, e.g. exit1). */
static int
retire_siblings(void *proc)
{
    int r;

    proc_plock(proc);
    r = VI->thread_single(proc, P_SINGLE_EXIT_MODE);
    proc_punlock(proc);
    return r != 0 ? LKL_EBUSY : 0;
}

/* Rare-path diagnostic into the log ring: "core: exec failed <step> tgid= tid= err=".  A failed native exec leaves the new Linux image without a native
 * projection (every fault then returns -ENODEV: vec_dispatch.c ends the task), so the step and errno are the evidence. */
static void
exec_fail_log(const struct lkl_endpoint *ep, const char *step, int err)
{
    char line[120];
    unsigned n = 0, i, k;
    const char *pre = "core: exec failed ";
    struct { const char *name; unsigned long v; int neg; } f[3];

    f[0].name = " tgid="; f[0].v = (unsigned long)ep->kt.linux_tgid; f[0].neg = 0;
    f[1].name = " tid="; f[1].v = (unsigned long)ep->kt.linux_tid; f[1].neg = 0;
    f[2].name = " err="; f[2].v = err < 0 ? (unsigned long)(-(long)err) : (unsigned long)err; f[2].neg = err < 0;
    for (i = 0; pre[i]; i++)
        line[n++] = pre[i];
    for (i = 0; step[i] && n < 60; i++)
        line[n++] = step[i];
    for (k = 0; k < 3; k++) {
        char d[20];
        unsigned m = 0;
        unsigned long x = f[k].v;

        for (i = 0; f[k].name[i]; i++)
            line[n++] = f[k].name[i];
        if (f[k].neg)
            line[n++] = '-';
        do {
            d[m++] = (char)('0' + x % 10);
            x /= 10;
        } while (x != 0 && m < sizeof(d));
        while (m != 0)
            line[n++] = d[--m];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

int
proc_exec_inplace(void *td, struct lkl_endpoint *ep, struct lkl_vec_regs *regs)
{
    struct lkl_et_lifecycle lc;
    struct lkl_eproc *pr = ep->pr;
    struct lkl_vmproj *vp = NULL, *oldvp;
    void *proc = TD_PROC(td);
    char c16[16];
    unsigned i;
    int r, err;

    r = lkl_ext_user_take_lifecycle(ep->handle, &lc);
    if (r < 0 || lc.action != LKL_EXT_USER_EXEC_IMAGE_READY) {
        PST(exec_failed);
        exec_fail_log(ep, r < 0 ? "take_lifecycle" : "lifecycle_action", r < 0 ? r : (int)lc.action);
        /* The Linux image has been replaced and the native side cannot follow: the same outcome as the failures below (the new mm has no native
         * projection, resuming would fault for ever). */
        (void)lkl_external_task_exit_group(ep->handle, 9);
        regs->rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        return LKL_VEC_RESUME;
    }
    err = retire_siblings(proc);
    if (err != 0)
        exec_fail_log(ep, "retire_siblings", err);
    if (err == 0) {
        err = proc_new_vmspace(pr, proc, &vp);
        if (err != 0)
            exec_fail_log(ep, "new_vmspace", err);
    }
    if (err == 0) {
        err = lkl_ext_user_attach_vmspace(ep->handle, vp);  /* releases the old attachment of this task first */
        if (err < 0)
            err = -err;
        if (err != 0)
            exec_fail_log(ep, "attach_vmspace", err);
    }
    if (err != 0) {
        /* The Linux image is already replaced; the native side cannot follow.  The process must die: SIGKILL it in
         * Linux, the next user entry faults into the placeholder and the EXIT action runs. */
        PST(exec_failed);
        if (vp != NULL)
            (void)lkl_mm_vmproj_destroy(vp);
        (void)lkl_external_task_exit_group(ep->handle, 9);
        /* Retire the exec lifecycle (taken above, never started): left pending it is re-reported as EXEC_IMAGE_READY by every later syscall/fault return of the dying
         * task, each time failing take_lifecycle with EAGAIN ("core: exec failed take_lifecycle err=-11" repeats). */
        (void)lkl_ext_user_lifecycle_started(ep->handle, LKL_EXT_USER_EXEC_IMAGE_READY);
        regs->rax = (u64)(-(long long)LKL_ENOMEM);
        return LKL_VEC_RESUME;
    }
    proc_note_attached(pr, vp);
    proc_lock();                         /* SNAPSHOT reads pr->vp under this lock */
    pr->exec_gen++;
    oldvp = pr->vp;
    pr->vp = vp;
    pr->vp_old = oldvp;
    proc_unlock();
    proc_vp_retire_old(&pr->vp_old);                        /* detach from the Linux mm, then free; the reaper retries if busy */
    if (lkl_external_task_get_comm(ep->handle, c16) == 0) {
        u8 *comm = (u8 *)proc + VK->proc_p_comm;

        proc_plock(proc);
        for (i = 0; i < 15 && c16[i] != '\0'; i++)
            comm[i] = (u8)c16[i];
        comm[i] = 0;
        for (i = 0; i < 15 && comm[i] != 0; i++)
            pr->comm[i] = (char)comm[i];
        pr->comm[i] = '\0';
        proc_punlock(proc);
    }
    (void)lkl_external_task_exec_detach(ep->handle);        /* a vfork child releases its parent; EINVAL otherwise */
    (void)lkl_ext_user_lifecycle_started(ep->handle, LKL_EXT_USER_EXEC_IMAGE_READY);
    PST(execs);
    if (vec_trace_on()) {                                   /* the executable of the new image, read on the Linux side (mm->exe_file) */
        char exe[256];
        int n = lkl_external_task_get_exe_path(ep->handle, exe, sizeof(exe));

        if (n <= 0) {                                       /* no exe_file: fall back to the comm so the process is still identified */
            for (n = 0; pr->comm[n] != '\0' && n < 15; n++)
                exe[n] = pr->comm[n];
        }
        vec_trace_exec(ep->kt.linux_tgid, ep->kt.linux_tid, exe, (lkl_u32)n);
    }
    r = lkl_ext_user_ia32_task(ep->handle);
    if (r < 0) {
        (void)lkl_external_task_exit_group(ep->handle, 9);
        return LKL_VEC_RESUME;
    }
    ep->kt.ia32_process = (u32)r;
    *regs = lc.regs;                                        /* start rip/rsp/...: the dispatcher writes them back */
    return LKL_VEC_RESUME;
}
