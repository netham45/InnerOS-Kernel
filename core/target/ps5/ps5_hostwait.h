/*
 * ps5_hostwait.h - the blk host-call wait sampler (core/target/ps5/ps5_hostwait.c): the thread-state fields it reads in Sony's kernel, all through the firmware registry, and the
 * pure sampling/histogram functions the host test drives with fake thread, pcb and kernel-stack memory.
 */
#ifndef PS5_HOSTWAIT_H
#define PS5_HOSTWAIT_H

#include "ps5_fw.h"
#include "lkl_hostwait.h"

/* Registry fields (docs/PS5_FIRST_CORE_RUN.md "Host-call wait sampler"): td_wchan/td_wmesg are written by sleepq_add, td_inhibitors by sleepq_switch and turnstile_wait,
 * td_blocked/td_lockname by turnstile_wait, the saved pcb registers by cpu_switch. */
#define PS5_HW_TD_STATE      ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_STATE)
#define PS5_HW_TD_ONCPU      ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_ONCPU)
#define PS5_HW_TD_PCB        ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB)
#define PS5_HW_TD_KSTACK     ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_KSTACK)
#define PS5_HW_TD_KPAGES     ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_KSTACK_PAGES)
#define PS5_HW_TD_INHIBITORS ps5_fw(PS5_FW_PS5_OFF_TD_INHIBITORS)
#define PS5_HW_TD_WCHAN      ps5_fw(PS5_FW_PS5_OFF_TD_WCHAN)
#define PS5_HW_TD_WMESG      ps5_fw(PS5_FW_PS5_OFF_TD_WMESG)
#define PS5_HW_TD_BLOCKED    ps5_fw(PS5_FW_PS5_OFF_TD_BLOCKED)
#define PS5_HW_TD_LOCKNAME   ps5_fw(PS5_FW_PS5_OFF_TD_LOCKNAME)
#define PS5_HW_PCB_RBP       ps5_fw(PS5_FW_PS5_OFF_HOST_PCB_RBP)
#define PS5_HW_PCB_RIP       ps5_fw(PS5_FW_PS5_OFF_HOST_PCB_RIP)
#define PS5_HW_TDI_SLEEPING  ps5_fw(PS5_FW_PS5_CONST_TDI_SLEEPING)
#define PS5_HW_TDI_LOCK      ps5_fw(PS5_FW_PS5_CONST_TDI_LOCK)
#define PS5_HW_TDS_RUNNING   ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)
#define PS5_HW_TDS_CAN_RUN   ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_CAN_RUN)
#define PS5_HW_TDS_RUNQ      ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_RUNQ)
#define PS5_HW_TDS_INHIB     ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_INHIB)
#define PS5_HW_KTEXT_BYTES   ps5_fw(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES)
#define PS5_HW_KIMAGE_BYTES  ps5_fw(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES)

/* Frames walked up the kernel stack from the pcb's saved rbp: the first HW_SKIP are scheduler internals common to every wait (frame 0 = mi_switch, whose caller sched_switch is what
 * cpu_switch saved; frame 1 = sleepq_wait / turnstile_wait, the function that called mi_switch), so the key and the printed f0..f4 are the following HW_KEY_FRAMES.  What f0 is depends on
 * the wait: _sleep for sleepq_wait / sleepq_timedwait (they tail-jump into mi_switch), sleepq_wait_sig for an interruptible sleep (_sleep is then f1), mtx_lock_flags_ for a contended
 * mutex.  The deeper f3/f4 name the caller behind a shared helper. */
#define HW_SKIP 2u
#define HW_KEY_FRAMES 5u        /* frames in the histogram key and the printed line */
#define HW_FRAMES (HW_SKIP + 6u) /* frames walked: the skipped ones plus six useful */
_Static_assert(HW_FRAMES >= HW_SKIP + HW_KEY_FRAMES, "the key frames must lie inside the walked frames");
#define HW_NAME 8u              /* characters kept of a wait / lock name */

/* One fully resolved environment: offsets, state values and the only memory ranges a sample may dereference. */
struct hw_env {
    lkl_u64 text_lo, text_hi;           /* the kernel image text envelope: return addresses live here */
    lkl_u64 img_hi;                     /* end of the kernel image: name strings live in [text_lo, img_hi), the text and the rodata above it */
    lkl_u64 core_lo, core_hi;           /* the core blob: lock names the core itself passed to mtx_init (0,0 = none) */
    lkl_u64 kva_min;                    /* lowest kernel virtual address a thread/stack pointer may have */
    lkl_u64 kstack_unit;                /* bytes of one td_kstack_pages unit */
    lkl_u32 o_state, o_oncpu, o_pcb, o_kstack, o_kpages, o_inhib, o_wchan, o_wmesg, o_blocked, o_lockname, o_pcb_rbp, o_pcb_rip;
    lkl_u32 tds_running, tds_can_run, tds_runq, tds_inhib, tdi_sleeping, tdi_lock;
};

enum hw_state {
    HW_ST_RUN, HW_ST_SLEEP, HW_ST_LOCK, HW_ST_INHIB, HW_ST_CANRUN, HW_ST_RUNQ, HW_ST_INACT, HW_ST_OTHER, HW_ST_COUNT
};

enum hw_reject {
    HW_OK, HW_REJ_TD, HW_REJ_ONCPU, HW_REJ_STACK, HW_REJ_PCB, HW_REJ_RIP, HW_RACED, HW_REJ_COUNT
};

/* What one sample of one thread yields. */
struct hw_sample {
    lkl_u32 op, state, inhib;           /* op: LKL_HW_*; state: enum hw_state; inhib: td_inhibitors */
    lkl_s32 cpu;                        /* td_oncpu when state == HW_ST_RUN, else -1 */
    lkl_u64 wchan;
    char wmesg[HW_NAME + 1], lock[HW_NAME + 1];
    lkl_u64 frame[HW_FRAMES];           /* return addresses (kernel text) up the saved rbp chain */
    lkl_u32 nframes;
};

/* Reads one thread. Every pointer is checked against `env` before it is dereferenced: td itself must be a kernel address, the pcb and every frame inside the thread's own kstack,
 * every return address and name string inside the kernel text (or the core blob).  Returns HW_OK or the reason the sample was refused. */
unsigned hw_read_thread(const struct hw_env *env, lkl_u64 td, lkl_u32 op, struct hw_sample *out);
/* Folds a sample into the window histogram; returns 0, or 1 when the table is full (counted). */
int hw_account(const struct hw_env *env, const struct hw_sample *s);
/* Prints the window (top 12 entries and a total line) through lkl_printf and clears it. ticks/busy: sampler ticks and the ticks that found a worker in a host call. */
void hw_emit(const struct hw_env *env, lkl_u32 window, lkl_u32 ticks, lkl_u32 busy, lkl_u64 tick_ns);
void hw_window_reset(void);
/* One scan of the published slots (every worker in a host call gets a sample). Returns the number of workers found in a host call. */
unsigned hw_scan(const struct hw_env *env);
/* Resolves the registry offsets and state values, the kernel text range and the core range into env; nonzero when the firmware table lacks a field a sample needs. */
int hw_env_bind(struct hw_env *env, lkl_u64 text_base);
/* The gpu worker's send to the renderer (LKL_HW_GPUSEND) older than 250 ms: the wait it is in, at most one line a second.  The sampler looks in and between windows. */
void hw_long_send(const struct hw_env *env, lkl_u64 now_tsc, lkl_u64 *reported_tsc);
/* The sampler thread (core BOOT pf=core_hostwait; boot.c starts it after the profile sampler and stops it in teardown). */
int lkl_target_hostwait_start(void);
int lkl_target_hostwait_stop(void);

#endif
