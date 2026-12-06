/*
 * ps5_exit.c - see ps5_exit.h.  Position independent, no libc.
 */
#include "ps5_exit.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_kabi.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "ps5_ram.h"
#include "ps5_pri.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern struct lkl_kabi lkl_core_kabi;
extern int ps5_halt_bounded(void *td, unsigned timeout_ms);          /* ps5_stage.c, shared with FINI */
extern int ps5_exit_halt_needed(void);                                 /* ps5_stage.c: like ps5_halt_needed(), but a core that never booted stays as it is */
extern volatile void *ps5_teardown_td;                                /* ps5_adapt.c: this thread's bounded sleeps are not interruptible */

#define PS5_EXIT_RETRY_LOG 10u                  /* ring line on the first failed HALT and then every 10th retry (each retry is one bounded HALT: ~PS5_EXIT_HALT_MS) */
static const char event_name[] = "process_exit";
static const char event_meta[] = "lkl core";

static struct {
    void *list_tag;                     /* eventhandler entry */
    void *controller;                   /* struct proc * of the bound process; NULL once the handler has fired */
    unsigned bound;
    unsigned armed;
    unsigned trace_seq;
    unsigned trace_error;
    unsigned inside;                    /* threads currently inside the handler body */
    unsigned ran;
    int last_errno;
} ex;

#ifndef PS5_HOST_TEST
typedef void *(*reg_fn)(void *list, const char *name, void *fn, const char *meta, void *arg, int prio);
typedef void *(*find_fn)(const char *name);
typedef void (*dereg_fn)(void *list, void *tag);

static ps5_u64 text_base;

static void *k_reg(const char *name, void (*fn)(void *, void *), const char *meta, void *arg, int prio)
{
    return ((reg_fn)(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_EVENTHANDLER_REGISTER)))((void *)0, name, (void *)fn, meta, arg, prio);
}
static void *k_find(const char *name)
{
    return ((find_fn)(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_EVENTHANDLER_FIND_LIST)))(name);
}
static void k_dereg(void *list, void *tag)
{
    ((dereg_fn)(unsigned long)(text_base + ps5_fw(PS5_FW_PS5_FUNC_EVENTHANDLER_DEREGISTER)))(list, tag);
}
static unsigned k_runcount(void *list)
{
    return *(volatile unsigned *)((char *)list + ps5_fw(PS5_FW_PS5_OFF_EH_RUNCOUNT_OFF));
}
static void k_unlock(void *list)
{
    lkl_core_imports.mtx_unlock_flags_((char *)list + ps5_fw(PS5_FW_PS5_OFF_EH_LOCK_OFF), 0, "lkl", 0);
}
static void k_pause(void)
{
    (void)lkl_core_imports.pause_sbt("lklexit", 4294967ll /* 1 ms */, 0, 0);
}
static const struct ps5_exit_env kernel_env = { k_reg, k_find, k_dereg, k_runcount, k_unlock, k_pause };
static const struct ps5_exit_env *env = &kernel_env;
#else
static const struct ps5_exit_env *env;
#endif

void ps5_exit_set_env(const struct ps5_exit_env *e)
{
#ifndef PS5_HOST_TEST
    env = e ? e : &kernel_env;
#else
    env = e;
#endif
}

static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    extern void *ps5_host_curthread;
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
#endif
}

/* A separate kernel open for every stage works on both the exiting controller's
 * thread and the device-finalizer's kproc thread (their fd tables differ).
 * Never hold a descriptor across a teardown boundary.  A failed trace is
 * diagnostic only: it must not strand the donor's process_exit handler. */
void ps5_exit_trace_step(unsigned step, int detail)
{
#ifndef PS5_HOST_TEST
    static const char path[] = "/data/inneros/native/log/exit-steps.bin";
    struct {
        unsigned magic, sequence, stage;
        int detail;
        unsigned state, reserved;
        ps5_u64 tsc;
    } record;
    struct { const void *base; unsigned long len; } iov;
    unsigned long long uio[16] = {0};
    const struct lkl_kabi *k = &lkl_core_kabi;
    void *td;
    unsigned seq;
    int fd, e;

    if (!__atomic_load_n(&ex.inside, __ATOMIC_ACQUIRE))
        return;
    seq = __atomic_fetch_add(&ex.trace_seq, 1u, __ATOMIC_RELAXED);
    td = curthread();
    if (td == NULL || k->sizeof_uio == 0 || k->sizeof_uio > sizeof(uio) ||
        k->uio_uio_iov == LKL_KABI_ABSENT || k->uio_uio_iovcnt == LKL_KABI_ABSENT ||
        k->uio_uio_offset == LKL_KABI_ABSENT || k->uio_uio_resid == LKL_KABI_ABSENT ||
        k->uio_uio_segflg == LKL_KABI_ABSENT || k->uio_uio_td == LKL_KABI_ABSENT ||
        lkl_core_imports.kern_openat == NULL || lkl_core_imports.kern_pwritev == NULL ||
        lkl_core_imports.kern_fsync == NULL || lkl_core_imports.kern_close == NULL)
        return;
    e = lkl_core_imports.kern_openat(td, -100, path, (int)k->k_UIO_SYSSPACE,
                                     seq == 0 ? 0x601 : 0x201, 0600); /* O_WRONLY|O_CREAT, first record O_TRUNC */
    if (e != 0)
        goto failed;
    fd = (int)*(const long *)((const char *)td + k->thread_td_retval);
    record.magic = 0x58454b4c;       /* "LKEX" in little endian */
    record.sequence = seq;
    record.stage = step;
    record.detail = detail;
    record.state = lkl_ld32(&lkl_keep.state);
    record.reserved = 0;
    record.tsc = __builtin_ia32_rdtsc();
    iov.base = &record;
    iov.len = sizeof(record);
    *(const void **)((char *)uio + k->uio_uio_iov) = &iov;
    *(int *)((char *)uio + k->uio_uio_iovcnt) = 1;
    *(ps5_u64 *)((char *)uio + k->uio_uio_offset) = (ps5_u64)seq * sizeof(record);
    *(ps5_u64 *)((char *)uio + k->uio_uio_resid) = sizeof(record);
    *(int *)((char *)uio + k->uio_uio_segflg) = (int)k->k_UIO_SYSSPACE;
    *(void **)((char *)uio + k->uio_uio_td) = td;
    e = lkl_core_imports.kern_pwritev(td, fd, uio, (ps5_u64)seq * sizeof(record));
    if (e == 0 && *(ps5_u64 *)((char *)uio + k->uio_uio_resid) != 0)
        e = 5;                      /* EIO: never claim a partial record was flushed */
    if (e == 0)
        e = lkl_core_imports.kern_fsync(td, fd, 0);
    (void)lkl_core_imports.kern_close(td, fd);
failed:
    if (e != 0 && __atomic_exchange_n(&ex.trace_error, 1u, __ATOMIC_RELAXED) == 0)
        lkl_printf("ps5: process_exit: durable trace failed at step %u errno %d\n", step, e);
#else
    (void)step;
    (void)detail;
#endif
}

int ps5_exit_teardown(void *td)
{
    if (!ps5_exit_halt_needed())
        return 0;                                                   /* INIT only or a BOOT that never started: nothing runs, nothing maps guest memory */
    ps5_exit_trace_step(PS5_EX_DEAD, 0);
    lkl_core_set_dead(LKL_HOST_DEAD_CONTROLLER);
    ps5_exit_trace_step(PS5_EX_HALT_BEGIN, 0);
    {
        int e = ps5_halt_bounded(td, PS5_EXIT_HALT_MS);
        ps5_exit_trace_step(PS5_EX_HALT_END, e);
        return e;
    }
}

static int ps5_exit_is_controller(void *proc)
{
    return ex.bound && proc != NULL && proc == __atomic_load_n(&ex.controller, __ATOMIC_ACQUIRE);
}

static void ps5_exit_handler(void *arg, void *proc)
{
    void *td;
    int e;
    unsigned expect = 1, tries;

    (void)arg;
    if (proc == NULL || proc != __atomic_load_n(&ex.controller, __ATOMIC_ACQUIRE))
        return;
    if (!__atomic_compare_exchange_n(&ex.armed, &expect, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;                                                     /* another thread of the process got here first */
    __atomic_add_fetch(&ex.inside, 1, __ATOMIC_SEQ_CST);
    ps5_exit_trace_step(PS5_EX_ENTRY, 0);
    td = curthread();
    lkl_printf("ps5: process_exit: the controller process %p exited (core state %u): DEAD + bounded HALT\n", proc, lkl_ld32(&lkl_keep.state));
    ps5_teardown_td = td;
    ps5_ram_quiesce_skip(1);                                         /* the process is being destroyed: its RAMMAP windows go with it, HALT does not wait for a quiesce */
    e = ps5_exit_teardown(td);
    /*
     * HALT failing here means guest threads may still run (a BOOT or early init that did not reach a point where the 3 s drain could stop it).  The kernel frees the donor's direct memory the moment this
     * handler returns, so returning now would leave a live guest running over memory that goes back to Sony (and be reallocated): corruption, not an orderly failure (g20 desktop run: BOOT never
     * returned, the app's watchdog exited it, the console was gone).  A stuck exiting process is the lesser evil: retry the (idempotent, DEAD-state) drain until it succeeds, one bounded HALT at a time.
     */
    for (tries = 0; e != 0; ) {
        ps5_exit_trace_step(PS5_EX_HALT_RETRY, (int)(tries + 1u));
        tries++;
        if (tries == 1 || tries % PS5_EXIT_RETRY_LOG == 0)
            lkl_printf("ps5: process_exit: HALT returned errno %d (state %u), try %u: the core is not quiescent, this exit WAITS (the donor's memory must not go back while a guest may run)\n", e,
                       lkl_ld32(&lkl_keep.state), tries);
        if (tries == 1)
            ps5_pri_exit_dump();                                    /* the policy counters at the moment the exit starts to wait (HALT boost outcome so far): the ring survives in the image */
        env->pause();
        e = ps5_exit_teardown(td);
    }
    ps5_teardown_td = NULL;
    ps5_exit_trace_step(PS5_EX_PTRES_BEGIN, 0);
    for (tries = 0; ps5_ram_ptres_release() != 0; ) {                /* the guest's page-table reserve is donated memory: Sony's pool must not list it when the kernel frees the donor's direct memory (stuck, memory-safe: same rule as HALT) */
        if (++tries == 1 || tries % PS5_EXIT_RETRY_LOG == 0)
            lkl_printf("ps5: process_exit: the page-table reserve still has pages in use, try %u: this exit WAITS\n", tries);
        env->pause();
    }
    ps5_exit_trace_step(PS5_EX_PTRES_END, 0);
    ps5_pri_exit_dump();                                            /* the policy counters of the session (HALT boost outcome, ceiling leaks by site) into the ring the next loader session reads */
    ps5_exit_trace_step(PS5_EX_RAM_BEGIN, 0);
    ps5_ram_exit_cleanup(e);                                        /* donated RAM, exports and a self-donor's pages: before the kernel frees the process's memory (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 4) */
    ps5_exit_trace_step(PS5_EX_EXIT_DONE, e);
    ex.last_errno = e;
    lkl_printf("ps5: process_exit: HALT returned errno %d (state %u)\n", e, lkl_ld32(&lkl_keep.state));
    __atomic_store_n(&ex.controller, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&ex.ran, e == 0 ? 1u : 2u, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&ex.inside, 1, __ATOMIC_SEQ_CST);
}

int ps5_exit_bind(const struct ps5_bases *b, void *td)
{
    void *proc, *tag;

#ifndef PS5_HOST_TEST
    text_base = b->text;
#else
    (void)b;
#endif
    if (ex.bound) {
        /* One controller at a time.  A controller that already exited (its handler fired: `controller` is cleared as the handler's last step) leaves the registration in place until FINI;
         * a new session after a clean Quit must not need the loader to re-finalize (g23 m3ap: `PS5_E_BIND detail 1` for the second app): take the registration over for the new process. */
        if (__atomic_load_n(&ex.controller, __ATOMIC_ACQUIRE) != NULL || __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST) != 0)
            return 1;
        proc = *(void **)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
        if (proc == NULL)
            return 2;
        ex.ran = 0;
        ex.trace_seq = 0;
        ex.trace_error = 0;
        ex.last_errno = 0;
        __atomic_store_n(&ex.armed, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ex.controller, proc, __ATOMIC_RELEASE);
        lkl_printf("ps5: process_exit handler re-bound to process %p (the previous controller exited)\n", proc);
        return 0;
    }
    proc = *(void **)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    ex.controller = proc;
    ex.armed = 1;
    ex.ran = 0;
    ex.last_errno = 0;
    ex.trace_seq = 0;
    ex.trace_error = 0;
    tag = env->reg(event_name, ps5_exit_handler, event_meta, &ex, PS5_EXIT_PRIORITY);
    if (tag == NULL) {
        ex.controller = NULL;
        ex.armed = 0;
        return 2;
    }
    ex.list_tag = tag;
    ex.bound = 1;
    ps5_ram_set_bound_check(ps5_exit_is_controller);
    lkl_printf("ps5: process_exit handler bound to process %p (priority %#x)\n", proc, (unsigned)PS5_EXIT_PRIORITY);
    return 0;
}

int ps5_exit_bound(void)
{
    return ex.bound;
}

unsigned ps5_exit_ran(void)
{
    return __atomic_load_n(&ex.ran, __ATOMIC_ACQUIRE);
}

int ps5_exit_last_errno(void)
{
    return ex.last_errno;
}

int ps5_exit_unbind(const struct ps5_bases *b, unsigned timeout_ms)
{
    unsigned waited;
    void *list;

    if (!ex.bound) {                                                /* never bound: only a handler still running matters (none can: it needs the registration) */
        for (waited = 0; __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST) != 0; waited++) {
            if (waited >= timeout_ms)
                return 16;
            env->pause();
        }
        return 0;
    }
#ifndef PS5_HOST_TEST
    text_base = b->text;
#else
    (void)b;
#endif
    __atomic_store_n(&ex.armed, 0, __ATOMIC_SEQ_CST);               /* a registered handler that nobody may start any more */
    /* 10.60's eventhandler_deregister (raw 0x7593d0, disassembly 2026-11-20) expects the list LOCKED by the finder and UNLOCKS it itself at its end (`add rbx,0x28 ... jmp 0x4ef1d0`), and when
     * list+0xc (runcount) is not 0 it marks the entry dead and then SLEEPS until the runcount drops to 0 (`_sleep(list, list+0x10, ...)` loop, woken only when an invoker frees a dead entry).
     * The first version of this function unlocked the list AGAIN after the deregister (a double unlock of a sleep mutex the dying exit1 threads also take: both console freezes in FINI
     * after a fired handler, boots E and G2) and could have slept inside the deregister.  So: look under the list lock, and only when runcount is 0 (nobody is inside any process_exit
     * handler, ours included; invokers raise it under the same lock) deregister, which then takes the immediate path (unlink, free, unlock).  Otherwise unlock, pause, retry. */
    for (waited = 0; ; waited++) {
        unsigned rc;

        list = env->find(event_name);
        if (list == NULL)
            return 16;                                                   /* the event list vanished: cannot prove anything */
        rc = env->runcount(list);
        if (rc == 0 && __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST) == 0) {
            env->dereg(list, ex.list_tag);                               /* consumes the lock */
            ex.bound = 0;
            ps5_ram_set_bound_check(NULL);
            ex.list_tag = NULL;
            return 0;
        }
        env->unlock(list);
        if (waited >= timeout_ms) {
            lkl_printf("ps5: process_exit unbind: runcount %u inside %u after %u ms\n", rc, __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST), waited);
            return 16;
        }
        env->pause();
    }
}
