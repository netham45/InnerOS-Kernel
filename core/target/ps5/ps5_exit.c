/*
 * ps5_exit.c - see ps5_exit.h.  Position independent, no libc.
 */
#include "ps5_exit.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "ps5_ram.h"
#include "ps5_ownpt.h"
#include "ps5_pri.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern int ps5_halt_bounded(void *td, unsigned timeout_ms);          /* ps5_stage.c, shared with FINI */
extern int ps5_exit_halt_needed(void);                                 /* ps5_stage.c: like ps5_halt_needed(), but a core that never booted stays as it is */
extern volatile void *ps5_teardown_td;                                /* ps5_adapt.c: this thread's bounded sleeps are not interruptible */

#define PS5_EXIT_RETRY_LOG 10u                  /* ring line on the first failed HALT and then every 10th retry (each retry is one bounded HALT: ~PS5_EXIT_HALT_MS) */
#define RB_NOSYNC 0x4u                          /* kern_reboot's howto of a panic: nothing may sleep any more */
static const char event_name[] = "process_exit";
static const char reboot_event[] = "shutdown_pre_sync";      /* kern_reboot, before Sony's filesystems are synced and unmounted */
static const char event_meta[] = "lkl core";

static struct {
    void *list_tag;                     /* eventhandler entries */
    void *reboot_tag;
    void *controller;                   /* struct proc * of the bound process; NULL once the handler has fired */
    unsigned bound;
    unsigned armed;
    unsigned trace_seq;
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

/* These records go through the core printf ring and its TCP collector.
 * No filesystem call is safe once the controller is in process_exit. */
void ps5_exit_trace_step(unsigned step, int detail)
{
#ifndef PS5_HOST_TEST
    if (!__atomic_load_n(&ex.inside, __ATOMIC_ACQUIRE))
        return;
    unsigned seq = __atomic_fetch_add(&ex.trace_seq, 1u, __ATOMIC_RELAXED);
    lkl_printf("ps5: exit-step seq=%u step=%u detail=%d state=%u tsc=%llu\n",
               seq, step, detail, lkl_ld32(&lkl_keep.state),
               (unsigned long long)__builtin_ia32_rdtsc());
#else
    (void)step;
    (void)detail;
#endif
}

/* Killed, not quit: the guest still runs and holds data its disks do not have.  The process's memory, and so the guest's RAM, stays
 * until the handler returns, and the disk workers are the core's own threads.  A guest that was frozen before the kill answers at once. */
static void settle_disks(void)
{
    if (lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING)
        (void)lkl_core_storage(LKL_STORAGE_FREEZE, PS5_EXIT_STORAGE_MS);
}

/* Power off suspends the app and reboots without killing it: no process_exit.  What a freeze before the suspension did not finish ends here. */
static void ps5_reboot_handler(void *arg, void *howto)
{
    (void)arg;
    if ((unsigned)(unsigned long)howto & RB_NOSYNC)
        return;
    __atomic_add_fetch(&ex.inside, 1, __ATOMIC_SEQ_CST);
    settle_disks();
    __atomic_sub_fetch(&ex.inside, 1, __ATOMIC_SEQ_CST);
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

/* The bound controller's struct proc * (NULL = none): /proc/host/active reads it, and only compares it against the allproc list under the list lock. */
void *ps5_exit_controller(void)
{
    return ex.bound ? __atomic_load_n(&ex.controller, __ATOMIC_ACQUIRE) : (void *)0;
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
    __atomic_store_n(&lkl_host_donor_exiting, 1, __ATOMIC_RELEASE);  /* nor for a proof from the GPU server, which was threads of this process */
    settle_disks();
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
    __atomic_store_n(&lkl_host_donor_exiting, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ex.controller, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&ex.ran, e == 0 ? 1u : 2u, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&ex.inside, 1, __ATOMIC_SEQ_CST);
}
/* The controller's own pmap holds live Sony page tables: the flag bits of the tables the core hangs in its own address spaces are copied from them (ps5_ownpt.h).  Not in the host tests: their fake process has no vmspace. */
static void learn_controller(void *proc)
{
#ifndef PS5_HOST_TEST
    void *vm = *(void **)((char *)proc + ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_VMSPACE));

    if (vm != NULL)
        ps5_own_learn((char *)vm + ps5_fw(PS5_FW_KABI_OFFSET_VMSPACE_VM_PMAP));
#else
    (void)proc;
#endif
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
        ex.last_errno = 0;
        __atomic_store_n(&ex.armed, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ex.controller, proc, __ATOMIC_RELEASE);
        lkl_printf("ps5: process_exit handler re-bound to process %p (the previous controller exited)\n", proc);
        learn_controller(proc);
        return 0;
    }
    proc = *(void **)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    ex.controller = proc;
    ex.armed = 1;
    ex.ran = 0;
    ex.last_errno = 0;
    ex.trace_seq = 0;
    tag = env->reg(event_name, ps5_exit_handler, event_meta, &ex, PS5_EXIT_PRIORITY);
    if (tag == NULL) {
        ex.controller = NULL;
        ex.armed = 0;
        return 2;
    }
    ex.list_tag = tag;
    ex.reboot_tag = env->reg(reboot_event, ps5_reboot_handler, event_meta, &ex, PS5_EXIT_PRIORITY);
    ex.bound = 1;
    ps5_ram_set_bound_check(ps5_exit_is_controller);
    lkl_printf("ps5: process_exit handler bound to process %p (priority %#x)\n", proc, (unsigned)PS5_EXIT_PRIORITY);
    learn_controller(proc);
    return 0;
}

int ps5_exit_bound(void)
{
    return ex.bound;
}
/* A registered exit handler is not proof that its controller is gone. FINI
 * must not stop a session until the handler has finished its own teardown. */
int ps5_exit_controller_active(void)
{
    return __atomic_load_n(&ex.controller, __ATOMIC_ACQUIRE) != NULL ||
           __atomic_load_n(&ex.inside, __ATOMIC_ACQUIRE) != 0;
}

unsigned ps5_exit_ran(void)
{
    return __atomic_load_n(&ex.ran, __ATOMIC_ACQUIRE);
}

int ps5_exit_last_errno(void)
{
    return ex.last_errno;
}

/* 10.60's eventhandler_deregister (raw 0x7593d0, disassembly 2026-11-20) expects the list LOCKED by the finder and UNLOCKS it itself at its end (`add rbx,0x28 ... jmp 0x4ef1d0`), and when
 * list+0xc (runcount) is not 0 it marks the entry dead and then SLEEPS until the runcount drops to 0 (`_sleep(list, list+0x10, ...)` loop, woken only when an invoker frees a dead entry).
 * The first version of this function unlocked the list AGAIN after the deregister (a double unlock of a sleep mutex the dying exit1 threads also take: both console freezes in FINI
 * after a fired handler, boots E and G2) and could have slept inside the deregister.  So: look under the list lock, and only when runcount is 0 (nobody is inside any handler of the
 * event, ours included; invokers raise it under the same lock) deregister, which then takes the immediate path (unlink, free, unlock).  Otherwise unlock, pause, retry. */
static int drop_handler(const char *name, void **tag, unsigned timeout_ms)
{
    unsigned waited;

    if (*tag == NULL)
        return 0;
    for (waited = 0; ; waited++) {
        void *list = env->find(name);
        unsigned rc;

        if (list == NULL)
            return 16;                                                   /* the event list vanished: cannot prove anything */
        rc = env->runcount(list);
        if (rc == 0 && __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST) == 0) {
            env->dereg(list, *tag);                                      /* consumes the lock */
            *tag = NULL;
            return 0;
        }
        env->unlock(list);
        if (waited >= timeout_ms) {
            lkl_printf("ps5: %s unbind: runcount %u inside %u after %u ms\n", name, rc, __atomic_load_n(&ex.inside, __ATOMIC_SEQ_CST), waited);
            return 16;
        }
        env->pause();
    }
}

int ps5_exit_unbind(const struct ps5_bases *b, unsigned timeout_ms)
{
    unsigned waited;

    ps5_ram_drop_parked();                                          /* FINI: no handler will fire for this controller any more, so nothing may stay parked (a vm entry and a vmspace reference per RAMMAP window) */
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
    if (drop_handler(reboot_event, &ex.reboot_tag, timeout_ms) || drop_handler(event_name, &ex.list_tag, timeout_ms))
        return 16;
    ex.bound = 0;
    ps5_ram_set_bound_check(NULL);
    return 0;
}
