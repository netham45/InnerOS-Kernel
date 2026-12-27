/*
 * proc_thread.c - NEW_THREAD (plan 3.5): a BSD thread added to the endpoint process of the thread group, following
 * kern_thr.c thread_create (14.4) / linux_fork.c linux_clone_thread (11.4): kern_thr_alloc, startzero/startcopy,
 * thread_cow_get, cpu_copy_thread, thread_link, sched_fork_thread, tidhash_add, TD_SET_CAN_RUN + sched_add.  The new
 * thread starts in lkl_thread_start, which binds the Linux task before the first user entry.
 */
#include "proc_internal.h"

static void
range_zero(void *td, u32 from, u32 to)
{
    u8 *p = (u8 *)td + from;
    u32 i;

    for (i = 0; i < to - from; i++)
        p[i] = 0;
}

static void
range_copy(void *dst, const void *src, u32 from, u32 to)
{
    u8 *d = (u8 *)dst + from;
    const u8 *s = (const u8 *)src + from;
    u32 i;

    for (i = 0; i < to - from; i++)
        d[i] = s[i];
}

/* Create and start the BSD thread for `ep` (ep->pr is the existing process).  Returns 0 or a FreeBSD errno; nothing
 * is left behind on failure. */
static int
bsd_thread_create(void *td, struct lkl_endpoint *ep)
{
    const struct lkl_kabi *k = VK;
    void *p = TD_PROC(td);
    void *newtd = NULL;
    void *pinned;
    unsigned long long born = 0;
    int err;
    u32 i;

    if (k->thread_td_startzero == LKL_KABI_ABSENT || k->thread_td_endzero < k->thread_td_startzero ||
        k->thread_td_endcopy < k->thread_td_startcopy)
        return LKL_EINVAL;
    if (PROC_INJECT(PI_THREAD_ALLOC)) {
        proc_step_note(PS_THR_ALLOC, LKL_ENOMEM);
        return LKL_ENOMEM;
    }
    err = VI->kern_thr_alloc(p, 0, &newtd);
    if (err != 0) {
        proc_step_note(PS_THR_ALLOC, err);
        return err;
    }
    range_zero(newtd, k->thread_td_startzero, k->thread_td_endzero);
    range_copy(newtd, td, k->thread_td_startcopy, k->thread_td_endcopy);
    if (lkl_host_born_hook != NULL)
        born = lkl_host_born_hook(LKL_BORN_THREAD, td, newtd, 0);       /* the new thread's priority tuple as the copy left it */
    FLDPTR(newtd, k->thread_td_proc) = p;
    if (k->thread_td_rb_list != LKL_KABI_ABSENT)
        FLD64(newtd, k->thread_td_rb_list) = 0;
    if (k->thread_td_rbp_list != LKL_KABI_ABSENT)
        FLD64(newtd, k->thread_td_rbp_list) = 0;
    if (k->thread_td_rb_inact != LKL_KABI_ABSENT)
        FLD64(newtd, k->thread_td_rb_inact) = 0;
    VI->thread_cow_get(newtd, td);
    VI->cpu_copy_thread(newtd, td);
    __atomic_fetch_and(&FLD32(TD_PCB(newtd), k->k_PCB_DBREGS_WORD), ~k->k_PCB_DBREGS, __ATOMIC_RELAXED);    /* the pcb is a copy, and debug registers belong to one thread */
    /* First run: lkl_thread_start(ep, frame), then userret (same trampoline contract as a fork child). */
    VI->cpu_fork_kthread_handler(newtd, (void (*)(void *))(void *)lkl_thread_start, ep);
    lkl_vec_ktask_set_native(&ep->kt, newtd, p);
    FLDPTR(newtd, k->thread_td_emuldata) = &ep->kt;
    ep->bsd_tid = ep->kt.native.tid;

    proc_lock();
    ep->pr->nthreads++;

    proc_plock(p);
    FLD32(p, k->proc_p_flag) |= k->k_P_HADTHREADS;
    VI->thread_link(newtd, p);
    {
        const u8 *comm = (const u8 *)p + k->proc_p_comm;
        u8 *name = (u8 *)newtd + k->thread_td_name;

        for (i = 0; i < 19 && comm[i] != 0; i++)
            name[i] = comm[i];
        name[i] = 0;
    }
    VI->thread_lock_flags_(td, 0, "lkl", 0);
    VI->sched_fork_thread(td, newtd);                       /* let the scheduler know about it */
    VI->mtx_unlock_spin_flags_(proc_td_lockword(td), 0, "lkl", 0);
    proc_punlock(p);
    VI->tidhash_add(newtd);
    /* The native thread is now findable. Do not use the cached address
     * after dropping PROC_LOCK until tdfind has pinned the same identity.
     * g.lock excludes HALT's traversal across link, hash and enqueue. */
    pinned = vec_native_lock(&ep->kt.native);
    if (pinned != p) {
        if (pinned != NULL)
            proc_punlock(pinned);
        ep->pr->nthreads--;
        proc_unlock();
        return proc_start_failed(PS_START_DEAD, LKL_ENXIO);
    }
    ep->td = newtd;
    VI->thread_lock_flags_(newtd, 0, "lkl", 0);
    if (FLD32(newtd, k->thread_td_state) == 0) {
        if (lkl_host_born_hook != NULL)
            (void)lkl_host_born_hook(LKL_BORN_THREAD, td, newtd, born);
        if (lkl_host_cpu_hook != NULL)
            (void)lkl_host_cpu_hook(LKL_CPU_ROLE_THREAD, newtd, NULL);
        FLD32(newtd, k->thread_td_state) = k->k_TDS_CAN_RUN;
        VI->sched_add(newtd, P_SRQ_BORING | (int)k->k_SRQ_HOLDTD);
    }
    VI->mtx_unlock_spin_flags_(proc_td_lockword(newtd), 0, "lkl", 0);
    proc_punlock(p);
    proc_unlock();
    return 0;
}

/* The NEW_THREAD start sequence runs inside a host entry frame, exactly like lkl_endpoint_start (proc_start.c): it calls into Linux (bind,
 * attach, xstate, notifier) through host waits that DEAD/HALT unwind, and a thread with no entry frame has nowhere to unwind to - host_dead_unwind
 * PARKS it for good in a non-interruptible sleep.  A parked sibling can never be stopped by exit1's thread_single, so the process is never reaped
 * and lkl_proc_fini stays EBUSY (K7 candidate run 1, k5-network-package-production-11: udisksd, HALT while a service thread was starting). */
struct thr_run {
    struct lkl_endpoint *ep;
    void *td;
    int bound, err;
};

#if LKL_CORE_TEST
/* Test blobs only (LKL_CORE_TEST=1; never in a production blob): a NEW_THREAD child of a process whose comm starts with "slowthrd" blocks its
 * start in a host semaphore wait that nothing posts, so only HALT/DEAD can end it.  That is a DEAD-aware host wait in the middle of the start
 * sequence - exactly where the K7 candidate's thread was when HALT arrived (it waited for the CPU lease behind busy services): inside the entry
 * frame DEAD unwinds it and the start fails; with no frame (the bug, fixtures/slowthrd.c) host_dead_unwind parks the thread for good. */
static void
slow_start_wait(const struct lkl_endpoint *ep)
{
    struct lkl_sem *s;

    if (!(ep->is_thread && ep->comm[0] == 's' && ep->comm[1] == 'l' && ep->comm[2] == 'o' && ep->comm[3] == 'w' && ep->comm[4] == 't' &&
          ep->comm[5] == 'h' && ep->comm[6] == 'r' && ep->comm[7] == 'd'))
        return;
    s = PHOST->sem_alloc(0);
    if (s != NULL) {
        PHOST->sem_down(s);
        PHOST->sem_free(s);
    }
}
#endif

static void
thread_body(void *arg)
{
    struct thr_run *r = arg;
    void *proc = TD_PROC(r->td);
    unsigned i;

#if LKL_CORE_TEST
    slow_start_wait(r->ep);
#endif
    if (PROC_INJECT(PI_THREAD_START)) {
        proc_step_note(PS_INJECT, LKL_ENOMEM);
        r->err = LKL_ENOMEM;
        return;
    }
    proc_plock(proc);
    for (i = 0; i < 16; i += 4)
        FLD32(r->td, VK->thread_td_sigmask + i) = 0;
    proc_punlock(proc);
    r->err = proc_frame_init(r->ep, r->td);    /* before the commit: see ep_start */
    if (r->err != 0) {
        proc_step_note(PS_FRAME, r->err);
        return;
    }
    r->err = proc_publish(r->ep, r->ep->pr->vp, &r->bound);
}

void
lkl_thread_start(void *arg, void *frame)
{
    struct lkl_endpoint *ep = arg;
    void *td = vec_curthread();
    struct lkl_host_entry fe;
    struct thr_run run;
    int bound, err;

    (void)frame;
    run.ep = ep; run.td = td; run.bound = 0; run.err = 0;
#ifdef LKL_SMP
    if (lkl_host_endpoint_current(&ep->kt.current) != 0)
        run.err = LKL_ENOMEM;
    else
#endif
    if (lkl_host_entry_run(&fe, thread_body, &run) != LKL_HOST_ENTRY_NORMAL) {
        run.err = LKL_ENXIO;                                /* DEAD: fail the start without touching Linux again */
        proc_step_note(PS_START_DEAD, LKL_ENXIO);
        run.bound = 0;
    }
    lkl_vec_pri_end(&ep->kt);                               /* the bind wait inside the body may have lent the thread a priority (LKL_PRI_CEILING): never return to user mode lent */
    bound = run.bound;
    err = run.err;
    if (err == 0) {
        __atomic_store_n(&ep->state, EP_RUNNING, __ATOMIC_RELEASE);
        PST(endpoints_started);
        ep->error = 0;
        PHOST->sem_up(ep->done);
        return;
    }
    if (bound)
        (void)lkl_external_task_unbind(ep->handle);
#ifndef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    proc_ep_unlink(ep);
    ep->error = err;
    __atomic_store_n(&ep->state, EP_FAILED, __ATOMIC_RELEASE);
    PST(endpoints_failed);
    proc_lock();
    ep->pr->nthreads--;
    proc_unlock();
    lkl_host_thread_forget();
#ifdef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    PHOST->sem_up(ep->done);
    proc_ep_put(ep);                                        /* the thread reference */
    (void)VI->kern_thr_exit(td);                            /* not the last thread: does not return */
}

/* Called from the lifecycle hook on the PARENT thread. */
int
proc_new_thread(void *td, struct lkl_endpoint *parent, struct lkl_vec_regs *regs)
{
    struct lkl_et_lifecycle lc;
    struct lkl_endpoint *ep;
    const u8 *comm = (const u8 *)TD_PROC(td) + VK->proc_p_comm;
    char name[20];
    int r, err, registered = 0;
    unsigned i;

    proc_step_asked(1);
    r = lkl_ext_user_take_lifecycle(parent->handle, &lc);
    if (r < 0 || lc.action != LKL_EXT_USER_NEW_THREAD || lc.child == NULL) {
        PST(thread_failed);
        regs->rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        return LKL_EINVAL;
    }
    for (i = 0; i < 19 && comm[i] != 0; i++)
        name[i] = (char)comm[i];
    name[i] = '\0';
    ep = proc_ep_new(lc.child, parent->handle, LKL_EXT_USER_NEW_THREAD, &lc.regs, name, 1);
    if (ep == NULL) {
        err = LKL_ENOMEM;
    } else {
        ep->pr = parent->pr;
        proc_ep_link(ep->pr, ep);
        /* Register the Linux handle BEFORE the thread can run.  A thread that exits at once (pthread_create of an empty function) is
         * AUTOREAPED inside its own do_exit: release_task -> reap_notify -> lkl_proc_note_reaped looks the handle up here.  Registered after
         * the start (as it used to be) that lookup found nothing, nothing was queued and the handle, its task_struct references and a
         * thread-cap reservation leaked for good (the TASK_DEAD zombies of the ep_storm thread-burst case; sshd logins slowed down behind them). */
        registered = proc_handle_add(ep->linux_pid, lc.child) == 0;
        err = bsd_thread_create(td, ep);
        if (err == 0) {
            proc_ep_wait_done(ep);                          /* the new thread bound the task and published it */
            err = ep->error;
        }
    }
    if (err != 0) {
        PST(thread_failed);
        if (registered)
            proc_handle_forget(lc.child);                   /* before the rollback frees the handle */
        (void)lkl_ext_user_lifecycle_abort(parent->handle);   /* rolls the prepared child back, clears the parent's record */
        regs->rax = (u64)(-(long long)LKL_ENOMEM);
        if (ep != NULL) {
            proc_ep_unlink(ep);
            if (ep->td == NULL)
                proc_ep_put(ep);                            /* never started: the thread reference too */
            proc_ep_put(ep);
        }
        return err;
    }
    PST(threads_created);
    proc_ep_put(ep);                                        /* creator */
    return 0;
}
