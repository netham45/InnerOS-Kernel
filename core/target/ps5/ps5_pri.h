/*
 * ps5_pri.h - thread priority on the PS5 (docs/PS5_LEASE_HOLDER_PREEMPTION.md section 5): a read-only snapshot of the scheduler fields of the threads that run Linux, and the
 * default-off LKL_PRI_ELEVATE policy that lifts them through Sony's own sched_prio.
 */
#ifndef PS5_PRI_H
#define PS5_PRI_H

#include "ps5_fw.h"

/* Scheduler fields and entry points are resolved from the bound firmware table. */
#define PS5_TD_BASE_PRI   ps5_fw(PS5_FW_PS5_OFF_TD_BASE_PRI)
#define PS5_TD_PRIORITY   ps5_fw(PS5_FW_PS5_OFF_TD_PRIORITY)
#define PS5_TD_PRI_CLASS  ps5_fw(PS5_FW_PS5_OFF_TD_PRI_CLASS)
#define PS5_TD_PLIST_NEXT ps5_fw(PS5_FW_PS5_OFF_TD_PLIST_NEXT)
#define PS5_HALT_BOOST_MAX 4096u
#define PS5_CLASS_RT_RR   ps5_fw(PS5_FW_PS5_CONST_CLASS_RT_RR)
#define PS5_CLASS_RT_FIFO ps5_fw(PS5_FW_PS5_CONST_CLASS_RT_FIFO)
#define PS5_TD_BASE_USER_PRI ps5_fw(PS5_FW_PS5_OFF_TD_BASE_USER_PRI)
#define PS5_TD_STATE      ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_STATE)
#define PS5_TD_USER_PRI   ps5_fw(PS5_FW_PS5_OFF_TD_USER_PRI)
#define PS5_TD_TID        ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_TID)
#define PS5_TD_NAME       ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_NAME)
#define PS5_TD_FLAG5A8    ps5_fw(PS5_FW_PS5_OFF_TD_FLAG5A8)
#define PS5_MTX_LOCK_OFF  ps5_fw(PS5_FW_KABI_OFFSET_MTX_MTX_LOCK)
#define PS5_TD_FLAGS      ps5_fw(PS5_FW_PS5_OFF_TD_FLAGS)
#define PS5_RUNSTATE_CAN_RUN ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_CAN_RUN)
#define PS5_RUNSTATE_RUNQ ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_RUNQ)
#define PS5_PRI_UNLEND_NONE ps5_fw(PS5_FW_PS5_CONST_PRI_UNLEND_NONE)


struct ps5_pri {
    unsigned short pri, base, cls, user;
    int flag;
};

/* Binds the policy when LKL_PRI_ELEVATE != 0: obtains scheduler entries from the
 * firmware table without reading kernel text, and installs lkl_host_pri_hook if imports permit. */
void ps5_pri_bind(unsigned long long text_base, const struct lkl_kimports *imp);
/* The text base ps5_pri_bind was given; 0 before it ran. */
unsigned long long ps5_pri_text_base(void);
void ps5_pri_read(void *td, struct ps5_pri *o);
#if defined(LKL_PF) && LKL_PF
int ps5_pf_priority(const char *role, unsigned priority);
#endif
/* The sampler's note of the lease owner it just classified (cls 'R' running, 'Q' runnable, 'B' blocked, 'O' other); single writer: the sampler thread. */
void ps5_pri_note_owner(void *td, char cls);
/* The sampler's hook for the holder-rescue policy (LKL_PRI_RESCUE, default off): called with the lease owner of every sample that found one (cls as above, held_ms the age of the hold). */
#ifdef LKL_SMP
void ps5_pri_rescue_tick_cpu(unsigned cpu, void *td, char cls, unsigned long long held_ms);
void *ps5_prof_owner_now_cpu(unsigned cpu);
#else
void ps5_pri_rescue_tick(void *td, char cls, unsigned long long held_ms);
/* The lease owner right now (a fresh lock-free peek, NULL when free): ps5_prof.c.  Used by the rescue to confirm the sampled holder is still the holder before it locks its thread. */
void *ps5_prof_owner_now(void);
#endif
/* The policy counters into the core ring after a controller exit's HALT (ps5_exit.c): the next loader session reads the ring out of the module image (the 9530 forwarder dies with the compositor). */
void ps5_pri_exit_dump(void);
/* Every 15 s dump: the policy counters and the owner histogram; every 4th call (60 s, and the first) also the thread snapshot. */
void ps5_pri_dump(void);

#endif
