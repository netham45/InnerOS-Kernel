/*
 * ps5_pri.h - thread priority on the PS5 (docs/PS5_LEASE_HOLDER_PREEMPTION.md section 5): a read-only snapshot of the scheduler fields of the threads that run Linux, and the
 * default-off LKL_PRI_ELEVATE policy that lifts them through Sony's own sched_prio.
 */
#ifndef PS5_PRI_H
#define PS5_PRI_H

#include "lkl_kimports.h"

/* Retail 10.60 struct thread (kernel_1060.bin: sched_fork_thread 0x6d0140, sched_prio 0x6d0610, sched_class 0x6d0350, sched_userret 0x6d1530): the scheduler fields are u16 on this kernel. */
#define PS5_TD_BASE_PRI   0x3c2u    /* td_base_pri */
#define PS5_TD_PRIORITY   0x3c4u    /* td_priority: lower is better; the PS5 user scale is 256 (best) .. 767, default 700 */
#define PS5_TD_PRI_CLASS  0x3c6u    /* td_pri_class: 2 realtime, 3 timeshare, 4 idle, | 8 = FIFO */
#define PS5_TD_PLIST_NEXT 0x10u     /* td_plist.tqe_next: the next thread of the same process (the helper bindings of docs/PS5_RESEARCH_ANSWERS.md: thread.td_plist_next=16, binary witnesses) */
#define PS5_HALT_BOOST_MAX 4096u    /* threads of one process a boost pass walks at most (a corrupt list cannot loop) */
#define PS5_CLASS_RT_RR   2u        /* realtime round robin: a four-tick slice, rotates at the tail of its priority list */
#define PS5_CLASS_RT_FIFO 10u       /* realtime FIFO (2 | 8): no slice accounting, never rotates */
#define PS5_TD_BASE_USER_PRI 0x3cau /* td_base_user_pri */
#define PS5_TD_STATE      0x400u    /* td_state: 2 runnable, 3 on a run queue, 4 running */
#define PS5_TD_USER_PRI   0x3c8u    /* td_user_pri: sched_userret restores td_priority/td_base_pri to it on every return to user mode */
#define PS5_TD_TID        0x9cu     /* td_tid (s32) */
#define PS5_TD_NAME       0x294u    /* td_name (char[], the thread's name: the Linux comm for a guest endpoint thread) */
#define PS5_TD_FLAG5A8    0x5a8u    /* s32; negative = sched_prio caps the priority at 255 (the policy refuses such threads) */
#define PS5_MTX_LOCK_OFF  0x18u     /* kabi mtx_mtx_lock: struct mtx { lock_object (0x18); mtx_lock word at +0x18 }: mtx_unlock_spin_flags_ takes the WORD, not the mutex (as proc_td_lockword) */
#define PS5_TD_FLAGS      0xe4u     /* u32 td_flags; bit 0 = borrowing (sched_lend_prio sets it, sched_unlend_prio clears it) */
#define PS5_SCHED_PRIO_RAW   0x6d0610ull   /* sched_prio(td, u16 prio): base + effective priority, the kthreads */
#define PS5_SCHED_LEND_RAW   0x6d03a0ull   /* sched_lend_prio(td, u16 prio): effective priority only, sets the borrowing flag; the turnstiles' own entry */
#define PS5_SCHED_UNLEND_RAW 0x6d1480ull   /* sched_unlend_prio(td, u16 prio): back to the base (user) priority unless prio is still better; 0x3ff = no waiter */
#define PS5_PRI_UNLEND_NONE 0x3ffu
#define PS5_SCHED_USER_PRIO_RAW 0x6d1510ull /* sched_user_prio(td, u16 prio): td_base_user_pri always, td_user_pri when the threshold allows (docs/PS5_SCHEDULER_RE.md section 6): what sched_userret restores on every return to user mode */

struct ps5_pri {
    unsigned short pri, base, cls, user;
    int flag;
};

/* Binds the policy when LKL_PRI_ELEVATE != 0: takes sched_prio / sched_lend_prio / sched_unlend_prio at text + their raw offsets WITHOUT reading kernel text, thread_lock_flags_ /
 * mtx_unlock_spin_flags_ from @imp, and installs lkl_host_pri_hook.  Missing imports leave the hook NULL (reported by ps5_pri_dump). */
void ps5_pri_bind(unsigned long long text_base, const struct lkl_kimports *imp);
void ps5_pri_read(void *td, struct ps5_pri *o);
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
