/* The PS5 side of tests/ps5_sched_yield_host.c: the real core/target/ps5/ps5_pri.c (SMP, ceiling 680) bound over a model of one CPU.  The calling thread is a spinner at the default guest priority
 * (740, RR); at most one other thread is queued for the CPU, in the run queue bitmaps.  It gets the CPU only when the model's scheduler switches: kern_yield, a preemption at the release for a better
 * priority, or a reschedule request found at the return to user mode (the clock raises one every CPU_SLICE_CALLS calls). */
#include <stdio.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"
#include "ps5_sched_yield_cpu.h"

unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid, struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void lkl_host_threads_each(void (*fn)(void *, const char *, int, void *), void *arg) { (void)fn; (void)arg; }
void *lkl_host_thread_pin(void *td) { return td; }
void lkl_host_thread_unpin(void *proc) { (void)proc; }
struct lkl_host_operations lkl_core_host_ops;

static unsigned char td[0x700], rq[0x5000], lock_obj[0x40];
static unsigned long long rq_lock = 4;
static int stats;
static struct lkl_ktask kt;
static unsigned queued;                 /* the other thread's priority, 0 = none queued */
static unsigned long long call_no, ran_at, kern_yields;
void *ps5_curthread(void) { return td; }
struct lkl_ktask *ps5_ktask_of(void *t) { return t == td ? &kt : NULL; }
int ps5_ktask_registered(void *t) { return t == td; }

static unsigned short *at16(unsigned long off) { return (unsigned short *)(td + off); }
static unsigned char *nr_byte(void) { return &td[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)]; }

/* mi_switch from the running thread: it goes to the tail of its priority, the best queued thread not worse than it runs */
static void cpu_switch(void)
{
    if (queued == 0 || queued > *at16(PS5_TD_PRIORITY))
        return;
    ran_at = call_no;
    queued = 0;
    memset(rq, 0, 17 * sizeof(unsigned long long));
}

static void m_lock(void *t, int o, const char *f, int l) { (void)t; (void)o; (void)f; (void)l; }
static void m_unlock(void *w, int o, const char *f, int l) { (void)w; (void)o; (void)f; (void)l; }
static void m_kern_yield(int prio) { if (prio != -1) return; kern_yields++; cpu_switch(); }
static void m_resched(void *t) { if (queued != 0 && queued < *at16(PS5_TD_PRIORITY)) cpu_switch(); (void)t; }
static void m_lend(void *t, unsigned p) { (void)t; *at16(PS5_TD_PRIORITY) = (unsigned short)p; }
static void m_unlend(void *t, unsigned p) { (void)p; *at16(PS5_TD_PRIORITY) = *at16(PS5_TD_USER_PRI); *nr_byte() |= 1; m_resched(t); }
static int m_admit(void *t, int cpu, unsigned b, int *flag) { (void)t; (void)cpu; (void)b; *flag = 0; return 1; }
static int m_stopped(void) { return 0; }
static int m_cpu(void) { return 0; }

static int (*real_hook)(void *t, int role);
static int hook(void *t, int role) { (void)t; return real_hook(td, role); }     /* the dispatcher's mock thread stands for this one */

void cpu_boot(void)
{
    static struct lkl_kimports ki;

    if (ps5_fw_bind_golden() != 0) {
        fprintf(stderr, "no golden table\n");
        __builtin_trap();
    }
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ki.kern_yield = m_kern_yield;
    ps5_pri_lend_override = m_lend;
    ps5_pri_unlend_override = m_unlend;
    ps5_pri_resched_override = m_resched;
    ps5_pri_admit_override = m_admit;
    ps5_pri_stopped_override = m_stopped;
    ps5_pri_runq_override = rq;
    ps5_pri_runq_lock_override = &rq_lock;
    ps5_pri_stats_override = &stats;
    ps5_pri_curcpu_override = m_cpu;
    ps5_pri_bind(0x1000, &ki);
    real_hook = lkl_host_pri_hook;
    lkl_host_pri_hook = hook;
}

void cpu_reset(void)
{
    memset(td, 0, sizeof(td));
    memset(rq, 0, sizeof(rq));
    memset(&kt, 0, sizeof(kt));
    *(void **)td = lock_obj;
    *at16(PS5_TD_BASE_PRI) = 740;
    *at16(PS5_TD_USER_PRI) = 740;
    *at16(PS5_TD_PRIORITY) = 740;
    *at16(PS5_TD_PRI_CLASS) = 2;
    *(unsigned *)(td + PS5_TD_STATE) = (unsigned)ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE);
    queued = 0;
    call_no = ran_at = kern_yields = 0;
}

void cpu_queue(unsigned pri)
{
    unsigned long long *blk = (unsigned long long *)rq;

    queued = pri;
    blk[0] |= 1ull << (pri >> 6);
    blk[1 + (pri >> 6)] |= 1ull << (pri & 63);
}

void cpu_call(unsigned long long n) { call_no = n; }

void cpu_token(void)
{
    lkl_core_host_ops.sleep_pri(6);         /* lkl_cpu_get took the token */
    lkl_core_host_ops.sleep_pri(7);         /* lkl_cpu_put gave it back */
}

void cpu_return(void)
{
    if (call_no % CPU_SLICE_CALLS == 0)
        *nr_byte() |= 1;                    /* the clock expired the slice */
    if (*nr_byte() & 1) {
        *nr_byte() &= (unsigned char)~1;
        cpu_switch();
    }
}

unsigned long long cpu_ran_at(void) { return ran_at; }
unsigned long long cpu_kern_yields(void) { return kern_yields; }
