/*
 * proc_exit.c - the vec lifecycle hook (dispatch of EXIT / NEW_THREAD / FORK_CHILD / EXEC_IMAGE_READY, plan 3.5) and
 * the EXIT action.
 *
 * Runs on the endpoint's own BSD thread, outside the LKL entry frame and on its kernel stack, with no BSD lock held.
 * Linux has already finished do_exit for this task; wait state and zombies stay in Linux until a Linux parent reaps
 * it (lkl_proc_wait for the launcher's children, the notifier / lkl-handle kthread for the rest).  The FreeBSD side
 * only has to disappear: the thread leaves through kern_thr_exit; the LAST thread of the process runs exit1 and the
 * zombie is collected by the lkl-reap kthread.
 */
#include "proc_internal.h"
#include "lkl_ft.h"

static void
endpoint_exit(void *td, struct lkl_endpoint *ep)
{
    struct lkl_et_lifecycle lc;
    struct lkl_eproc *pr = ep->pr;
    struct lkl_proc_pid1_exit pe;
    int code = 0, pid1 = 0;
    void *handle = ep->handle;

    pe.orderly = 0;
    pe.exit_code = 0;
    pe.exit_signal = 0;
    pe.core_dump = 0;
    /* Acknowledge the EXIT lifecycle record (take + started), as the supervisor did. */
    if (lkl_ext_user_take_lifecycle(handle, &lc) == 0) {
        code = lc.exit_code & 0xff;
        pe.exit_code = lc.exit_code;
        pe.exit_signal = lc.exit_signal;
        pe.core_dump = (lc.flags & 1) != 0;
        pe.orderly = lc.exit_signal == 0 && lc.pid == 1;
        if (vec_trace_on() && (lc.exit_signal == 4 || lc.exit_signal == 5 || lc.exit_signal == 7 || lc.exit_signal == 8 ||
                               lc.exit_signal == 11))       /* ILL/TRAP/BUS/FPE/SEGV right after a native fault: the fault that killed it */
            vec_trace_fault(&ep->kt, lc.exit_signal);
        if (vec_trace_on())                                 /* the Linux wait status of this task's exit (a thread's when !last) */
            vec_trace_exit(&ep->kt, lc.exit_signal != 0 ? (lkl_s64)(lc.exit_signal | ((lc.flags & 1) ? 0x80 : 0))
                                                        : (lkl_s64)((lc.exit_code & 0xff) << 8),
                           ep->is_thread ? LKL_TRACE_FLAG_THREAD : 0);
        (void)lkl_ext_user_lifecycle_started(handle, LKL_EXT_USER_EXIT);
    }
    (void)lkl_external_task_set_signal_notifier(handle, NULL, NULL);
    /* The task is EXITED in Linux but still bound to this thread: unbind explicitly (BlobBuild: unbind accepts EXITED). */
    (void)lkl_external_task_unbind(handle);
    proc_unbind_event();
    pid1 = handle == proc_g.init_handle;
    if (pid1) {
        proc_lock();
        proc_g.init_exited = 1;
        proc_unlock();
    }
    if (ep->is_thread)
        PST(thread_exits);
    else
        PST(exits);

    proc_lock();
    __atomic_store_n(&ep->state, EP_EXITED, __ATOMIC_RELEASE);
    pr->nthreads--;
    proc_unlock();
    proc_ep_unlink(ep);                                     /* reported EXIT: not abandoned */
    proc_bump_exit_gen();                                   /* WAIT: the zombie is visible to Linux wait4 now */

    if (pid1) {
        PST(pid1_exits);
        if (proc_g.on_pid1_exit != NULL)
            proc_g.on_pid1_exit(&pe);                       /* the core: HALTING (orderly) or DEAD (crash) */
    }

    /* The LKL stack is no longer in use (we are back on the kernel stack). */
    proc_ep_release_resources(ep);
#ifndef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    ep->kt.handle = NULL;
    lkl_host_thread_forget();
#ifdef LKL_SMP
    /* After the last Linux/TLS action; all remaining calls are native. */
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    proc_ep_put(ep);                                        /* the running-thread reference (creator's is gone) */
    /* kern_thr_exit returns only for the LAST thread (0): it ends the process; the vmproj is destroyed by the reaper once
     * Linux has released its projection.  Every other thread leaves here and never returns. */
    (void)VI->kern_thr_exit(td);
    proc_vp_drop(pr);                                       /* detach from the Linux mm (CLONE_VM siblings keep it alive) */
    VI->exit1(td, code, 0);
}

int
proc_lifecycle(void *td, struct lkl_ktask *kt, long action, struct lkl_vec_regs *regs)
{
    struct lkl_endpoint *ep = proc_ep_of_kt(kt);

    switch (action) {
    case LKL_EXT_USER_EXIT:
        endpoint_exit(td, ep);
        return LKL_VEC_NORETURN;
    case LKL_EXT_USER_NEW_THREAD:
        {
            lkl_u64 ft0 = lkl_ft_tsc();

            (void)proc_new_thread(td, ep, regs);            /* rax = tid or -errno (set by the lifecycle for success) */
            LKL_FT_END("proc.thread", ft0);                 /* function timers: a Linux clone(CLONE_THREAD) given its native thread */
        }
        return LKL_VEC_RESUME;
    case LKL_EXT_USER_FORK_CHILD: {
        lkl_u64 ft0 = lkl_ft_tsc();
        int r = proc_fork_child(td, ep, regs);

        LKL_FT_END("proc.fork", ft0);                       /* a Linux fork/vfork child given its endpoint process (vfork: until the parent is parked) */
        return r;
    }
    case LKL_EXT_USER_EXEC_IMAGE_READY: {
        lkl_u64 ft0 = lkl_ft_tsc();
        int r = proc_exec_inplace(td, ep, regs);

        LKL_FT_END("proc.exec", ft0);                       /* a Linux execve followed by the new native vmspace + projection */
        return r;
    }
    default:
        PST(lifecycle_unsupported);
        regs->rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        return LKL_VEC_RESUME;
    }
}
