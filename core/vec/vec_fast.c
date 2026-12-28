/*
 * vec_fast.c - raw syscall fast table (see vec_fast.h).
 *
 * Sequence of one attempt, every step a refusal point that leaves the trapframe, the registers and user memory untouched (the
 * ordinary Linux entry then runs and decides: EFAULT, policy, signals, everything):
 *
 *   1. alive/inflight gate      Linux is up (BOOT reached RUNNING, HALT/RESET quiesce not started); inflight++ so the kernel
 *                               structures read below cannot be freed under us (lkl_vec_fast_quiesce waits for inflight == 0)
 *   2. native gates             not DEAD, the ktask is quiet: no kick, not killed, not in an entry, no BSD signal pending, not dying
 *   3. one entry frame          (lkl_host_entry_run on the kernel stack: a core fault becomes DEAD, not a panic)
 *        bind                   Linux-side admission + the vvar pointers (lkl_external_task_fast_bind, lease-free)
 *        compute                the vDSO algorithm over the vvar data (vec_fast_calc.h), into local buffers
 *        recheck                Linux-side admission again: THE LINEARIZATION POINT of the syscall
 *   4. native gates again       a kick published during the compute refuses here, before anything is written
 *   5. inflight--, copyout      plain kernel context: copyout() clears pcb_onfault on exit, so it must not run inside the frame
 *                               (that would lose the frame's fault catcher); a fault refuses (counted separately)
 *   6. commit                   rax = result; the caller writes the registers back through lkl_vec_regs_to_tf (same return
 *                               boundary as every other syscall); vec_note_user_time keeps the native user-time accounting
 *
 * A policy change, signal or kick that lands after the recheck is ordered after the syscall, exactly as if it had arrived while the
 * guest was already back in user mode: the kick is a BSD signal delivered at the AST on the way out of this syscall.
 */
#include "vec_internal.h"
#include "vec_fast.h"
#include "vec_fast_calc.h"
#include "lkl_host.h"

#if defined(LKL_PF) && LKL_PF
void vec_pf_fast_futex_outcome(struct lkl_ktask *kt, u32 outcome);
#endif

/* The kernel entry points (kernel/arch/lkl/kernel/external_handles.inc), lease-free, callable on the endpoint thread. */
int lkl_external_task_fast_bind(void *task, struct lkl_fast_bind *out);       /* 0 = admitted */
int lkl_external_task_fast_recheck(void *task);                              /* 0 = still admitted */
int lkl_external_task_fast_ident(void *task, u32 nr, u64 *ret);               /* LKL_FAST_IDENT_*: 0 = *ret is the answer */
void lkl_external_ident_enable(int on);                                       /* the Linux-side gate/publisher knob */
int lkl_external_task_fast_futex_wake(void *task, unsigned long uaddr, u64 *ret);   /* LKL_FAST_FUTEX_*: 0 = *ret (0) is the answer */
int lkl_external_task_fast_futex_wait(void *task, unsigned long uaddr);                 /* LKL_FAST_FUTEX_*: 0 = admitted, the caller reads the word */
int lkl_external_task_fast_yield(void *task);                                           /* LKL_FAST_FUTEX_*: 0 = no other task is runnable, the answer is 0 */
void lkl_external_futex_fast_enable(int on);                                  /* the Linux-side knob */
/* Mirror of LKL_FAST_FUTEX_* in kernel/arch/lkl/include/asm/ext_user.h. */
#define FFX_OK       0
#define FFX_POLICY   1
#define FFX_ACCT     4
#define FFX_NONEMPTY 5
#define FFX_ARGS     6
#define FFX_BUSY     7
/* Mirror of LKL_FAST_IDENT_* in kernel/arch/lkl/include/asm/ext_user.h (the kernel side owns the meaning; a new class must be added to both). */
#define FI_OK     0
#define FI_POLICY 1
#define FI_BUSY   2
#define FI_STALE  3
#define FI_ACCT   4

#define FA_TIME  1u             /* the time table is on (LKL_BOOT_F_FASTCALL) */
#define FA_IDENT 2u             /* the identity table is on (LKL_BOOT_F_FASTIDENT) */
#define FA_FUTEX 4u             /* the private futex-wake table is on (LKL_BOOT_F_FASTFUTEX) */
static u32 fast_alive;          /* FA_* mask; 0 = no attempt is admitted */
/* Per host CPU: the calls of a busy game come from every CPU at once, and a line they all write costs each of them more than the call does. */
static struct fast_cpu {
    u32 inflight;               /* attempts that entered on this CPU and have not left */
    struct lkl_vec_fast_stats fst;
    struct lkl_vec_fastfutex_stats ffx;
} __attribute__((aligned(64))) fast_cpus[VEC_CPU_SLOTS];

#define FST(f) __atomic_add_fetch(&fast_cpus[vec_cpu_slot(td)].fst.f, 1, __ATOMIC_RELAXED)

/* Before the check of fast_alive (seq_cst both: an attempt that saw the table on is in the sum the teardown takes after switching it off).  The attempt leaves
 * through the counter it entered, wherever it has moved to. */
static u32 *
fast_enter(void *td)
{
    u32 *inflight = &fast_cpus[vec_cpu_slot(td)].inflight;

    __atomic_add_fetch(inflight, 1, __ATOMIC_SEQ_CST);
    return inflight;
}

static void
fast_leave(u32 *inflight)
{
    __atomic_sub_fetch(inflight, 1, __ATOMIC_SEQ_CST);
}

void
lkl_vec_fast_enable(void)
{
    __atomic_or_fetch(&fast_alive, FA_TIME, __ATOMIC_SEQ_CST);
}

void
lkl_vec_fastident_enable(void)
{
    lkl_external_ident_enable(1);               /* the Linux side starts opening gate intervals and publishing before any attempt is admitted */
    __atomic_or_fetch(&fast_alive, FA_IDENT, __ATOMIC_SEQ_CST);
}

void
lkl_vec_fastfutex_enable(void)
{
    lkl_external_futex_fast_enable(1);
    __atomic_or_fetch(&fast_alive, FA_FUTEX, __ATOMIC_SEQ_CST);
}

int
lkl_vec_fastfutex_enabled(void)
{
    return (__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) != 0;
}

int
lkl_vec_fast_enabled(void)
{
    return (__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME) != 0;
}

int
lkl_vec_fastident_enabled(void)
{
    return (__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT) != 0;
}

int
lkl_vec_fast_drained(void)
{
    unsigned i;

    __atomic_store_n(&fast_alive, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < VEC_CPU_SLOTS; i++)
        if (__atomic_load_n(&fast_cpus[i].inflight, __ATOMIC_SEQ_CST) != 0)
            return 0;
    return 1;
}

int
lkl_vec_fast_quiesce(lkl_u32 timeout_ms)
{
    lkl_u64 start = lkl_core_host_ops.time();

    __atomic_store_n(&fast_alive, 0, __ATOMIC_SEQ_CST);
    while (!lkl_vec_fast_drained()) {
        if ((lkl_core_host_ops.time() - start) / 1000000ull >= timeout_ms)
            return LKL_EBUSY;
        (void)VI->pause_sbt("lklfast", 4294967ll /* 1 ms */, 0, 0);
    }
    lkl_external_ident_enable(0);
    lkl_external_futex_fast_enable(0);
    return 0;
}

static void
fast_stats_sum(u64 *dst, const u64 *first, unsigned n)
{
    unsigned i, cpu;

    for (i = 0; i < n; i++) {
        dst[i] = 0;
        for (cpu = 0; cpu < VEC_CPU_SLOTS; cpu++)
            dst[i] += __atomic_load_n(first + cpu * (sizeof(struct fast_cpu) / sizeof(u64)) + i, __ATOMIC_RELAXED);
    }
}

void
lkl_vec_fast_stats_get(struct lkl_vec_fast_stats *out)
{
    fast_stats_sum((u64 *)out, (const u64 *)&fast_cpus[0].fst, sizeof(*out) / sizeof(u64));
}

void
lkl_vec_fastfutex_stats_get(struct lkl_vec_fastfutex_stats *out)
{
    fast_stats_sum((u64 *)out, (const u64 *)&fast_cpus[0].ffx, sizeof(*out) / sizeof(u64));
}

/* The ktask is quiet: nothing is pending that the ordinary entry would have to look at first. */
static inline int
fast_quiet(void *td, struct lkl_ktask *kt)
{
    return !lkl_host_is_dead() &&
           !__atomic_load_n(&kt->killed, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&kt->kick_pending, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&kt->in_entry, __ATOMIC_SEQ_CST) &&
           !vec_dying(td) && !vec_single_exit(td) && !vec_other_pending(td);
}

struct fast_out {
    u64 uptr;                   /* user destination, 0 = nothing to write */
    u32 len;
    u8 buf[16];
};

struct fast_ctx {
    void *task;
    u32 nr;
    u64 a0, a1;
    int ia32, time64;           /* i386 wire layout; time64 selects the 16-byte timespec */
    u32 cpu;                    /* getcpu: the caller's virtual CPU (read natively, before the kernel frame) */
    int why;                    /* 0 = answered; otherwise the refusal class */
    lkl_s64 ret;
    struct fast_out out[2];
};
#define WHY_OK       0
#define WHY_POLICY   1          /* Linux-side admission refused (bind or recheck) */
#define WHY_COMPUTE  2          /* the vDSO algorithm refuses (odd/changed seq, mode, unsupported clock, overflow) */
#define WHY_ARGS     3          /* NULL output of a call that needs one: Linux decides */

static void
put64(u8 *p, lkl_u64 v)
{
    unsigned i;

    for (i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void
put32(u8 *p, lkl_u32 v)
{
    unsigned i;

    for (i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void
fast_frame(void *arg)
{
    struct fast_ctx *c = arg;
    struct lkl_fast_bind b;
    struct fast_ts ts;
    lkl_s64 sec = 0, usec = 0;
    lkl_s32 minw = 0, dst = 0;
    lkl_u64 res = 0;

    c->why = WHY_POLICY;
    if (lkl_external_task_fast_bind(c->task, &b) != 0)
        return;
    c->why = WHY_COMPUTE;
    c->ret = 0;
    switch (c->nr) {
    case LKL_NR_CLOCK_GETTIME:
        if (c->a1 == 0) { c->why = WHY_ARGS; return; }
        if (fast_clock_gettime(b.vd, b.real, (lkl_s32)c->a0, &ts) != 0)
            return;
        if (c->ia32 && !c->time64 && ts.sec != (lkl_s32)ts.sec)
            return;
        c->out[0].uptr = c->a1; c->out[0].len = c->ia32 && !c->time64 ? 8 : 16;
        if (c->out[0].len == 8) {
            put32(c->out[0].buf, (lkl_u32)ts.sec); put32(c->out[0].buf + 4, (lkl_u32)ts.nsec);
        } else {
            put64(c->out[0].buf, (lkl_u64)ts.sec); put64(c->out[0].buf + 8, (lkl_u64)ts.nsec);
        }
        break;
    case LKL_NR_CLOCK_GETRES:
        if (fast_clock_getres(b.vd, b.real, b.low_res_nsec, (lkl_s32)c->a0, &res) != 0)
            return;
        if (c->a1 != 0) {
            c->out[0].uptr = c->a1; c->out[0].len = c->ia32 && !c->time64 ? 8 : 16;
            if (c->out[0].len == 8) {
                put32(c->out[0].buf, 0); put32(c->out[0].buf + 4, (lkl_u32)res);
            } else {
                put64(c->out[0].buf, 0); put64(c->out[0].buf + 8, res);
            }
        }
        break;
    case LKL_NR_GETTIMEOFDAY:
        if (c->a0 == 0 && c->a1 == 0)
            break;                              /* nothing to do: returns 0 */
        if (fast_gettimeofday(b.vd, b.real, c->a0 != 0, c->a1 != 0, &sec, &usec, &minw, &dst) != 0)
            return;
        if (c->a0 != 0) {
            if (c->ia32 && sec != (lkl_s32)sec)
                return;
            c->out[0].uptr = c->a0; c->out[0].len = c->ia32 ? 8 : 16;
            if (c->ia32) {
                put32(c->out[0].buf, (lkl_u32)sec); put32(c->out[0].buf + 4, (lkl_u32)usec);
            } else {
                put64(c->out[0].buf, (lkl_u64)sec); put64(c->out[0].buf + 8, (lkl_u64)usec);
            }
        }
        if (c->a1 != 0) {
            c->out[1].uptr = c->a1; c->out[1].len = 8;
            put32(c->out[1].buf, (lkl_u32)minw); put32(c->out[1].buf + 4, (lkl_u32)dst);
        }
        break;
    case LKL_NR_TIME:
        c->ret = fast_time(b.vd, b.real);
        if (c->ia32 && c->ret != (lkl_s32)c->ret)
            return;
        if (c->a0 != 0) {
            c->out[0].uptr = c->a0; c->out[0].len = c->ia32 ? 4 : 8;
            if (c->ia32)
                put32(c->out[0].buf, (lkl_u32)c->ret);
            else
                put64(c->out[0].buf, (lkl_u64)c->ret);
        }
        break;
    case LKL_NR_GETCPU:
        if (c->a0 != 0) { c->out[0].uptr = c->a0; c->out[0].len = 4; put32(c->out[0].buf, c->cpu); }
        if (c->a1 != 0) { c->out[1].uptr = c->a1; c->out[1].len = 4; put32(c->out[1].buf, b.vd[0].node); }
        break;
    default:
        return;
    }
    /* The linearization point: admission once more, after the clock was read and before anything is written. */
    c->why = WHY_POLICY;
    if (lkl_external_task_fast_recheck(c->task) != 0)
        return;
    c->why = WHY_OK;
}

static int
call_index(u32 nr)
{
    switch (nr) {
    case LKL_NR_GETTIMEOFDAY: return 0;
    case LKL_NR_TIME: return 1;
    case LKL_NR_CLOCK_GETTIME: return 2;
    case LKL_NR_CLOCK_GETRES: return 3;
    case LKL_NR_GETCPU: return 4;
    default: return -1;
    }
}

/* ---- the identity table (kernel side: ident_gate.h; proof: docs/KERNEL_LKL_KPI.md "Identity fast path") ---- */
static int
ident_index(u32 nr)
{
    switch (nr) {
    case LKL_NR_GETPID: return 0;
    case LKL_NR_GETTID: return 1;
    case LKL_NR_GETPPID: return 2;
    case LKL_NR_GETUID: return 3;
    case LKL_NR_GETEUID: return 4;
    case LKL_NR_GETGID: return 5;
    case LKL_NR_GETEGID: return 6;
    default: return -1;
    }
}

struct ident_ctx {
    void *task;
    u32 nr;
    int rc;                     /* FI_* */
    u64 ret;
};

static void
ident_frame(void *arg)
{
    struct ident_ctx *c = arg;

    c->rc = lkl_external_task_fast_ident(c->task, c->nr, &c->ret);
}

/*
 * One identity attempt.  Every refusal leaves the trapframe and the registers untouched and the ordinary Linux entry answers.  The
 * kernel call does the whole Linux-side work (admission, snapshot read, the gate recheck that linearizes the syscall, admission
 * again); what is left here is the native half: the ktask must be quiet before and after (a kick published during the attempt
 * refuses), and a hit may not skip charging user time (a due tick refuses: the ordinary entry notes and charges it).  There is no
 * copyout and no user memory involved, so nothing between the kernel's recheck and the register write can fault.
 */
static int
fast_ident(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs, int ii, u32 nr, int ia32)
{
    struct lkl_host_entry e;
    struct ident_ctx c;
    u32 *inflight;
    int r;

    if (ii < 0 || !(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT))
        return VF_NORMAL;
    if (!ia32 && regs->orig_rax >> 32)
        return VF_NORMAL;
    if (kt == NULL || kt->handle == NULL)
        return VF_NORMAL;
    inflight = fast_enter(td);
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT) || !fast_quiet(td, kt)) {  /* Dekker with quiesce, as above */
        fast_leave(inflight);
        FST(ident_refused);
        return VF_NORMAL;
    }
    if (vec_user_time_due(td, kt)) {
        fast_leave(inflight);
        FST(ident_refused);
        FST(ident_acct);
        return VF_NORMAL;
    }
    c.task = kt->handle;
    c.nr = nr;
    c.rc = FI_POLICY;
    c.ret = 0;
    r = lkl_host_entry_run(&e, ident_frame, &c);
    fast_leave(inflight);    /* the kernel structures are not touched again */
    if (r != LKL_HOST_ENTRY_NORMAL) {
        FST(ident_refused);
        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;
    }
    if (c.rc != FI_OK) {
        FST(ident_refused);
        switch (c.rc) {
        case FI_BUSY: FST(ident_busy); break;
        case FI_STALE: FST(ident_stale); break;
        case FI_ACCT: FST(ident_acct); break;
        default: FST(ident_policy); break;
        }
        return VF_NORMAL;
    }
    if (!fast_quiet(td, kt)) {                  /* a kick / signal / kill arrived during the attempt: the ordinary entry sees it first */
        FST(ident_refused);
        return VF_NORMAL;
    }
    regs->rax = c.ret;
    FST(ident_per_call[ii]);
    return VF_DONE;
}

/* ---- the private futex-wake table (kernel side: external_handles.inc lkl_external_task_fast_futex_wake; design and proof: docs/PS5_FUTEX_WAKE_FAST.md) ---- */
struct futex_ctx {
    void *task;
    unsigned long uaddr;
    int rc;                     /* FFX_* */
    int wait;                   /* 1: the wait gate (no bucket probe), 0: the wake gate */
    u64 ret;
};

static void
futex_frame(void *arg)
{
    struct futex_ctx *c = arg;

    if (c->wait)
        c->rc = lkl_external_task_fast_futex_wait(c->task, c->uaddr);
    else
        c->rc = lkl_external_task_fast_futex_wake(c->task, c->uaddr, &c->ret);
}

#define FFXS(f) __atomic_add_fetch(&fast_cpus[vec_cpu_slot(td)].ffx.f, 1, __ATOMIC_RELAXED)

#if defined(LKL_PF) && LKL_PF
#define PF_FAST_FUTEX(outcome) vec_pf_fast_futex_outcome(kt, outcome)
#else
#define PF_FAST_FUTEX(outcome) do { } while (0)
#endif

/*
 * The bounded spin of a thread that is about to sleep on a lock word.  Most guest locks are held for about a microsecond, a host sleep and its wake cost hundreds: the caller polls the word first.
 * It holds no CPU token and runs at the thread's own priority, so the holder can always take a token and be put on a CPU.  The spin ends
 *   - at once when the holder is known (the PI word names it, and so does a glibc mutex, whose owner is the third word) and is not on a CPU;
 *   - after SPIN_UNKNOWN polls when the holder is not known and guest threads wait for this CPU: one of them may be the holder.  It counts as a spin the word outlasts: with every CPU
 *     busy each wait would pay for those polls;
 *   - at a kick, a signal or a kill;
 *   - after SPIN_NS.  A word that outlasts the spin is a long wait (an event, a condition variable): the next 1, 3, 7 ... 63 waits on it sleep at once, until a spin succeeds again.
 * Returns 1 when the word changed (PI: when the lock is free), 0 when the caller has to sleep.
 */
#define SPIN_NS      20000ull
#define SPIN_PAUSES  8u
#define SPIN_UNKNOWN 4u                 /* more than one: a glibc mutex names no owner for some instructions after it is taken and before it is released */
#define SPIN_MISSES  6u                 /* 2^6 - 1 waits without a spin at most */
#define SPIN_WORDS   1024u
#define FUTEX_WAITERS_BIT 0x80000000u
#define FUTEX_TID_BITS    0x3fffffffu
static struct { u8 misses, skip; } spin_words[SPIN_WORDS];     /* by lock word; a hint, two words may share one */

static int
fast_futex_spin(void *td, struct lkl_ktask *kt, unsigned long uaddr, u32 expect, int pi)
{
    struct { u32 word, count, owner; } m = { 0, 0, 0 };                                       /* the start of a glibc pthread_mutex_t */
    const unsigned long len = !pi && (uaddr & 4095u) <= 4096u - sizeof(m) ? sizeof(m) : sizeof(m.word);
    const u32 slot = (u32)((((u64)uaddr ^ ((u64)(u32)kt->linux_tgid << 40)) * 0x9E3779B97F4A7C15ull) >> 54);
    u8 *misses = &spin_words[slot].misses, *skip = &spin_words[slot].skip;
    unsigned i, unknown = 0;
    u8 n = __atomic_load_n(skip, __ATOMIC_RELAXED);
    u64 start;

    if (n != 0) {
        __atomic_store_n(skip, (u8)(n - 1u), __ATOMIC_RELAXED);
        return 0;
    }
    start = lkl_core_host_ops.time();
    for (;;) {
        int running;

        if (VI->copyin((const void *)uaddr, &m, len) != 0 || !fast_quiet(td, kt))
            return 0;
        if (pi ? (m.word & FUTEX_TID_BITS) == 0 : m.word != expect) {
            if (__atomic_load_n(misses, __ATOMIC_RELAXED) != 0)
                __atomic_store_n(misses, 0, __ATOMIC_RELAXED);
            return 1;
        }
        if (pi) {
            if (m.word & FUTEX_WAITERS_BIT)         /* Linux hands the lock to the first of its sleepers: the word is never free */
                return 0;
            m.owner = m.word & FUTEX_TID_BITS;
        }
        running = m.owner != 0 ? vec_tid_running(kt, m.owner) : -1;
        if (running == 0)
            return 0;
        if (running > 0)
            unknown = 0;
        else if (++unknown >= SPIN_UNKNOWN && lkl_host_pri_hook != NULL && lkl_host_pri_hook(td, LKL_PRI_ROLE_QUEUED))
            break;
        if (lkl_core_host_ops.time() - start >= SPIN_NS)
            break;
        for (i = 0; i < SPIN_PAUSES; i++)
            __builtin_ia32_pause();
    }
    n = __atomic_load_n(misses, __ATOMIC_RELAXED);
    if (n < SPIN_MISSES)
        __atomic_store_n(misses, ++n, __ATOMIC_RELAXED);
    __atomic_store_n(skip, (u8)((1u << n) - 1u), __ATOMIC_RELAXED);
    return 0;
}

static int fast_futex_wait(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs, int ia32);
/*
 * futex(uaddr, op, val, ...) with op exactly FUTEX_WAKE_PRIVATE (0x81) or FUTEX_WAKE_BITSET_PRIVATE (0x8a, val3 != 0; the ordinary entry answers -EINVAL for 0): when the futex's hash
 * bucket has no waiter the answer is 0 and nothing else happens in the kernel.  Everything else (shared futexes, other ops, FUTEX_CLOCK_REALTIME, REQUEUE, WAKE_OP, PI, a bucket with a
 * waiter, any policy) is the ordinary entry's.  No user memory is touched; the structure of the attempt is the identity path's (inflight / quiet / entry frame / quiet again).
 */
static int
fast_futex(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs, int ia32)
{
    struct lkl_host_entry e;
    struct futex_ctx c;
    u32 *inflight;
    int r;
    u64 op = ia32 ? (u32)regs->rcx : regs->rsi;
    u32 bitset = ia32 ? (u32)regs->rbp : (u32)regs->r9;

    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX))
        return VF_NORMAL;
    if (kt == NULL || kt->handle == NULL || (!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))
        return VF_NORMAL;
    if ((op & ~0x80ull) == 0 || ((op & ~0x80ull) == 9 && bitset != 0))      /* FUTEX_WAIT, FUTEX_WAIT_BITSET, private or shared */
        return fast_futex_wait(td, kt, regs, ia32);
    if ((op & ~0x80ull) == 6 || (op & ~0x80ull) == 13) {    /* FUTEX_LOCK_PI, FUTEX_LOCK_PI2: Linux takes the lock, without a sleep when it is free by then */
        if (fast_quiet(td, kt))
            (void)fast_futex_spin(td, kt, ia32 ? (unsigned long)(u32)regs->rbx : (unsigned long)regs->rdi, 0, 1);
        return VF_NORMAL;
    }
    if (!(op == 0x81 || (op == 0x8a && bitset != 0)))
        return VF_NORMAL;
    FFXS(attempts);
    inflight = fast_enter(td);
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */
        fast_leave(inflight);
        FFXS(refused);
        PF_FAST_FUTEX(5);
        return VF_NORMAL;
    }
    if (vec_user_time_due(td, kt)) {
        fast_leave(inflight);
        FFXS(refused);
        FFXS(acct);
        PF_FAST_FUTEX(3);
        return VF_NORMAL;
    }
    c.task = kt->handle;
    c.uaddr = ia32 ? (unsigned long)(u32)regs->rbx : (unsigned long)regs->rdi;
    c.rc = FFX_POLICY;
    c.wait = 0;
    c.ret = 0;
    r = lkl_host_entry_run(&e, futex_frame, &c);
    fast_leave(inflight);    /* the kernel structures are not touched again */
    if (r != LKL_HOST_ENTRY_NORMAL) {
        FFXS(refused);
        PF_FAST_FUTEX(6);
        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;
    }
    if (c.rc != FFX_OK) {
        FFXS(refused);
        switch (c.rc) {
        case FFX_NONEMPTY: FFXS(nonempty); break;
        case FFX_ACCT: FFXS(acct); break;
        case FFX_ARGS: FFXS(args); break;
        default: FFXS(policy); break;
        }
        PF_FAST_FUTEX(c.rc == FFX_NONEMPTY ? 2 : c.rc == FFX_ACCT ? 3 :
                      c.rc == FFX_ARGS ? 4 : 1);
        return VF_NORMAL;
    }
    if (!fast_quiet(td, kt)) {                  /* a kick / signal / kill arrived during the attempt: the ordinary entry sees it first */
        FFXS(refused);
        PF_FAST_FUTEX(5);
        return VF_NORMAL;
    }
    if (vec_user_time_due(td, kt)) {
        FFXS(refused);
        FFXS(acct);
        PF_FAST_FUTEX(3);
        return VF_NORMAL;
    }
    regs->rax = c.ret;
    FFXS(hits);
    if (op == 0x8a)
        FFXS(bitset_hits);
    PF_FAST_FUTEX(0);
    return VF_DONE;
}
#undef PF_FAST_FUTEX

/* The timeout of a wait, checked as Linux checks it before it looks at the word.  0: Linux answers.  *brief: a relative timeout shorter than the spin. */
static int
futex_timeout_ok(unsigned long uptr, int ia32, int relative, int *brief)
{
    long long ts[2];
    s32 ts32[2];

    if (ia32) {
        if (VI->copyin((const void *)uptr, ts32, sizeof(ts32)) != 0)
            return 0;
        ts[0] = ts32[0];
        ts[1] = ts32[1];
    } else if (VI->copyin((const void *)uptr, ts, sizeof(ts)) != 0) {
        return 0;
    }
    *brief = relative && ts[0] == 0 && (u64)ts[1] < SPIN_NS;
    return ts[0] >= 0 && (u64)ts[1] < 1000000000ull;
}

/*
 * futex(uaddr, op, val, timeout, ...) with op FUTEX_WAIT or FUTEX_WAIT_BITSET (val3 != 0), private or shared: when the aligned word differs from val, now or during the bounded spin
 * (fast_futex_spin), the answer is -EAGAIN (what futex_wait_setup() returns after queueing and reading the word), given without the lease, the queue or a sleep.  The word is read with the
 * task's own copyin; a word that stays equal, a fault, a bad timeout, another op, an unaligned or out-of-range address and every gate refusal are the ordinary entry's.  A wake that follows the
 * change finds no waiter and the caller has been told the word changed, so no wakeup is lost (docs/PS5_FUTEX_WAKE_FAST.md).
 */
static int
fast_futex_wait(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs, int ia32)
{
    struct lkl_host_entry e;
    struct futex_ctx c;
    u32 word, *inflight;
    int r, brief = 0;
    const u32 expect = (u32)regs->rdx;
    const unsigned long timeout = ia32 ? (unsigned long)(u32)regs->rsi : (unsigned long)regs->r10;
    const int relative = ((ia32 ? (u32)regs->rcx : (u32)regs->rsi) & 0x7fu) == 0;     /* FUTEX_WAIT; the time of FUTEX_WAIT_BITSET is absolute */

    FFXS(wait_attempts);
    inflight = fast_enter(td);
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */
        fast_leave(inflight);
        FFXS(wait_refused);
        return VF_NORMAL;
    }
    if (vec_user_time_due(td, kt)) {
        fast_leave(inflight);
        FFXS(wait_refused);
        return VF_NORMAL;
    }
    c.task = kt->handle;
    c.uaddr = ia32 ? (unsigned long)(u32)regs->rbx : (unsigned long)regs->rdi;
    c.rc = FFX_POLICY;
    c.wait = 1;
    c.ret = 0;
    r = lkl_host_entry_run(&e, futex_frame, &c);
    fast_leave(inflight);    /* the kernel structures are not touched again */
    if (r != LKL_HOST_ENTRY_NORMAL) {
        FFXS(wait_refused);
        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;
    }
    if (c.rc != FFX_OK) {
        FFXS(wait_refused);
        return VF_NORMAL;
    }
    if ((timeout != 0 && !futex_timeout_ok(timeout, ia32, relative, &brief)) ||
        VI->copyin((const void *)c.uaddr, &word, sizeof(word)) != 0) {     /* unmapped or unreadable: the ordinary entry answers -EFAULT (or maps the page) */
        FFXS(wait_fault);
        return VF_NORMAL;
    }
    if (word == expect && (brief || !fast_futex_spin(td, kt, c.uaddr, expect, 0))) {     /* the caller will sleep: the ordinary entry queues it */
        FFXS(wait_equal);
        return VF_NORMAL;
    }
    if (!fast_quiet(td, kt) || vec_user_time_due(td, kt)) {      /* a kick / signal / kill arrived, or native time is due: the ordinary entry sees it first */
        FFXS(wait_refused);
        return VF_NORMAL;
    }
    regs->rax = ia32 ? (u64)(u32)-11 : (u64)(long long)-11;     /* -EAGAIN */
    FFXS(wait_hits);
    return VF_DONE;
}

/*
 * sched_yield(): when no other task is runnable on the endpoint's runqueue the call changes nothing and returns 0 (do_sched_yield / yield_task_*: a lone task keeps the CPU), so the answer is 0
 * without the lease.  Mesa's vn_relax spins up to 255 sched_yield per ring wait; each took the full entry (~5.6 k cycles).  The kernel gate (lkl_external_task_fast_yield) is the futex tables' leaf (knob,
 * bound owner, native/Linux quiet, no uncharged native time) plus: not a deadline task (yield_task_dl sleeps until the next period even when alone) and the endpoint's runqueue has nothing runnable
 * but the idle carrier (lkl_sched_rq_busy, the test the lease's own fast path makes lock-free).  Every other case is the ordinary entry's.  Enabled with the futex table (LKL_BOOT_F_FASTFUTEX).
 */
struct yield_ctx {
    void *task;
    int rc;                     /* FFX_* */
};

static void
yield_frame(void *arg)
{
    struct yield_ctx *c = arg;

    c->rc = lkl_external_task_fast_yield(c->task);
}

static int
fast_yield(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs, int ia32)
{
    struct lkl_host_entry e;
    struct yield_ctx c;
    u32 *inflight;
    int r;

    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX))
        return VF_NORMAL;
    if (kt == NULL || kt->handle == NULL || (!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))
        return VF_NORMAL;
    FFXS(yield_attempts);
    inflight = fast_enter(td);
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */
        fast_leave(inflight);
        FFXS(yield_refused);
        return VF_NORMAL;
    }
    if (vec_user_time_due(td, kt)) {
        fast_leave(inflight);
        FFXS(yield_refused);
        return VF_NORMAL;
    }
    c.task = kt->handle;
    c.rc = FFX_POLICY;
    r = lkl_host_entry_run(&e, yield_frame, &c);
    fast_leave(inflight);    /* the kernel structures are not touched again */
    if (r != LKL_HOST_ENTRY_NORMAL) {
        FFXS(yield_refused);
        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;
    }
    if (c.rc != FFX_OK) {
        if (c.rc == FFX_BUSY)
            FFXS(yield_busy);
        else
            FFXS(yield_refused);
        return VF_NORMAL;
    }
    if (!fast_quiet(td, kt) || vec_user_time_due(td, kt)) {      /* a kick / signal / kill arrived, or native time is due: the ordinary entry sees it first */
        FFXS(yield_refused);
        return VF_NORMAL;
    }
    regs->rax = 0;
    FFXS(yield_hits);
    if (lkl_host_pri_hook != NULL)                      /* the guest runqueue had nobody: other guest threads wait on the host's, which only the host's policy can yield to */
        (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_YIELD);
    return VF_DONE;
}


static int
fast_try_abi(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs,
             u32 nr, int ia32, int time64)
{
    struct lkl_host_entry e;
    struct fast_ctx c;
    int idx = call_index(nr), i, r;
    u32 *inflight;

    if (kt != NULL && kt->direct_only && regs->rip - kt->direct_start >= kt->direct_len)
        return VF_NORMAL;                       /* Linux's syscall user dispatch decides */
    if (idx < 0) {
        if (nr == LKL_NR_FUTEX)
            return fast_futex(td, kt, regs, ia32);
        if (nr == LKL_NR_SCHED_YIELD)
            return fast_yield(td, kt, regs, ia32);
        return fast_ident(td, kt, regs, ident_index(nr), nr, ia32);
    }
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME))
        return VF_NORMAL;
    if (!ia32 && regs->orig_rax >> 32)
        return VF_NORMAL;
    if (kt == NULL || kt->handle == NULL)
        return VF_NORMAL;
    inflight = fast_enter(td);
    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME) || !fast_quiet(td, kt)) {
        fast_leave(inflight);
        FST(refused);
        return VF_NORMAL;
    }
    c.task = kt->handle;
    c.nr = nr;
    c.ia32 = ia32;
    c.time64 = time64;
    c.a0 = ia32 ? (u32)regs->rbx : regs->rdi;
    c.a1 = ia32 ? (u32)regs->rcx : regs->rsi;
    c.cpu = nr == LKL_NR_GETCPU ? lkl_vec_host_vcpu(td) : 0;
    c.why = WHY_COMPUTE;
    c.ret = 0;
    for (i = 0; i < 2; i++) {
        c.out[i].uptr = 0;
        c.out[i].len = 0;
    }
    r = lkl_host_entry_run(&e, fast_frame, &c);
    fast_leave(inflight);
    if (r != LKL_HOST_ENTRY_NORMAL) {
        FST(refused);
        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;
    }
    if (c.why != WHY_OK) {
        FST(refused);
        if (c.why == WHY_POLICY)
            FST(refused_policy);
        return VF_NORMAL;
    }
    if (!fast_quiet(td, kt)) {
        FST(refused);
        return VF_NORMAL;
    }
    for (i = 0; i < 2; i++) {
        if (c.out[i].len != 0 && VI->copyout(c.out[i].buf, (void *)(unsigned long)c.out[i].uptr, c.out[i].len) != 0) {
            FST(refused);
            FST(refused_fault);
            return VF_NORMAL;
        }
    }
    vec_note_user_time(td, kt);
    regs->rax = (u64)c.ret;
    FST(hits);
    FST(per_call[idx]);
    return VF_DONE;
}

int
vec_fast_try(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs)
{
    return fast_try_abi(td, kt, regs, (u32)regs->orig_rax, 0, 0);
}

int
vec_fast_try_ia32(void *td, struct lkl_ktask *kt, struct lkl_vec_regs *regs)
{
    u32 nr;
    int time64 = 0;

    switch ((u32)regs->orig_rax) {
    case LKL_IA32_NR_CLOCK_GETTIME64: time64 = 1; /* fall through */
    case LKL_IA32_NR_CLOCK_GETTIME: nr = LKL_NR_CLOCK_GETTIME; break;
    case LKL_IA32_NR_CLOCK_GETRES64: time64 = 1; /* fall through */
    case LKL_IA32_NR_CLOCK_GETRES: nr = LKL_NR_CLOCK_GETRES; break;
    case LKL_IA32_NR_GETTIMEOFDAY: nr = LKL_NR_GETTIMEOFDAY; break;
    case LKL_IA32_NR_TIME: nr = LKL_NR_TIME; break;
    case LKL_IA32_NR_GETCPU: nr = LKL_NR_GETCPU; break;
    case LKL_IA32_NR_GETPID: nr = LKL_NR_GETPID; break;
    case LKL_IA32_NR_GETTID: nr = LKL_NR_GETTID; break;
    case LKL_IA32_NR_GETPPID: nr = LKL_NR_GETPPID; break;
    case LKL_IA32_NR_GETUID: nr = LKL_NR_GETUID; break;
    case LKL_IA32_NR_GETEUID: nr = LKL_NR_GETEUID; break;
    case LKL_IA32_NR_GETGID: nr = LKL_NR_GETGID; break;
    case LKL_IA32_NR_GETEGID: nr = LKL_NR_GETEGID; break;
    case LKL_IA32_NR_FUTEX: nr = LKL_NR_FUTEX; break;
    case LKL_IA32_NR_SCHED_YIELD: nr = LKL_NR_SCHED_YIELD; break;
    default: return VF_NORMAL;
    }
    return fast_try_abi(td, kt, regs, nr, 1, time64);
}
