/*
 * ps5_exit.h - the core's lifetime is the controller process's lifetime (user ruling 2026-11-20, docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.1/6.2).
 *
 * BIND registers a handler on the kernel's `process_exit` event (eventhandler_register, raw 0x759080; the list is found by name, so it is the list exit1 walks: exit1 raw 0xbd8100-0xbd8190
 * inlines eventhandler_invoke: finder 0x759630, runcount++ at list+0xc, entries in ascending priority skipping priority -1, list lock (list+0x28) DROPPED around the call, then
 * `call [entry+0x28]` with (entry+0x18, proc), a plain indirect call (no CFI range check), runcount--).  The handler is called for EVERY process exit: it acts only for the controller.
 *
 * When the controller exits (home-screen close, kill, crash, orderly quit) the handler, in that process's exit1 context (a sleepable thread context: exit1 sleeps in `_sleep` right before
 * the call), BEFORE dmem's own process_exit_vmspace_exit_done handler (priority 0x4e20) can free the app's direct memory:
 *   0. freezes the filesystems of a guest that still runs (LKL_STORAGE_FREEZE, at most PS5_EXIT_STORAGE_MS): its written data is on the disks and its journals are empty;
 *   1. marks the core DEAD (LKL_HOST_DEAD_CONTROLLER): no Linux entry, every host sleeper unwinds, nothing new starts;
 *   2. runs the same bounded HALT as FINI (ps5_halt_bounded): guest CPUs stopped, endpoint processes killed and reaped, endpoint pmaps and the KVA arena unmapped (vmproj retire), RAM groups
 *      and kernel stacks given back, kernel threads joined, callouts drained: when HALT returns 0 nothing of the core maps or touches any guest physical page any more (LIFECYCLE
 *      wired = 0).  This is the S1 revocation of docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.1 for the memory the core owns today (domain-0 RAM); donated direct memory adds its own unmap step
 *      to the same teardown (Ps5Mem), the handler does not change.
 * It returns only after HALT FINISHED: a failed bounded HALT (PS5_EXIT_HALT_MS) is retried until it succeeds, because the kernel frees the donor's memory as soon as the handler returns and a guest that may still run must not be left on it (a stuck exiting process is the lesser evil; the ring says so).
 *
 * Power off suspends the app and reboots without killing it, so no process_exit comes.  A second handler, on `shutdown_pre_sync` (kern_reboot 10.60 0x7fd250, 13.60 0x7e4870: invoked with
 * howto before the buffers are synced and the filesystems unmounted; RB_NOSYNC = a panic), does step 0 there.
 *
 * FINI unbinds both: eventhandler_deregister (raw 0x7593d0, list locked by the finder) marks an entry dead when runcount != 0, so it also waits until the list's runcount is 0: after that no
 * thread is inside or about to enter the handler (the invoker increments runcount before the call and decrements after the return, in kernel text).
 *
 * Host tests replace the kernel side with ps5_exit_set_env.
 */
#ifndef PS5_EXIT_H
#define PS5_EXIT_H

#include "ps5_abi.h"
#include "lkl_exit_trace.h"

struct ps5_exit_env {
    /* eventhandler_register(NULL, name, fn, meta, arg, prio): the tag, or NULL */
    void *(*reg)(const char *name, void (*fn)(void *, void *), const char *meta, void *arg, int prio);
    void *(*find)(const char *name);                    /* the list, LOCKED, or NULL */
    void (*dereg)(void *list, void *tag);               /* list locked; 10.60's eventhandler_deregister UNLOCKS it before returning (and sleeps while runcount != 0: callers only call it when 0) */
    unsigned (*runcount)(void *list);                   /* list locked */
    void (*unlock)(void *list);
    void (*pause)(void);                                /* a 1 ms sleep (the core's pause_sbt adapter) */
};

void ps5_exit_set_env(const struct ps5_exit_env *env);          /* NULL = the kernel's */

/* Bind the core's lifetime to the process of `td`.  0, or an errno-like code (1 already bound, 2 registration failed): nothing registered on failure. */
int ps5_exit_bind(const struct ps5_bases *b, void *td);
/* Unbind (FINI): 0 when no thread can be in or enter the handler any more (nothing bound counts); EBUSY (16) when it did not drain within `timeout_ms`, the entry is then dead and FINI may retry. */
int ps5_exit_unbind(const struct ps5_bases *b, unsigned timeout_ms);
int ps5_exit_bound(void);
/* Nonzero while a controller is bound or its exit handler is still inside teardown. */
int ps5_exit_controller_active(void);
void *ps5_exit_controller(void);                                /* the bound controller's struct proc * or NULL */

/* The teardown the handler runs (exposed for the host test): DEAD + bounded HALT with td.  Returns the HALT errno. */
int ps5_exit_teardown(void *td);
/* Result of the last handler run: 0 = never ran, 1 = ran and HALT finished, 2 = ran and HALT returned errno (stored in ps5_exit_last_errno). */
unsigned ps5_exit_ran(void);
int ps5_exit_last_errno(void);

/* The controller exit handler is the only trace owner.  Other teardown
 * threads call this while the handler is active; otherwise it is a no-op. */
void ps5_exit_trace_step(unsigned step, int detail);

#endif
