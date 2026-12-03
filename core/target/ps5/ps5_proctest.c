/*
 * ps5_proctest.c - see ps5_proctest.h.  Position independent, no libc.
 */
#include "ps5_proctest.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_host.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define PT_RFPROC ps5_fw(PS5_FW_PS5_CONST_RFPROC)
#define PT_RFCFDG ps5_fw(PS5_FW_PS5_CONST_RFCFDG)
#define PT_RFSTOPPED ps5_fw(PS5_FW_PS5_CONST_RFSTOPPED)
#define PT_P_PID ps5_fw(PS5_FW_PS5_CONST_P_PID)
#define PT_WEXITED ps5_fw(PS5_FW_PS5_CONST_WEXITED)
#define PT_WNOHANG ps5_fw(PS5_FW_PS5_CONST_WNOHANG)
#define PT_SRQ_BORING 0

static int no_reap;
static void *caller_td;                  /* the stage's thread: a plain-payload process (the loader) today, the foreground app later */

static struct {
    lkl_u32 done;                  /* runner finished */
    lkl_u32 child_ran;             /* the child's start function ran */
    lkl_u32 result;
    int pid, status;
} pt;

static inline lkl_u8 *fld(void *base, lkl_u64 off)
{
    return (lkl_u8 *)base + off;
}

static void *lki_kproc(void)
{
    return lkl_host_kproc();
}

static void *curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
}

static void child_start(void *arg)
{
    (void)arg;
    __atomic_store_n(&pt.child_ran, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&pt.child_ran);
    lki->exit1(curthread(), 0, 0);               /* never returns: the process becomes a zombie of the kproc */
}

/* Sony 10.60 proc layout, read from exit1/kern_wait6 (raw 0xbd7e10 / 0xbd90b0): p_pptr +0xe0, p_reaper +0x100, p_state +0xb8 (2 = zombie), p_children.first +0xf8, p_sibling +0xe8;
 * the parent's sigacts flags (kabi sigacts_ps_flag): exit1 reparents the child to the reaper when `ps_flag & (PS_NOCLDWAIT 1 | PS_CLDSIGIGN 4)`. */
static void diag(void *kproc, void *p2, const char *tag)
{
    void *ps = *(void **)fld(kproc, kab->proc_p_sigacts);
    void *pp = *(void **)fld(p2, ps5_fw(PS5_FW_INLINE_STRUCT_PROC_P_PPTR)), *rp = *(void **)fld(p2, ps5_fw(PS5_FW_PS5_OFF_PROC_P_REAPER));

    lkl_printf("ps5: proctest %s: kproc pid=%d ps_flag=%#x | child state=%u pptr=%p (pid %d) reaper=%p (pid %d) flag=%#x\n", tag, (int)*(lkl_s32 *)fld(kproc, kab->proc_p_pid),
               *(lkl_u32 *)fld(ps, kab->sigacts_ps_flag), *(lkl_u32 *)fld(p2, ps5_fw(PS5_FW_PS5_OFF_PROC_STATE)), pp, pp ? (int)*(lkl_s32 *)fld(pp, kab->proc_p_pid) : -1, rp, rp ? (int)*(lkl_s32 *)fld(rp, kab->proc_p_pid) : -1,
               *(lkl_u32 *)fld(p2, kab->proc_p_flag));
}

/* Where do the kproc's credentials/container come from?  The user rule (2026-11-20): the core's processes live in the SYSTEM area, never in the foreground app's container.  kproc_create's parent
 * decides (FreeBSD forks the kproc from thread0 = proc0; the console showed children reparented to proc0).  Print the parent chain and the credential pointers to settle it:
 * ucred of the caller's process, of the kproc and of the kproc's parent (pid 0 = proc0). */
static void diag_creds(void *kproc)
{
    void *cproc = caller_td ? *(void **)fld(caller_td, kab->thread_td_proc) : NULL;
    void *pp = *(void **)fld(kproc, ps5_fw(PS5_FW_INLINE_STRUCT_PROC_P_PPTR));

    lkl_printf("ps5: proctest creds: caller pid=%d ucred=%p | kproc pid=%d ucred=%p pptr=%p (pid %d, ucred %p)\n", cproc ? (int)*(lkl_s32 *)fld(cproc, kab->proc_p_pid) : -1,
               cproc ? *(void **)fld(cproc, kab->proc_p_ucred) : NULL, (int)*(lkl_s32 *)fld(kproc, kab->proc_p_pid), *(void **)fld(kproc, kab->proc_p_ucred), pp,
               pp ? (int)*(lkl_s32 *)fld(pp, kab->proc_p_pid) : -1, pp ? *(void **)fld(pp, kab->proc_p_ucred) : NULL);
}

static lkl_u32 fail(lkl_u32 code, lkl_u32 step, lkl_u32 detail)
{
    return code | (step << 8) | (detail << 16);
}

static lkl_u32 runner_body(void *td)
{
    void *p2 = NULL, *td2;
    lkl_u64 frbuf[16];
    unsigned i;
    int err, rc = 1;
    lkl_u32 waited;

    if (lkl_host_kproc() == NULL || *(void **)fld(td, kab->thread_td_proc) != lkl_host_kproc())
        return fail(PS5_PROCTEST_NOHOST, 1, 0);
    if (kab->sizeof_fork_req == 0 || kab->sizeof_fork_req > sizeof(frbuf))
        return fail(PS5_PROCTEST_FORK, 1, 22);
    for (i = 0; i < sizeof(frbuf) / sizeof(frbuf[0]); i++)
        frbuf[i] = 0;
    *(lkl_u32 *)fld(frbuf, kab->fork_req_fr_flags) = PT_RFPROC | PT_RFCFDG | PT_RFSTOPPED;
    *(lkl_u32 *)fld(frbuf, kab->fork_req_fr_pages) = 0;
    *(void **)fld(frbuf, kab->fork_req_fr_procp) = &p2;
    diag_creds(lkl_host_kproc());
    if (!no_reap) {   /* lkl_proc_init (which clears these in a real BOOT with an init path) did not run: the kproc's sigacts still carry PS_NOCLDWAIT, and 10.60's exit1 would reparent the child to proc0 (console
         * 2026-11-20: ECHILD, an unreaped zombie under proc0).  Clear it as do_fork does. */
        void *ps = *(void **)fld(lki_kproc(), kab->proc_p_sigacts);
        void *lw = (lkl_u8 *)ps + kab->sigacts_ps_mtx + kab->mtx_mtx_lock;
        lkl_u32 f;

        lki->mtx_lock_flags_(lw, 0, "lkl", 0);
        f = *(lkl_u32 *)fld(ps, kab->sigacts_ps_flag);
        *(lkl_u32 *)fld(ps, kab->sigacts_ps_flag) = f & ~(kab->k_PS_NOCLDWAIT | ps5_fw(PS5_FW_PS5_CONST_PS_CLDSIGIGN));
        lki->mtx_unlock_flags_(lw, 0, "lkl", 0);
        lkl_printf("ps5: proctest kproc sigacts flag %#x -> cleared\n", f);
    }
    err = lki->fork1(td, frbuf);
    lkl_printf("ps5: proctest fork1 rc=%d child proc=%p\n", err, p2);
    if (err != 0 || p2 == NULL)
        return fail(PS5_PROCTEST_FORK, 2, (lkl_u32)(err ? err : 22));
    td2 = *(void **)fld(p2, kab->proc_p_threads);
    lkl_printf("ps5: proctest child pid=%d thread=%p state=%u\n", (int)*(lkl_s32 *)fld(p2, kab->proc_p_pid), td2, *(lkl_u32 *)fld(td2, kab->thread_td_state));
    pt.pid = (int)*(lkl_s32 *)fld(p2, kab->proc_p_pid);
    {
        void *cred = *(void **)fld(td, kab->thread_td_ucred);

        err = lki->endpoint_cred_set(p2, td2, cred);
        lkl_printf("ps5: proctest endpoint_cred_set rc=%d\n", err);
        if (err != 0)
            return fail(PS5_PROCTEST_FORK, 3, (lkl_u32)err);
    }
    lki->cpu_fork_kthread_handler(td2, (void (*)(void *))(void *)child_start, NULL);
    lki->thread_lock_flags_(td2, 0, "lkl", 0);
    if (*(lkl_u32 *)fld(td2, kab->thread_td_state) == 0) {
        *(lkl_u32 *)fld(td2, kab->thread_td_state) = kab->k_TDS_CAN_RUN;
        lki->sched_add(td2, PT_SRQ_BORING | (int)kab->k_SRQ_HOLDTD);
    }
    lki->mtx_unlock_spin_flags_((lkl_u8 *)*(void **)fld(td2, kab->thread_td_lock) + kab->mtx_mtx_lock, 0, "lkl", 0);
    lkl_printf("ps5: proctest child made runnable\n");
    for (waited = 0; waited < 3000 && !__atomic_load_n(&pt.child_ran, __ATOMIC_SEQ_CST); waited += 10)
        (void)lkl_host_wait_ms(&pt.child_ran, 0, 10);
    if (!__atomic_load_n(&pt.child_ran, __ATOMIC_SEQ_CST))
        return fail(PS5_PROCTEST_CHILD, 1, 0);
    lkl_printf("ps5: proctest child ran\n");
    diag(lkl_host_kproc(), p2, "after run");
    for (waited = 0; waited < 3000; waited += 20) {
        int status = 0;

        rc = lki->kern_wait6(td, PT_P_PID, pt.pid, &status, PT_WEXITED | PT_WNOHANG, NULL, NULL);
        if (rc == 0 && *(long *)fld(td, kab->thread_td_retval) == pt.pid) {
            pt.status = status;
            lkl_printf("ps5: proctest reaped pid %d status %#x after %u ms\n", pt.pid, (unsigned)status, waited);
            return PS5_PROCTEST_OK;
        }
        if (rc == (int)ps5_fw(PS5_FW_PS5_CONST_ECHILD) && no_reap) {
            lkl_printf("ps5: proctest child was reparented (ECHILD): accepted (noreap)\n");
            return PS5_PROCTEST_OK;
        }
        if (rc != 0) {
            diag(lkl_host_kproc(), p2, "reap failed");
            return fail(PS5_PROCTEST_REAP, 1, (lkl_u32)rc);
        }
        (void)lkl_host_wait_ms(&pt.done, 0, 20);             /* nobody wakes it: a 20 ms bounded pause */
    }
    return fail(PS5_PROCTEST_CHILD, 2, 0);                  /* ran but did not become a zombie in time */
}

static void runner(void *arg)
{
    pt.result = runner_body(curthread());
    (void)arg;
    __atomic_store_n(&pt.done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&pt.done);
}

ps5_u32 ps5_proctest(void *td, int noreap)
{
    lkl_thread_t t;
    lkl_u32 waited;

    caller_td = td;
    no_reap = noreap;
    pt.done = pt.child_ran = pt.result = 0;
    pt.pid = pt.status = 0;
    if (!lkl_ld32(&lkl_keep.host_up) || lkl_core_host_ops.thread_create == NULL)
        return fail(PS5_PROCTEST_NOHOST, 0, 0);
    t = lkl_core_host_ops.thread_create(runner, NULL);
    if (!t)
        return fail(PS5_PROCTEST_THREAD, 1, 12);
    for (waited = 0; waited < 8000 && !__atomic_load_n(&pt.done, __ATOMIC_SEQ_CST); waited += 50)
        (void)lkl_host_wait_ms(&pt.done, 0, 50);
    if (!__atomic_load_n(&pt.done, __ATOMIC_SEQ_CST))
        return fail(PS5_PROCTEST_THREAD, 2, 0);              /* the core thread is still inside a kernel call: HALT will refuse (EBUSY), FINI may be retried */
    (void)lkl_core_host_ops.thread_join(t);
    return pt.result;
}
