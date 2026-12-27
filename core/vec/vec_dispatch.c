/*
 * vec_dispatch.c - lkl_dispatch (the single sysent entry) and the shared "enter Linux" machinery used by
 * the syscall, page-fault, exception and kick routes (plan 3.2-3.4, 4.4, 5).
 *
 * Every route does the same: build the register image from the trapframe, run the ext_user call on the
 * task's LKL stack inside a host entry frame (lkl_host_entry_run arms pcb_onfault and the DEAD unwind),
 * then apply the result: resume, lifecycle action, or leave.  DEAD (a core bug, a contained kernel
 * fault) sends the thread to exit1(SIGKILL) (plan 5 item 4).
 */
#include "vec_internal.h"
#include "lkl_target.h"
#include "ext_user_if.h"
#include "vec_fast.h"
#include "vec_trace.h"
#include "vec_perf_layout.h"
#include "vec_wrec.h"
#include "lkl_host.h"
#include "lkl_prof.h"
#include <asm/lkl_vdso32_bridge.h>

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, desc) name = value,
#include "lkl_pf_kinds_sys.h"
#undef PF_KIND
};
struct vec_pf_user {
    u64 t0, t1, user_ns, rip;
    u32 tid, btid;
};

struct vec_pf_call {
    struct lkl_pf_sys_stages stages;
    struct vec_pf_user user;
    u64 enter, call_enter, ext_end, args[3];
    u32 nr, tid, flags;
    int done, has_args;
};

struct vec_pf_result {
    u64 enter, vec_exit, result;
    u32 tid, nr, flags, native_pre;
};

void vec_pf_trace_syscall(u32 tid, u64 enter, u64 end, u32 nr, u64 result,
                          u32 flags, u32 pre, u32 post);
void vec_pf_fetch(void *td);
void vec_pf_retval(void *td);
void vec_pf_fast_futex_outcome(struct lkl_ktask *kt, u32 outcome);
long lkl_ext_user_syscall_pf(void *task, struct lkl_vec_regs *regs, struct lkl_pf_sys_stages *pf);
struct vec_run;
static long vec_pf_guest_syscall(struct vec_run *r);
extern long lkl_ext_user_page_fault_pf(void *task, u64 address, u32 error_code,
                                      struct lkl_vec_regs *regs, struct lkl_pf_fault *pf);
#endif

int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg);      /* core/entry/fault.c */

struct lkl_vec_stats vec_stats;
/* vec_stats.syscalls, per host CPU: the one counter every call adds to. */
static struct { u64 n; } __attribute__((aligned(64))) vec_syscalls[VEC_CPU_SLOTS];

/* ---- LKL_BOOT_F_PERF: phase timing (counters only) ------------------------------------------------ */
static inline u64 perf_tsc(void)
{
    u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static u32 perf_enabled;
static struct lkl_vec_sysstats sysst;           /* per-syscall timing (lkl_vec.h) */

/* ---- the per-thread wait recorder (vec_wrec.h; printed by core/entry/wrec.c from the wake watchdog) ----------------------------------- */
#if LKL_PROFILING
static struct lkl_wrec_table wrec_tab;

lkl_u32
lkl_vec_wrec_read(lkl_u32 slot, struct lkl_wrec *out)
{
    const struct lkl_wrec *w;

    if (slot >= LKL_WREC_SLOTS)
        return 0;
    w = &wrec_tab.slot[slot];
    if (__atomic_load_n(&w->owner, __ATOMIC_ACQUIRE) == 0)
        return 0;
    wrec_copy(out, w, sizeof(*w));
    return out->owner != 0;
}

lkl_u32
lkl_vec_wrec_slow_read(lkl_u64 from, struct lkl_wrec_slow *out, lkl_u32 max, lkl_u64 *next, lkl_u64 *lost)
{
    lkl_u64 n = __atomic_load_n(&wrec_tab.slow_n, __ATOMIC_ACQUIRE), i;
    lkl_u32 count;

    *lost = 0;
    if (from > n)
        from = n;
    if (n - from > LKL_WREC_SLOW_RING) {
        *lost = n - from - LKL_WREC_SLOW_RING;
        from = n - LKL_WREC_SLOW_RING;
    }
    count = (lkl_u32)(n - from < max ? n - from : max);
    for (i = 0; i < count; i++)
        wrec_copy(&out[i], &wrec_tab.ring[(from + i) % LKL_WREC_SLOW_RING], sizeof(out[i]));
    *next = from + count;
    return count;
}

void
lkl_vec_wrec_stats(lkl_u64 *claims, lkl_u64 *evicts, lkl_u64 *slow_n)
{
    *claims = __atomic_load_n(&wrec_tab.claims, __ATOMIC_RELAXED);
    *evicts = __atomic_load_n(&wrec_tab.evicts, __ATOMIC_RELAXED);
    *slow_n = __atomic_load_n(&wrec_tab.slow_n, __ATOMIC_RELAXED);
}

void
lkl_vec_wrec_clear(void)
{
    volatile lkl_u64 *d = (volatile lkl_u64 *)&wrec_tab;
    unsigned i;

    for (i = 0; i < sizeof(wrec_tab) / sizeof(lkl_u64); i++)
        d[i] = 0;
}
#endif
static struct vec_perf_counters perf;
static u64 fault_perf[4];      /* native fault entries (VC_PFAULT/VC_FAULT): calls, PRE, EXT, POST cycle sums */

void
lkl_vec_perf_enable(unsigned int flags)
{
    if (flags & LKL_VEC_PERF_DETAIL) {
        u64 *p = (u64 *)&perf;
        unsigned i;

        for (i = 0; i < sizeof(perf) / sizeof(u64); i++)
            __atomic_store_n(&p[i], 0, __ATOMIC_RELAXED);
    }
    if (flags & LKL_VEC_PERF_FAULT) {
        unsigned i;

        for (i = 0; i < 4; i++)
            __atomic_store_n(&fault_perf[i], 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&perf_enabled, flags, __ATOMIC_RELEASE);
}

/* ---- per-stage latency histograms of the microbenchmark thread (lkl_vec.h struct lkl_vec_sclat) ---- */
static struct lkl_vec_sclat sclat_h;
static u32 sclat_on;

void
lkl_vec_sclat_enable(int on)
{
    __atomic_store_n(&sclat_on, on != 0, __ATOMIC_RELAXED);
}

static unsigned
sclat_bucket(u64 v)
{
    unsigned msb, b;

    if (v < 4)
        return (unsigned)v;
    msb = 63u - (unsigned)__builtin_clzll(v);
    b = (msb - 1u) * 4u + (unsigned)((v >> (msb - 2u)) & 3u);
    return b < LKL_VEC_SCLAT_BUCKETS ? b : LKL_VEC_SCLAT_BUCKETS - 1u;
}

lkl_u64
lkl_vec_sclat_bucket_mid(lkl_u32 b)
{
    unsigned msb;
    u64 base, w;

    if (b < 4)
        return b;
    msb = b / 4u + 1u;
    w = 1ull << (msb - 2u);
    base = (1ull << msb) + (u64)(b % 4u) * w;
    return base + w / 2;
}

void
lkl_vec_sclat_take(struct lkl_vec_sclat *out)
{
    u32 *src = (u32 *)&sclat_h;
    u32 *dst = (u32 *)out;
    unsigned i;

    for (i = 0; i < sizeof(sclat_h) / sizeof(u32); i++)
        dst[i] = __atomic_exchange_n(&src[i], 0, __ATOMIC_RELAXED);
}

void
lkl_vec_sysstats_get(struct lkl_vec_sysstats *out)
{
    const u64 *src = (const u64 *)&sysst;
    u64 *dst = (u64 *)out;
    unsigned i;

    for (i = 0; i < sizeof(sysst) / sizeof(u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}

static void
sys_max(u64 *m, u64 v)
{
    u64 o = __atomic_load_n(m, __ATOMIC_RELAXED);

    while (v > o && !__atomic_compare_exchange_n(m, &o, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

/* One finished entry into the per-syscall table; wait/linux are the kernel's own lease stamps (0 when unavailable). */
static void
sys_record(const struct vec_call *c, u64 wall, u64 wait, u64 lin, u64 ext, u64 t3, u64 held_ns, int have_held)
{
    unsigned row = c->kind == VC_SYSCALL ? (c->regs.orig_rax < 512 ? (unsigned)c->regs.orig_rax : 512u) :
                   (c->kind == VC_PFAULT || c->kind == VC_FAULT) ? 513u : 514u;
    struct lkl_vec_sysrow *r = &sysst.row[row];

    __atomic_fetch_add(&r->n, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&r->wall, wall, __ATOMIC_RELAXED);
    __atomic_fetch_add(&r->wait, wait, __ATOMIC_RELAXED);
    __atomic_fetch_add(&r->linux_c, lin, __ATOMIC_RELAXED);
    if (have_held) {
        __atomic_fetch_add(&r->held_n, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&r->held_ns, held_ns, __ATOMIC_RELAXED);
        __atomic_fetch_add(&r->linux_held, lin, __ATOMIC_RELAXED);    /* the in-Linux cycles of exactly the entries whose held time is known */
        sys_max(&r->held_max_ns, held_ns);
    }
    sys_max(&r->wall_max, wall);
    sys_max(&r->wait_max, wait);
    sys_max(&r->linux_max, lin);
    if (wall >= LKL_VEC_SLOW_TSC) {
        u64 i = __atomic_fetch_add(&sysst.slow_n, 1, __ATOMIC_RELAXED);
        struct lkl_vec_slow *s = &sysst.slow[i % LKL_VEC_SLOW_RING];

        __atomic_fetch_add(&r->slow, 1, __ATOMIC_RELAXED);
        s->tsc = t3; s->wall = wall; s->wait = wait; s->linux_c = lin; s->ext = ext; s->pre_post = wall > ext ? wall - ext : 0;
        s->row = row; s->kind = (lkl_u32)c->kind;
    }
}

void
lkl_vec_fault_perf_get(lkl_u64 *calls, lkl_u64 *pre, lkl_u64 *ext, lkl_u64 *post)
{
    *calls = __atomic_load_n(&fault_perf[0], __ATOMIC_RELAXED);
    *pre = __atomic_load_n(&fault_perf[1], __ATOMIC_RELAXED);
    *ext = __atomic_load_n(&fault_perf[2], __ATOMIC_RELAXED);
    *post = __atomic_load_n(&fault_perf[3], __ATOMIC_RELAXED);
}

int
lkl_vec_perf_on(void)
{
    return (__atomic_load_n(&perf_enabled, __ATOMIC_RELAXED) & LKL_VEC_PERF_DETAIL) != 0;
}

static void
perf_add(unsigned phase, u64 cycles)
{
    unsigned b = cycles ? 64u - (unsigned)__builtin_clzll(cycles) : 0u;
    u64 m = __atomic_load_n(&perf.max[phase], __ATOMIC_RELAXED);

    if (b >= LKL_PERF_HIST)
        b = LKL_PERF_HIST - 1;
    __atomic_fetch_add(&perf.sum[phase], cycles, __ATOMIC_RELAXED);
    __atomic_fetch_add(&perf.hist[phase][b], 1, __ATOMIC_RELAXED);
    while (cycles > m && !__atomic_compare_exchange_n(&perf.max[phase], &m, cycles, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

void
lkl_vec_perf_get(struct lkl_snap_perf *out)
{
    const u64 *src = (const u64 *)&perf;
    u64 *dst = (u64 *)&out->entries;
    unsigned i;

    /* entries[], phase_sum[], phase_max[], phase_hist[][] are laid out in the same order in lkl_snap_perf */
    _Static_assert(sizeof(perf) == sizeof(((struct lkl_snap_perf *)0)->entries) + sizeof(((struct lkl_snap_perf *)0)->phase_sum) +
                   sizeof(((struct lkl_snap_perf *)0)->phase_max) + sizeof(((struct lkl_snap_perf *)0)->phase_hist), "perf layout");
    for (i = 0; i < sizeof(perf) / sizeof(u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    out->flags |= lkl_vec_perf_on() ? LKL_PERF_F_ON : 0;
}
const struct lkl_vec_ops *vec_ops;

void
lkl_vec_set_ops(const struct lkl_vec_ops *ops)
{
    vec_ops = ops;
}

void
lkl_vec_stats_get(struct lkl_vec_stats *out)
{
    const u64 *src = (const u64 *)&vec_stats;
    u64 *dst = (u64 *)out;
    unsigned i;

    for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    for (i = 0; i < VEC_CPU_SLOTS; i++)
        out->syscalls += __atomic_load_n(&vec_syscalls[i].n, __ATOMIC_RELAXED);
}

/* ---- running the ext_user call ----------------------------------------------------------------- */

struct vec_run {
    struct vec_call *c;
    struct lkl_ktask *kt;
    u64 t1, t2;                         /* LKL_BOOT_F_PERF: TSC before / after the ext_user call (0 = perf off) */
};

static int
vec_stack_fn(void *arg)
{
    struct vec_run *r = arg;
    struct vec_call *c = r->c;
    void *task = r->kt->handle;

    if (c->t0)
        r->t1 = perf_tsc();
    lkl_prof(LKL_PROF_LINUX_BEGIN, (u64)(unsigned long)r->kt, c->kind);
    switch (c->kind) {
    case VC_SYSCALL:
#if defined(LKL_PF) && LKL_PF
        c->action = vec_pf_guest_syscall(r);
#else
        c->action = lkl_ext_user_syscall(task, &c->regs);
#endif
        break;
    case VC_PFAULT:
#if defined(LKL_PF) && LKL_PF
        if (c->pf_fault) {
            c->action = lkl_ext_user_page_fault_pf(task, c->address, c->error_code,
                                                   &c->regs, c->pf_fault);
            break;
        }
#endif
        c->action = lkl_ext_user_page_fault(task, c->address, c->error_code, &c->regs);
        break;
    case VC_FAULT:
        c->action = lkl_ext_user_fault(task, c->signal, c->code, c->address, c->trap_number, c->error_code, &c->regs);
        break;
    case VC_SEGEMU:
        c->action = lkl_ext_user_segemu(task, &c->segemu, &c->regs);
        break;
    case VC_VFORK: {
        /* The clone syscall already returned the child's pid in regs.rax (the parent did not sleep in kernel_clone: the wait is
         * deferred to here); hold the parent's user code until the child's exec/exit.  A fatal signal ends the wait: resume,
         * the parent dies at exit-to-user like kernel_clone's killable wait. */
        int wr = lkl_ext_user_vfork_wait(task);

        if (wr != 0 && wr != -4 /* EINTR: fatal signal */ && wr != -22 /* nothing pending */)
            VEC_STAT(ext_errors);                       /* unbound/busy: a core bug, visible in SNAPSHOT core vec_ext_errors */
        c->action = lkl_ext_user_resume(task, &c->regs);
        break;
    }
    default:
        c->action = lkl_ext_user_resume(task, &c->regs);
        break;
    }
    if (r->t1)
        r->t2 = perf_tsc();
    lkl_prof(LKL_PROF_LINUX_END, (u64)(unsigned long)r->kt, c->kind);
    return 0;
}

static void
vec_entry_fn(void *arg)
{
    struct vec_run *r = arg;

    lkl_host_stack_set((unsigned long)r->kt->stack_base, (unsigned long)r->kt->stack_size);
    (void)lkl_call_on_stack((void *)(unsigned long)(r->kt->stack_base + r->kt->stack_size), vec_stack_fn, r);
    lkl_host_stack_set(0, 0);
}

struct vec_frame {
    struct lkl_ktask *kt;
    int (*fn)(void *);
    void *arg;
};

static void
vec_frame_entry(void *arg)
{
    struct vec_frame *f = arg;

    lkl_host_stack_set((unsigned long)f->kt->stack_base, (unsigned long)f->kt->stack_size);
    (void)lkl_call_on_stack((void *)(unsigned long)(f->kt->stack_base + f->kt->stack_size), f->fn, f->arg);
    lkl_host_stack_set(0, 0);
}

/* ---- endpoint ktask registry ------------------------------------------------------------------------------------- */

#define KT_BITS   14u                                   /* log2(KT_SLOTS): the table size is DERIVED from it, so it is a power of two by construction */
#define KT_SLOTS  (1u << KT_BITS)                       /* 16384; a power of two; open addressing with 128 probes stays reliable up to ~50% load: 8192 endpoint tasks.  The kernel's thread cap
                                                         * (lkl_thread_cap) must stay below that; each endpoint costs ~150 KiB of wired memory (128 KiB LKL stack + kernel stack), which bounds it first */
#define KT_PROBES 128u
#define KT_TOMB   ((struct lkl_ktask *)1)
static struct kt_slot {
    struct lkl_ktask *kt;
    u32 tid;
    u32 wrec;                                           /* 1 + the index of the thread's wait record (vec_wrec.h), 0 = none: lets unregister free it without dereferencing the ktask */
    u64 id;                                             /* its entry in tid_table (tid_id), 0 = none: likewise */
#if defined(LKL_PF) && LKL_PF
    /* Only the owning native thread touches these while the endpoint is live. */
    struct vec_pf_call *pf_call;
    struct vec_pf_result pf_done;
    u64 pf_fetch, pf_user;
    struct vec_pf_user pf_user_pending;
    u32 pf_bundle_seq;
    u32 pf_uticks;
#endif
} kt_table[KT_SLOTS];                                   /* pointer and published TID, read atomically */

/* The host thread of a Linux thread, by its tid (vec_tid_running).  One entry per hash value: a later thread takes the place of an earlier one, which is then not known. */
#define TID_SLOTS 4096u
static struct tid_slot {
    u64 id;                                             /* tgid << 32 | tid, 0 = none */
    void *td;
} tid_table[TID_SLOTS];

static u64
tid_id(const struct lkl_ktask *kt, u32 tid)
{
    return (u64)(u32)kt->linux_tgid << 32 | tid;
}

/* The state is read without a lock on the thread: FreeBSD never unmaps a struct thread (its zone is UMA_ZONE_NOFREE, which its own adaptive mutexes rely on), so a thread that has just
 * exited costs a wrong answer at worst. */
int
vec_tid_running(const struct lkl_ktask *kt, u32 tid)
{
    const struct tid_slot *s = &tid_table[tid % TID_SLOTS];
    void *td;

    if (__atomic_load_n(&s->id, __ATOMIC_ACQUIRE) != tid_id(kt, tid) || (td = __atomic_load_n(&s->td, __ATOMIC_RELAXED)) == NULL)
        return -1;
    return __atomic_load_n(&FLD32(td, VK->thread_td_state), __ATOMIC_RELAXED) == (u32)LKL_TARGET_TDS_RUNNING;
}

static unsigned
kt_hash(const struct lkl_ktask *kt)
{
    return (unsigned)((((u64)(unsigned long)kt >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - KT_BITS)) & (KT_SLOTS - 1u);   /* Fibonacci hashing: the TOP KT_BITS bits */
}

int
lkl_vec_ktask_register(struct lkl_ktask *kt)
{
    unsigned i, h;

    if (kt == NULL)
        return -1;
    h = kt_hash(kt);
    for (i = 0; i < KT_PROBES; i++) {
        struct lkl_ktask **slot = &kt_table[(h + i) & (KT_SLOTS - 1u)].kt;
        struct lkl_ktask *cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);

        if (cur == kt)
            return -1;
        if ((cur == NULL || cur == KT_TOMB) &&
            __atomic_compare_exchange_n(slot, &cur, kt, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
    }
    return -1;
}

static struct kt_slot *
kt_find(const struct lkl_ktask *kt)
{
    unsigned i, h = kt_hash(kt);

    for (i = 0; i < KT_PROBES; i++) {
        struct kt_slot *slot = &kt_table[(h + i) & (KT_SLOTS - 1u)];
        struct lkl_ktask *cur = __atomic_load_n(&slot->kt, __ATOMIC_ACQUIRE);

        if (cur == NULL)
            return NULL;
        if (cur == kt)
            return slot;
    }
    return NULL;
}

void
lkl_vec_ktask_set_native(struct lkl_ktask *kt, void *td, void *proc)
{
    struct kt_slot *slot = kt_find(kt);

    kt->native.td = td;
    kt->native.tid = FLD32(td, VK->thread_td_tid);
    kt->native.pid = (s32)FLD32(proc, VK->proc_p_pid);
    kt->native.cookie = kt;
    if (slot != NULL && kt->linux_tid > 0) {
        struct tid_slot *s = &tid_table[(u32)kt->linux_tid % TID_SLOTS];

        slot->id = tid_id(kt, (u32)kt->linux_tid);
        __atomic_store_n(&s->id, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->td, td, __ATOMIC_RELEASE);
        __atomic_store_n(&s->id, slot->id, __ATOMIC_RELEASE);
    }
    if (slot != NULL) {
#if defined(LKL_PF) && LKL_PF
        slot->pf_call = NULL;
        slot->pf_done.vec_exit = slot->pf_fetch = slot->pf_user = 0;
        slot->pf_user_pending.t0 = 0;
        slot->pf_bundle_seq = 0;
#endif
        __atomic_store_n(&slot->tid, kt->native.tid, __ATOMIC_RELEASE);
    }
}

void
lkl_vec_ktask_unregister(struct lkl_ktask *kt)
{
    struct kt_slot *slot = kt == NULL ? NULL : kt_find(kt);

    if (slot != NULL && slot->id != 0) {
        u64 id = slot->id;

        (void)__atomic_compare_exchange_n(&tid_table[(u32)id % TID_SLOTS].id, &id, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        slot->id = 0;
    }
#if LKL_PROFILING
    if (slot != NULL && slot->wrec != 0) {
        wrec_release(&wrec_tab, slot->wrec - 1u, (u64)(unsigned long)kt);       /* the thread's wait record is free for the next one */
        slot->wrec = 0;
    }
#endif
    if (slot != NULL) {
        __atomic_store_n(&slot->tid, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->kt, KT_TOMB, __ATOMIC_RELEASE);
    }
}

/* Caller holds the native proc mutex. Membership check must not dereference
 * the ktask: unregister may free it before this foreign observer runs. */
int
vec_ktask_registered(void *td)
{
    struct lkl_ktask *kt;
    struct kt_slot *slot;
    u32 tid;

    if (!td)
        return 0;
    kt = (struct lkl_ktask *)FLDPTR(td, VK->thread_td_emuldata);
    if (!kt || kt == KT_TOMB || !(slot = kt_find(kt)))
        return 0;
    tid = FLD32(td, VK->thread_td_tid);
    return tid && __atomic_load_n(&slot->tid, __ATOMIC_ACQUIRE) == tid &&
        __atomic_load_n(&slot->kt, __ATOMIC_ACQUIRE) == kt;
}
struct lkl_ktask *
vec_ktask_of(void *td)
{
    struct lkl_ktask *kt;
    struct kt_slot *slot;
    u32 tid;

    if (td == NULL)
        return NULL;
    kt = (struct lkl_ktask *)FLDPTR(td, VK->thread_td_emuldata);
    if (kt == NULL || kt == KT_TOMB || (slot = kt_find(kt)) == NULL)
        return NULL;
    tid = FLD32(td, VK->thread_td_tid);
    if (tid == 0 || __atomic_load_n(&slot->tid, __ATOMIC_ACQUIRE) != tid ||
        __atomic_load_n(&slot->kt, __ATOMIC_ACQUIRE) != kt)
        return NULL;                                   /* do not dereference a stale endpoint */
    return kt->native.td == td ? kt : NULL;
}

#if defined(LKL_PF) && LKL_PF
static int
vec_pf_same_window(u64 start, u64 end)
{
    return start && start <= end && lkl_pf_window(start) == lkl_pf_window(end);
}

static void
vec_pf_emit_user(const struct vec_pf_user *user)
{
    if (user->t0)
        lkl_pf_rec(SYS_USER, user->tid, user->t0, user->t1,
                   user->btid, user->user_ns, user->rip);
}

static void
vec_pf_user_enter(struct kt_slot *slot, void *td, void *tf, u32 tid, u64 now)
{
    u64 start = slot->pf_user, user_ns = ~(u64)0;

    slot->pf_user = 0;
    if (!vec_pf_same_window(start, now))
        return;
    if (VK->thread_td_uticks != LKL_KABI_ABSENT && VK->k_UTICK_NS) {
        u32 ticks = FLD32(td, VK->thread_td_uticks);

        if (ticks >= slot->pf_uticks)
            user_ns = (u64)(ticks - slot->pf_uticks) * VK->k_UTICK_NS;
    }
    /* The next syscall decides whether its short user interval and its
     * args/stages/call are all admitted. Long intervals remain lossless. */
    vec_pf_emit_user(&slot->pf_user_pending);
    slot->pf_user_pending = (struct vec_pf_user) {
        .t0 = start, .t1 = now, .user_ns = user_ns,
        .rip = TF64(tf, tf_rip), .tid = tid, .btid = slot->tid,
    };
    if (now - start >= 1000000) {
        vec_pf_emit_user(&slot->pf_user_pending);
        slot->pf_user_pending.t0 = 0;
    }
}

static void
vec_pf_user_leave(struct kt_slot *slot, void *td, u64 now)
{
    if (VK->thread_td_uticks != LKL_KABI_ABSENT && VK->k_UTICK_NS)
        slot->pf_uticks = FLD32(td, VK->thread_td_uticks);
    slot->pf_user = now;
}

static u32
vec_pf_ns32(u64 ns)
{
    return ns >= 0xfffffffeULL ? 0xfffffffeu : (u32)ns;
}

static void
vec_pf_flush_syscall(struct kt_slot *slot, u64 retval)
{
    struct vec_pf_result *p = &slot->pf_done;
    u32 post = ~0u;
    u64 end = p->vec_exit;

    if (!end)
        return;
    if (retval >= end) {
        post = vec_pf_ns32(retval - end);
        end = retval;
    }
    vec_pf_trace_syscall(p->tid, p->enter, end, p->nr, p->result, p->flags,
                         p->native_pre, post);
    p->vec_exit = 0;
}

void
vec_pf_fetch(void *td)
{
    u64 now;
    struct lkl_ktask *kt;
    struct kt_slot *slot;

    if (!lkl_pf_active())
        return;
    now = lkl_pf_now_ns();

    if (!lkl_pf_on(now))
        return;
    kt = vec_ktask_of(td);
    if (!kt || !lkl_pf_target_for(kt) || !(slot = kt_find(kt)))
        return;
    vec_pf_flush_syscall(slot, 0);
    vec_pf_user_enter(slot, td, TD_FRAME(td), kt->linux_tid, now);
    slot->pf_fetch = now;
}

void
vec_pf_retval(void *td)
{
    u64 now;
    struct lkl_ktask *kt;
    struct kt_slot *slot;

    if (!lkl_pf_active())
        return;
    now = lkl_pf_now_ns();

    if (!lkl_pf_on(now))
        return;
    kt = vec_ktask_of(td);
    if (!kt || !lkl_pf_target_for(kt) || !(slot = kt_find(kt)))
        return;
    vec_pf_flush_syscall(slot, now);
    slot->pf_fetch = 0;
    vec_pf_user_leave(slot, td, now);
}

static void
vec_pf_begin(struct vec_pf_call *p, struct lkl_ktask *kt, void *td,
             u64 now, u64 nr, const struct lkl_vec_regs *regs, u32 flags)
{
    struct kt_slot *slot;

    p->enter = 0;
    p->ext_end = 0;
    p->done = 0;
    p->has_args = 0;
    p->user.t0 = 0;
    p->tid = kt->linux_tid;
    p->nr = nr;
    p->flags = flags;
    if (!now || !lkl_pf_on(now))
        return;
    if (!lkl_pf_target_for(kt)) {
        p->done = 1;
        return;
    }
    p->enter = now;
    p->call_enter = now;
    p->stages = (struct lkl_pf_sys_stages) { .words = { ~0ULL, ~0ULL, ~0ULL } };
    slot = kt_find(kt);
    if (slot) {
        vec_pf_flush_syscall(slot, 0);
        if (vec_pf_same_window(slot->pf_fetch, now)) {
            p->call_enter = slot->pf_fetch;
            p->flags |= 0x40;
        } else {
            vec_pf_user_enter(slot, td, TD_FRAME(td), p->tid, now);
        }
        slot->pf_fetch = 0;
        slot->pf_call = p;
        p->user = slot->pf_user_pending;
        slot->pf_user_pending.t0 = 0;
    }
    p->has_args = 1;
    if (flags & LKL_TRACE_FLAG_IA32) {
        p->args[0] = (u32)regs->rbx;
        p->args[1] = (u32)regs->rcx;
        p->args[2] = (u32)regs->rdx;
    } else {
        p->args[0] = regs->rdi;
        p->args[1] = regs->rsi;
        p->args[2] = regs->rdx;
    }
}

static long
vec_pf_guest_syscall(struct vec_run *r)
{
    struct lkl_ktask *kt = r->kt;
    struct kt_slot *slot;
    struct vec_pf_call *p;
    long action;
    u64 now;

    if (!lkl_pf_active() || !lkl_pf_target_for(kt) ||
        !(slot = kt_find(kt)) || !(p = slot->pf_call))
        return lkl_ext_user_syscall(kt->handle, &r->c->regs);
    now = lkl_pf_now_ns();
    if (now >= p->enter)
        lkl_pf_sys_duration(&p->stages, LKL_PF_SYS_VEC_PRE, now - p->enter);
    action = lkl_ext_user_syscall_pf(kt->handle, &r->c->regs, &p->stages);
    p->ext_end = lkl_pf_now_ns();
    return action;
}

void
vec_pf_fast_futex_outcome(struct lkl_ktask *kt, u32 outcome)
{
    struct kt_slot *slot;

    if (lkl_pf_active() && lkl_pf_target_for(kt) &&
        (slot = kt_find(kt)) && slot->pf_call)
        slot->pf_call->flags |= LKL_TRACE_FLAG_FAST | 0x200u | outcome << 10;
}

static void
vec_pf_complete(struct vec_pf_call *p, void *td, u64 result, u32 flags, int left)
{
    u64 now;
    struct lkl_ktask *kt;
    struct kt_slot *slot;
    int active;

    if (p->done || (!p->enter && !lkl_pf_active()))
        return;
    now = lkl_pf_now_ns();
    active = lkl_pf_on(now);
    if (!p->enter && !active)
        return;
    p->done = 1;
    /* A lifecycle hook may have replaced or detached the endpoint. */
    kt = vec_ktask_of(td);
    if (!p->enter && !lkl_pf_target_for(kt))
        return;
    slot = kt ? kt_find(kt) : NULL;
    if (slot && slot->pf_call == p)
        slot->pf_call = NULL;
    {
        u64 enter = p->enter ? p->call_enter : 0;
        u32 pre = p->flags & 0x40 ? vec_pf_ns32(p->enter - enter) : ~0u;
        u32 result_flags = p->flags | flags;

        int keep = !p->enter || !slot ||
            lkl_pf_sample_bundle(enter, now, ++slot->pf_bundle_seq,
                                 (long long)result < 0 ||
                                 (result_flags & LKL_TRACE_FLAG_NORETURN));

        if (p->enter) {
            if (p->ext_end && p->ext_end <= now)
                lkl_pf_sys_duration(&p->stages, LKL_PF_SYS_VEC_POST, now - p->ext_end);
            result_flags |= p->stages.flags;
            if (keep) {
                vec_pf_emit_user(&p->user);
                if (p->has_args)
                    lkl_pf_rec(SYS_ARGS, p->tid, enter, enter,
                               p->args[0], p->args[1], p->args[2]);
                if (p->ext_end)
                    lkl_pf_rec(SYS_STAGES, p->tid, enter, now, p->stages.words[0],
                               p->stages.words[1], p->stages.words[2]);
            } else {
                lkl_pf_sample_drop(enter, 1 + p->has_args +
                                   (p->ext_end != 0) + (p->user.t0 != 0));
            }
        }
        /* The paired retval callback can refine the end on native fetch
         * routes. Trap routes without native fetch publish here. */
        if (keep && active && !left && slot && (p->flags & 0x40) && lkl_pf_target_for(kt)) {
            slot->pf_done = (struct vec_pf_result) {
                .enter = enter, .vec_exit = now, .result = result,
                .tid = p->tid, .nr = p->nr, .flags = result_flags, .native_pre = pre,
            };
        } else if (keep) {
            vec_pf_trace_syscall(p->tid, enter, now, p->nr, result, result_flags, pre, ~0u);
        }
        if (active && !left && slot)
            vec_pf_user_leave(slot, td, now);
    }
}

static void
vec_pf_terminal(void *td, struct lkl_ktask *kt)
{
    struct kt_slot *slot = kt_find(kt);

    if (slot && slot->pf_call)
        vec_pf_complete(slot->pf_call, td, 0, LKL_TRACE_FLAG_NORETURN, 1);
}

static void
vec_pf_other_boundary(void *td, struct lkl_ktask *kt, int returning)
{
    u64 now;
    struct kt_slot *slot;

    if (!lkl_pf_active())
        return;
    now = lkl_pf_now_ns();

    if (!lkl_pf_on(now) || !lkl_pf_target_for(kt))
        return;
    slot = kt_find(kt);
    if (!slot || slot->pf_call)
        return;
    if (returning)
        vec_pf_user_leave(slot, td, now);
    else
        vec_pf_user_enter(slot, td, TD_FRAME(td), kt->linux_tid, now);
}
#endif

void
lkl_vec_pri_end(struct lkl_ktask *kt)
{
    if (kt != NULL && lkl_host_pri_hook != NULL &&
#if !LKL_TARGET_SMP_PRI_RESCUE
        __atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED) &&
#endif
        vec_native_is_self(&kt->native, vec_curthread()))
        (void)lkl_host_pri_hook(kt->native.td, LKL_PRI_ROLE_LEAVE);
}

int
lkl_vec_run_frame(struct lkl_ktask *kt, int (*fn)(void *), void *arg)
{
    struct lkl_host_entry e;
    struct vec_frame f;
    int r;

    if (!vec_usable(kt) || lkl_host_is_dead())
        return LKL_HOST_ENTRY_DEAD;
    f.kt = kt;
    f.fn = fn;
    f.arg = arg;
    r = lkl_host_entry_run(&e, vec_frame_entry, &f);
    lkl_host_stack_set(0, 0);
    lkl_vec_pri_end(kt);                                /* a lease sleep inside the frame lent the thread a priority: end it on every path */
    return r;
}

static void
leave_dead(void *td)
{
    struct lkl_ktask *kt = vec_ktask_of(td);
#if defined(LKL_PF) && LKL_PF
    if (kt != NULL)
        vec_pf_terminal(td, kt);
#endif

    VEC_STAT(dead_exits);
    if (kt != NULL && vec_ops != NULL && vec_ops->dead_exit != NULL)
        vec_ops->dead_exit(td, kt);
    FLDPTR(td, VK->thread_td_emuldata) = NULL;      /* the struct thread is recycled: leave no pointer into the endpoint behind */
    VI->exit1(td, 0, LKL_VEC_SIGKILL);      /* does not return */
}

static void
vec_send_kick(const struct lkl_native_thread *id)
{
    void *proc, *self = vec_curthread();

    if (vec_native_is_self(id, self)) {
        proc = TD_PROC(self);
        VI->mtx_lock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
    } else {
        proc = vec_native_lock(id);
        if (proc == NULL)
            return;
    }
    if ((FLD32(proc, VK->proc_p_flag) & VEC_BSD_P_WEXIT) == 0)
        VI->tdsignal(id->td, (int)VK->k_LKL_KICK_SIG);
    VI->mtx_unlock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
}

static int
vec_queue_linux_kill(struct lkl_ktask *kt)
{
    struct lkl_vec_siginfo si;
    unsigned i;

    for (i = 0; i < sizeof(si); i++)
        ((u8 *)&si)[i] = 0;
    si.signo = 9;                           /* Linux SIGKILL (the kernel targets the thread group) */
    return lkl_external_task_queue_signal(kt->handle, &si);
}

int vec_handle(void *td, struct lkl_ktask *kt, struct vec_call *c);

static int
vec_kill_resume(void *td, struct lkl_ktask *kt)
{
    struct vec_call c;

    __atomic_store_n(&kt->killed, 1, __ATOMIC_RELEASE);
    VEC_STAT(tail_kills);
    (void)vec_queue_linux_kill(kt);
    c.kind = VC_RESUME;
    c.action = 0;
    lkl_vec_regs_from_tf(TD_FRAME(td), TD_PCB(td), (u64)-1, &c.regs);
    return vec_handle(td, kt, &c);
}

/* One finished entry: PRE (dispatch/handle entry -> ext call), EXT, POST (-> before returning to user mode), and the
 * kernel's own enter/acquired/released stamps of the same entry (LEASE_WAIT, LINUX). */
struct perf_kstamps {
    u64 enter, acquired, released;
};
/* One entry of the "sclat" thread: all stamps are TSC; a stage whose stamps are out of order is dropped (cannot be). */
static void
sclat_record(const struct vec_call *c, const struct vec_run *run, const struct perf_kstamps *ks, u64 t3, const u64 *s)
{
    static const unsigned nr_class[8] = { 39, 0, 1, 202, 228, 9, 11, 0 };
    u64 nr = c->regs.orig_rax, v[LKL_VEC_SCLAT_STAGES];
    unsigned cls, i;

    for (cls = 0; cls < 7; cls++)
        if (nr == nr_class[cls])
            break;
    v[0] = run->t1 - c->t0;                               /* pre: vec entry -> vec_stack_fn (frame, stack switch) */
    v[1] = ks->enter - run->t1;                           /* gap: -> the kernel's entry stamp (before lkl_cpu_get) */
    v[2] = ks->acquired - ks->enter;                      /* lease acquire (wait + lkl_cpu_get) */
    v[3] = s[1] - s[0];                                   /* bind */
    v[4] = s[2] - s[1];                                   /* import: regs -> pt_regs, fs/gs, ldt, ext uaccess reset ... */
    v[5] = s[3] - s[2];                                   /* prebody: syscall entry work (ptrace/seccomp/audit) */
    v[6] = s[4] - s[3];                                   /* body */
    v[7] = s[5] - s[4];                                   /* export: audit exit, finish_user (signals, exit work, regs out) */
    v[8] = ks->released - s[5];                           /* unbind stage (sigstat, steps) */
    v[9] = run->t2 - ks->released;                        /* release: lkl_cpu_put + return to vec */
    v[10] = t3 - run->t2;                                 /* post: stack switch back, frame exit, regs -> trapframe */
    v[11] = t3 - c->t0;                                   /* the whole vec span */
    __atomic_fetch_add(&sclat_h.n[cls], 1, __ATOMIC_RELAXED);
    for (i = 0; i < LKL_VEC_SCLAT_STAGES; i++)
        __atomic_fetch_add(&sclat_h.h[cls][i][sclat_bucket(v[i] > (1ull << 40) ? 0 : v[i])], 1, __ATOMIC_RELAXED);
}

static void
vec_perf_record(struct lkl_ktask *kt, struct vec_call *c, struct vec_run *run, u64 t3)
{
    struct perf_kstamps ks = { 0, 0, 0 };

    __atomic_fetch_add(&perf.entries[c->kind == VC_SYSCALL ? 0 : (c->kind == VC_PFAULT || c->kind == VC_FAULT) ? 1 : 2], 1,
        __ATOMIC_RELAXED);
    if (c->t0 && run->t1 >= c->t0)
        perf_add(LKL_PERF_PRE, run->t1 - c->t0);
    perf_add(LKL_PERF_EXT, run->t2 - run->t1);
    perf_add(LKL_PERF_POST, t3 - run->t2);
    if (lkl_external_task_acct_stamps(kt->handle, &ks) == 0 && ks.acquired >= ks.enter && ks.released >= ks.acquired &&
        ks.enter != 0 && ks.released != 0) {
        perf_add(LKL_PERF_LEASE_WAIT, ks.acquired - ks.enter);
        perf_add(LKL_PERF_LINUX, ks.released - ks.acquired);
    } else {
        ks.enter = ks.acquired = ks.released = 0;
    }
    {
        u64 st[LKL_SCLAT_OUT];
        int got = __atomic_load_n(&sclat_on, __ATOMIC_RELAXED) && c->kind == VC_SYSCALL && c->t0 && lkl_external_task_sclat_get(kt->handle, st);

        if (c->t0 && t3 >= c->t0)
            sys_record(c, t3 - c->t0, ks.acquired - ks.enter, ks.released - ks.acquired, run->t2 - run->t1, t3, got ? st[6] : 0, got && st[6] != 0 && ks.released != 0);
        if (got && st[7] && ks.released != 0 && run->t1 >= c->t0 && ks.enter >= run->t1 && st[5] <= ks.released && ks.released <= run->t2 && run->t2 <= t3)
            sclat_record(c, run, &ks, t3, st);
    }
}

static void
vec_profile_entry(struct lkl_ktask *kt, struct vec_call *c, struct vec_run *run)
{
    unsigned int flags = __atomic_load_n(&perf_enabled, __ATOMIC_RELAXED);
    u64 t3 = perf_tsc();

    if ((flags & LKL_VEC_PERF_FAULT) && (c->kind == VC_PFAULT || c->kind == VC_FAULT)) {
        __atomic_fetch_add(&fault_perf[0], 1, __ATOMIC_RELAXED);
        if (run->t1 >= c->t0)
            __atomic_fetch_add(&fault_perf[1], run->t1 - c->t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&fault_perf[2], run->t2 - run->t1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&fault_perf[3], t3 - run->t2, __ATOMIC_RELAXED);
    }
    if (flags & LKL_VEC_PERF_DETAIL)
        vec_perf_record(kt, c, run, t3);
}

/* Native user time (plan 5 Scheduling): the thread's td_uticks advance only in user mode, so the delta since the previous
 * note is the user time of the Linux task since then.  Noted here without the lease (one atomic add in the kernel overlay), charged into utime under
 * the lease at the next entry OR by the kernel's cputime poll (lkl_vec_sample_user_time, only for tasks with an armed CPU-time timer).  Off when the loader
 * reports no td_uticks or no tick length.  The first note of a task only takes the baseline.
 *
 * The baseline (kt->reserved[0]: bit 32 = taken, low 32 = last td_uticks, bits 33+ = last CPU) advances by compare-and-swap and only forward.
 * Only the winner reports the delta, so a remote sample and a local entry cannot both charge the same ticks.
 */
static lkl_u32 vec_vcpus = 1;

/* NOCPU is -1 (FreeBSD 14) or UCHAR_MAX (11); read their common low byte. */
static u32
vec_sample_cpu(void *td, u32 fallback)
{
    u32 n = __atomic_load_n(&vec_vcpus, __ATOMIC_RELAXED);
    u32 cpu;

    if (n <= 1)
        return 0;
    cpu = FLD32(td, VK->thread_td_oncpu) & 0xffu;

    return cpu == 0xffu ? fallback : cpu < n ? cpu : cpu % n;
}

/*
 * Native statclock is cumulative per thread, not per CPU. Attribute the
 * delta to the observed CPU, or its last observation while descheduled.
 */
void
vec_note_user_time(void *td, struct lkl_ktask *kt)
{
    u32 tick_ns = VK->k_UTICK_NS;
    u32 now;
    u64 old;

    if (VK->thread_td_uticks == LKL_KABI_ABSENT || tick_ns == 0)
        return;
    now = FLD32(td, VK->thread_td_uticks);
    for (;;) {
        u32 cpu;
        s32 delta;

        old = __atomic_load_n(&kt->reserved[0], __ATOMIC_ACQUIRE);
        delta = (s32)(now - (u32)old);
        if ((old >> 32) != 0 && delta <= 0)
            return;                                         /* nothing new, or a reading older than the baseline */
        cpu = vec_sample_cpu(td, (u32)(old >> 33));
        if (__atomic_compare_exchange_n(&kt->reserved[0], &old, ((u64)cpu << 33) | ((u64)1 << 32) | now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if ((old >> 32) != 0)
                lkl_external_task_note_user_ns(kt->handle, (u64)(u32)delta * tick_ns, cpu);
            return;
        }
    }
}

void
lkl_vec_set_vcpus(lkl_u32 n)
{
    __atomic_store_n(&vec_vcpus, n ? n : 1, __ATOMIC_RELAXED);
}

lkl_u32
lkl_vec_host_vcpu(void *td)
{
    return td == NULL ? 0 : vec_sample_cpu(td, 0);
}

void
lkl_vec_sample_user_time(unsigned long owner, void *handle)
{
    void *td = (void *)owner;
    struct lkl_ktask *kt = vec_ktask_of(td);

    if (kt != NULL && kt->handle == handle)
        vec_note_user_time(td, kt);
}

/* Read-only: ordinary entry must establish the baseline or charge new native
 * user ticks before returning. Without a tick source there is nothing to do.
 */
int
vec_user_time_due(void *td, struct lkl_ktask *kt)
{
    if (VK->thread_td_uticks == LKL_KABI_ABSENT || VK->k_UTICK_NS == 0)
        return 0;
    {
        u64 base = __atomic_load_n(&kt->reserved[0], __ATOMIC_ACQUIRE);

        return (base >> 32) == 0 || (s32)(FLD32(td, VK->thread_td_uticks) - (u32)base) > 0;
    }
}

struct vec_lc {
    void *td;
    struct lkl_ktask *kt;
    long action;
    struct lkl_vec_regs *regs;
    int hr;
};

static void
vec_lc_fn(void *arg)
{
    struct vec_lc *l = arg;

    l->hr = vec_ops->lifecycle(l->td, l->kt, l->action, l->regs);
}

/* Rare-path diagnostic into the log ring (first few only): "core: vec unresumable fault pid= tid= addr= kind= err=". */
static void
vec_log_unresumable(void *td, struct lkl_ktask *kt, struct vec_call *c, long action)
{
    static u32 logged;
    char line[160];
    unsigned n = 0, i, k;
    const char *pre = "core: vec unresumable fault";
    struct { const char *name; u64 v; int neg; } f[5];
    (void)td;

    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) >= 8)
        return;
    f[0].name = " tgid="; f[0].v = (u64)kt->linux_tgid; f[0].neg = 0;
    f[1].name = " tid="; f[1].v = (u64)kt->linux_tid; f[1].neg = 0;
    f[2].name = " addr=0x"; f[2].v = c->address; f[2].neg = 2;
    f[3].name = c->kind == VC_PFAULT ? " pf err=" : " trap err="; f[3].v = c->error_code; f[3].neg = 0;
    f[4].name = " action=-"; f[4].v = (u64)(-action); f[4].neg = 0;
    for (i = 0; pre[i]; i++)
        line[n++] = pre[i];
    for (k = 0; k < 5; k++) {
        char d[20];
        unsigned m = 0, base = f[k].neg == 2 ? 16 : 10;
        u64 x = f[k].v;

        for (i = 0; f[k].name[i]; i++)
            line[n++] = f[k].name[i];
        do {
            d[m++] = "0123456789abcdef"[x % base];
            x /= base;
        } while (x != 0 && m < sizeof(d));
        while (m != 0)
            line[n++] = d[--m];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

/* "core: vec fsbase moved tgid= tid= was=0x now=0x rip=0x kind=": an entry found a pcb_fsbase other than the one the previous return left (vec_regs.c vec_fsbase_entry).  First 16 only. */
static void
vec_log_fsbase(struct lkl_ktask *kt, struct vec_call *c)
{
    static u32 logged;
    char line[200];
    unsigned n = 0, i, k;
    const char *pre = "core: vec fsbase moved";
    struct { const char *name; u64 v; unsigned base; } f[6];

    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) >= 16)
        return;
    f[0].name = " tgid="; f[0].v = (u64)kt->linux_tgid; f[0].base = 10;
    f[1].name = " tid="; f[1].v = (u64)kt->linux_tid; f[1].base = 10;
    f[2].name = " was=0x"; f[2].v = kt->fsbase_was; f[2].base = 16;
    f[3].name = " now=0x"; f[3].v = kt->fsbase_now; f[3].base = 16;
    f[4].name = " rip=0x"; f[4].v = c->regs.rip; f[4].base = 16;
    f[5].name = " kind="; f[5].v = (u64)c->kind; f[5].base = 10;
    for (i = 0; pre[i]; i++)
        line[n++] = pre[i];
    for (k = 0; k < 6; k++) {
        char d[20];
        unsigned m = 0;
        u64 x = f[k].v;

        for (i = 0; f[k].name[i]; i++)
            line[n++] = f[k].name[i];
        do {
            d[m++] = "0123456789abcdef"[x % f[k].base];
            x /= f[k].base;
        } while (x != 0 && m < sizeof(d));
        while (m != 0)
            line[n++] = d[--m];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

/* Capture the syscall result after Linux's exit-to-user work and after the
 * native front door has applied its action.  In particular, a leaked internal
 * -ERESTART* or a front-door error must never reach glibc's condvar wait.
 * Keep diagnostics bounded and off the ordinary futex hot path. */
static void
vec_log_futex_wait_errno(struct lkl_ktask *kt, struct vec_call *c,
                         u64 linux_result, long action)
{
    static u32 logged;
    const char *prefix = "core: futex unexpected";
    struct { const char *name; u64 value; unsigned base; } fields[8];
    char line[320];
    long long result = (long long)c->regs.rax;
    long long raw = (long long)linux_result;
    unsigned n = 0, i, k;

    /* This is the exact pthread_cond_wait call in steamwebhelper's core.
     * Other futex operations have different legitimate error sets (for
     * example FUTEX_UNLOCK_PI can return EPERM). */
    if (c->kind != VC_SYSCALL || c->regs.orig_rax != LKL_NR_FUTEX ||
        c->regs.rsi != 0x189 || result >= 0 ||
        result == -11 || result == -4 || result == -110)
        return;
    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) >= 16)
        return;

    fields[0] = (typeof(fields[0])) { " tgid=", (u64)kt->linux_tgid, 10 };
    fields[1] = (typeof(fields[0])) { " tid=", (u64)kt->linux_tid, 10 };
    fields[2] = (typeof(fields[0])) { " uaddr=0x", c->regs.rdi, 16 };
    fields[3] = (typeof(fields[0])) { " op=", c->regs.rsi & 127, 10 };
    fields[4] = (typeof(fields[0])) { " flags=", c->regs.rsi & ~127ull, 10 };
    fields[5] = (typeof(fields[0])) { " errno=-", (u64)-result, 10 };
    fields[6] = (typeof(fields[0])) { raw < 0 ? " linux=-" : " linux=",
                                      raw < 0 ? (u64)-raw : (u64)raw, 10 };
    fields[7] = (typeof(fields[0])) { action < 0 ? " action=-" : " action=",
                                      action < 0 ? (u64)-action : (u64)action, 10 };
    for (i = 0; prefix[i]; i++)
        line[n++] = prefix[i];
    for (k = 0; k < 8; k++) {
        char digits[20];
        unsigned count = 0;
        u64 value = fields[k].value;

        for (i = 0; fields[k].name[i]; i++)
            line[n++] = fields[k].name[i];
        do {
            digits[count++] = "0123456789abcdef"[value % fields[k].base];
            value /= fields[k].base;
        } while (value && count < sizeof(digits));
        while (count)
            line[n++] = digits[--count];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

/* Test-image-only CPU migration proof: td_oncpu is the host CPU, not Linux's UP CPU id. */
lkl_u32
lkl_vec_ia32_migration(const struct lkl_ktask *kt)
{
#if LKL_CORE_TEST
    return __atomic_load_n(&kt->ia32_migration, __ATOMIC_RELAXED);
#else
    (void)kt;
    return 0;
#endif
}

static int vec_handle_run(void *td, struct lkl_ktask *kt, struct vec_call *c);

#if LKL_PROFILING
/* The thread's wait record (vec_wrec.h): the slot its ktask cached, or the one it takes now (the coldest of the probed ones when none is free). */
static struct lkl_wrec *
wrec_of(void *td, struct lkl_ktask *kt)
{
    u64 owner = (u64)(unsigned long)kt;
    struct lkl_wrec *w;
    const char *name = VK->thread_td_name != LKL_KABI_ABSENT ? (const char *)((u8 *)td + VK->thread_td_name) : NULL;
    u32 s = kt->wrec_slot;

    if (s != 0 && __atomic_load_n(&wrec_tab.slot[s - 1u].owner, __ATOMIC_ACQUIRE) == owner) {
        w = &wrec_tab.slot[s - 1u];
        if (__builtin_expect(w->tid == 0 && kt->linux_tid > 0, 0)) {
            w->tid = (u32)kt->linux_tid;
            w->tgid = (u32)kt->linux_tgid;
        }
        if (__builtin_expect((w->n & (w->n - 1u)) == 0, 0))          /* entry 0, 1, 2, 4, 8, ...: the name may have changed */
            wrec_name(w, name);
        return w;
    }
    w = wrec_claim(&wrec_tab, owner, kt->linux_tid > 0 ? (u32)kt->linux_tid : 0, kt->linux_tgid > 0 ? (u32)kt->linux_tgid : 0, name);
    kt->wrec_slot = (u32)(w - wrec_tab.slot) + 1u;
    {
        struct kt_slot *ks = kt_find(kt);

        if (ks != NULL)
            ks->wrec = kt->wrec_slot;
    }
    return w;
}

/* Every entry into Linux (syscall, fault, trap, resume) is bracketed by two TSC reads: the duration is noted under the thread's record, with the call's number and first two arguments
 * (the futex address and op, the ioctl fd and request, the fault address).  The slow path only: the fast tables answer without Linux and never block. */
static int
vec_handle_recorded(void *td, struct lkl_ktask *kt, struct vec_call *c)
{
    struct lkl_wrec *w = wrec_of(td, kt);
    u32 kind = LKL_WREC_K_OTHER, nr = (u32)c->kind;
    u64 a0 = 0, a1 = 0, t0;
    int r;

    if (c->kind == VC_SYSCALL) {
        kind = LKL_WREC_K_SYSCALL;
        nr = (u32)c->regs.orig_rax;
        if (c->regs.orig_rax & LKL_NR_IA32_TAG) {
            nr = LKL_WREC_NR_IA32 + (nr & 0x3ffu);
            a0 = (u32)c->regs.rbx;              /* the i386 ABI: the arguments are in ebx, ecx, edx, esi, edi, ebp (the image keeps them there: vec_ia32) */
            a1 = (u32)c->regs.rcx;
        } else {
            a0 = c->regs.rdi;
            a1 = c->regs.rsi;
        }
    } else if (c->kind == VC_PFAULT || c->kind == VC_FAULT) {
        kind = LKL_WREC_K_FAULT;
        nr = c->kind == VC_PFAULT ? 14u : c->trap_number;
        a0 = c->address;
    }
    t0 = perf_tsc();
    if (VK->thread_td_uticks != LKL_KABI_ABSENT)
        wrec_user(w, FLD32(td, VK->thread_td_uticks), VK->k_UTICK_NS);
    wrec_place_enter(w, FLD32(td, VK->thread_td_oncpu) & 0xffu, t0);
    wrec_begin(w, kind, nr, a0, a1, t0);
    r = vec_handle_run(td, kt, c);
    {
        u64 t1 = perf_tsc();

        wrec_end(&wrec_tab, w, kind, nr, a0, a1, t0, t1);
        if (kind == LKL_WREC_K_SYSCALL && (wrec_nr_is_futex(nr) || wrec_nr_is_futex_waitv(nr)))
            wrec_futex(w, nr, a1, nr >= LKL_WREC_NR_IA32 ? (lkl_s64)(lkl_s32)c->regs.rax : (lkl_s64)c->regs.rax, t1 > t0 ? t1 - t0 : 0);
        if (r == 0)                         /* back to user mode with the task still bound (an exit has freed its handle) */
            wrec_place_leave(w, lkl_external_task_vcpu(kt->handle), kt->pri_yield, t1);
    }
    return r;
}
#else
#define vec_handle_recorded vec_handle_run
#endif

int
vec_handle(void *td, struct lkl_ktask *kt, struct vec_call *c)
{
    const u64 nr = c->regs.orig_rax;
    const int yields = c->kind == VC_SYSCALL && (nr & LKL_NR_IA32_TAG ? (nr & 0x3ffu) == LKL_IA32_NR_SCHED_YIELD : (u32)nr == LKL_NR_SCHED_YIELD);
    const int r = vec_handle_recorded(td, kt, c);

    if (r == 0)
        kt->pri_yield = 0;
    /* The guest's sched_yield: Linux has had its say (the guest's own run queue), and the lease and its lend are gone; the host CPU is the other half of the yield. */
    if (r == 0 && yields && lkl_host_pri_hook != NULL)
        (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_YIELD);
    return r;
}

static int
vec_handle_run(void *td, struct lkl_ktask *kt, struct vec_call *c)
{
    struct lkl_host_entry e;
    struct vec_run run;
    void *tf = TD_FRAME(td);
    void *pcb = TD_PCB(td);
    int r;
    int pri_lent = 0;
    long action;
    u64 linux_result;
#if defined(LKL_PF) && LKL_PF
    if (c->kind != VC_SYSCALL)
        vec_pf_other_boundary(td, kt, 0);
#endif

    if (lkl_host_is_dead()) {
#if defined(LKL_PF) && LKL_PF
        if (c->kind == VC_PFAULT)
            vec_pf_fault_end(c, -LKL_EPERM);
#endif
        leave_dead(td);
        return 1;
    }
#if LKL_CORE_TEST
    if (kt->ia32_process) {
        u32 cpu = FLD32(td, VK->thread_td_oncpu);
        u32 packed = __atomic_load_n(&kt->ia32_migration, __ATOMIC_RELAXED);
        u32 changes = packed >> 8;

        if (kt->ia32_last_cpu_plus1 && kt->ia32_last_cpu_plus1 != cpu + 1 && changes < 0xffffffu)
            changes++;
        kt->ia32_last_cpu_plus1 = cpu + 1;
        packed = (changes << 8) | (packed & 255u) | (cpu < 8 ? 1u << cpu : 0);
        __atomic_store_n(&kt->ia32_migration, packed, __ATOMIC_RELAXED);
    }
#endif
    run.c = c;
    run.kt = kt;
    run.t1 = run.t2 = 0;
    if (vec_trace_on() && (c->kind == VC_PFAULT || c->kind == VC_FAULT)) {      /* remembered for the FAULT record of a fatal fault */
        kt->fault_addr = c->address;
        kt->fault_trap = c->kind == VC_PFAULT ? 14 : c->trap_number;
        kt->fault_valid = 1;
    }
    if (c->kind != VC_SYSCALL) {
        unsigned int flags = __atomic_load_n(&perf_enabled, __ATOMIC_RELAXED);
        unsigned int mask = LKL_VEC_PERF_DETAIL;

        if (c->kind == VC_PFAULT || c->kind == VC_FAULT)
            mask |= LKL_VEC_PERF_FAULT;
        c->t0 = flags & mask ? perf_tsc() : 0;
    }
    vec_note_user_time(td, kt);
    if (__builtin_expect(__atomic_load_n(&kt->fsbase_event, __ATOMIC_RELAXED), 0)) {
        __atomic_store_n(&kt->fsbase_event, 0, __ATOMIC_RELAXED);
        vec_log_fsbase(kt, c);
    }
    if (lkl_host_pri_hook != NULL) {
        if (__atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED))
            (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_LEAK);       /* a self-lend of the previous entry was never ended: end it and count it */
        pri_lent = lkl_host_pri_hook(td, LKL_PRI_ROLE_ENTRY);     /* the target's priority policy for the thread that runs Linux (default none) */
    }
    __atomic_store_n(&kt->in_entry, 1, __ATOMIC_SEQ_CST);
    r = lkl_host_entry_run(&e, vec_entry_fn, &run);
    lkl_host_stack_set(0, 0);               /* also after a DEAD/exit unwind */
    if (lkl_host_pri_hook != NULL && (pri_lent || __atomic_load_n(&kt->pri_slept, __ATOMIC_RELAXED)))
        (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_LEAVE);          /* end the lend (the entry's, or the thread's own before a lease sleep) on every path that returns here (the DEAD / EXIT unwinds too) */
    __atomic_store_n(&kt->in_entry, 0, __ATOMIC_SEQ_CST);
    /* A Linux signal wake that arrived while Linux was running this task could not be signalled (a pending BSD signal
     * would spin the PCATCH sleeps of the frame): make it pending now, the user boundary delivers it. */
    if (__atomic_exchange_n(&kt->kick_pending, 0, __ATOMIC_SEQ_CST))
        vec_send_kick(&kt->native);
    if (r == LKL_HOST_ENTRY_DEAD) {
#if defined(LKL_PF) && LKL_PF
        if (c->kind == VC_PFAULT)
            vec_pf_fault_end(c, -LKL_EPERM);
#endif
        leave_dead(td);
        return 1;
    }
    action = r == LKL_HOST_ENTRY_EXIT ? LKL_EXT_USER_EXIT : c->action;
    linux_result = c->regs.rax;
    /* The core went DEAD (and its lease was quiesced) between the check above and this entry's lease acquisition: Linux refused the entry with -EPERM
     * (the quiesced lease's -1) instead of unwinding the frame.  That is the teardown, not a fault Linux could not answer: leave like the DEAD unwind
     * (no SIGKILL queued into a stopped Linux, no resume of a user image).  Seen in the ring of the m3bint11 Wayland run as
     * "vec unresumable fault ... pf err=4 action=-1" right after process_exit. */
    if (action < 0 && lkl_host_is_dead()) {
#if defined(LKL_PF) && LKL_PF
        if (c->kind == VC_PFAULT)
            vec_pf_fault_end(c, action);
#endif
        leave_dead(td);
        return 1;
    }

    if (c->kind == VC_SEGEMU) {
        if (action == LKL_EXT_USER_SEGEMU_DECLINED || action < 0) {   /* Linux changed nothing (or could not run): the caller runs the ordinary fault path */
            if (action < 0)
                VEC_STAT(ext_errors);
            VEC_STAT(segemu_declined);
            return 2;
        }
        if (action == 0)
            VEC_STAT(segemu_done);
    }

    if (action < 0 && (c->kind == VC_PFAULT || c->kind == VC_FAULT)) {
        /* A fault Linux could not answer (not a signal, not a mapping: e.g. -ENODEV, the mm has no native projection because the native side
         * of an exec failed).  Resuming user mode at the same rip refaults at once, for ever (186k faults/s on the slot2 snap hook).  There is no
         * user image to run: end the task the Linux way - queue SIGKILL, let Linux run its exit-to-user work, which ends in the EXIT lifecycle
         * action (vec_kill_resume).  If that already happened and the thread still cannot make progress, end the FreeBSD process. */
#if defined(LKL_PF) && LKL_PF
        if (c->kind == VC_PFAULT)
            vec_pf_fault_end(c, action);
#endif
        VEC_STAT(ext_errors);
        vec_log_unresumable(td, kt, c, action);
        if (!__atomic_load_n(&kt->killed, __ATOMIC_ACQUIRE))
            return vec_kill_resume(td, kt);
        VI->exit1(td, 0, 9);
        return 1;
    }
    if (action < 0) {                       /* no user image can resume: report the Linux errno */
        VEC_STAT(ext_errors);
        c->regs.rax = (u64)action;
    } else if (action > 0) {
#if defined(LKL_PF) && LKL_PF
        if (c->kind == VC_PFAULT)
            vec_pf_fault_end(c, action);
        if (action == LKL_EXT_USER_EXIT)
            vec_pf_terminal(td, kt);
#endif
        if (action > LKL_EXT_USER_FORK_CHILD) {
            VEC_STAT(ext_errors);           /* DEFER_* never occur with synchronous projection */
            c->regs.rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        } else {
            VEC_STAT(lifecycle);
            if (vec_ops != NULL && vec_ops->lifecycle != NULL) {
                /* In an entry frame: the hooks call into Linux outside any other frame, and a thread unwound by DEAD without one
                 * parks for good (host_dead_unwind), never exits, and keeps its process (and the teardown) alive forever. */
                struct lkl_host_entry le;
                struct vec_lc lc;
                int hr, lr;

                lc.td = td; lc.kt = kt; lc.action = action; lc.regs = &c->regs; lc.hr = 0;
                lr = lkl_host_entry_run(&le, vec_lc_fn, &lc);
                lkl_vec_pri_end(kt);                /* the lifecycle hooks sleep on the lease too (fork / clone / exit): this frame runs after the main entry's LEAVE */
                if (lr == LKL_HOST_ENTRY_DEAD) {
                    lkl_host_stack_set(0, 0);
                    leave_dead(td);
                    return 1;
                }
                hr = lc.hr;

                if (hr == LKL_VEC_NORETURN)
                    return 1;
                if (hr == LKL_VEC_DONE)
                    return 0;
            } else if (action == LKL_EXT_USER_EXIT) {
                VI->exit1(td, 0, 0);        /* default policy: the task is gone, so is its thread */
                return 1;
            } else {
                VEC_STAT(ext_errors);
                c->regs.rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
            }
        }
    }
    if (c->kind == VC_SYSCALL && action <= 0)
        vec_log_futex_wait_errno(kt, c, linux_result, action);
    (void)lkl_vec_regs_to_tf(tf, pcb, &c->regs, kt->ia32_process);
    if (run.t2 != 0)
        vec_profile_entry(kt, c, &run);
#if defined(LKL_PF) && LKL_PF
    if (c->kind == VC_PFAULT)
        vec_pf_fault_end(c, action);
#endif
    /* FreeBSD SIGKILL arrived while Linux ran this task but not while it slept (the sleep hook saw nothing): left alone the
     * user boundary would sigexit the BSD process with the Linux task still alive.  Queue the Linux SIGKILL now and let
     * Linux run its exit-to-user work, which ends in the EXIT lifecycle action. */
    if (vec_dying(td) && !__atomic_load_n(&kt->killed, __ATOMIC_ACQUIRE))
        return vec_kill_resume(td, kt);
#if defined(LKL_PF) && LKL_PF
    if (c->kind != VC_SYSCALL)
        vec_pf_other_boundary(td, kt, 1);
#endif
    return 0;
}

/* ---- the sysent entry ------------------------------------------------------------------------- */

/* Normal completion uses the existing far-call frame. Linux sees the
 * compat gate instead, so restart, clone, signals and exec can change the
 * return context normally, without inheriting the private frame. */
static void
vec_vdso32_return(void *tf, u64 gate, u32 cs32, u64 native_rsp)
{
    if (TF64(tf, tf_rip) == gate + LKL_VDSO32_RETURN &&
        TF64(tf, tf_rsp) == (u32)(native_rsp + LKL_VDSO32_STACK) &&
        TF64(tf, tf_cs) == cs32 && TF64(tf, tf_ss) == VK->k_UDATASEL) {
        TF64(tf, tf_rip) = gate + LKL_VDSO32_LRET;
        TF64(tf, tf_rsp) = native_rsp;
        TF64(tf, tf_cs) = VK->k_UCODESEL;
    }
}

/* Linux's ia32 table serves both transports. Tag only the number passed to
 * LKL, which removes the tag before seccomp/ptrace. */
static int
vec_ia32(void *td, struct lkl_ktask *kt, void *tf, u64 gate, u32 cs32)
{
    struct vec_call c;
    u64 nr = TF64(tf, tf_rax) & 0xffffffffull;
    u64 priv = LKL_NR_IA32_TAG | nr;
    u64 trace_t0 = 0;
    u64 native_rsp = 0;
    int left;
#if defined(LKL_PF) && LKL_PF
    struct vec_pf_call pf;
    u64 pf_enter = lkl_pf_active() ? lkl_pf_now_ns() : 0;
#endif
    if (!gate)
        VEC_STAT(int80_served);
    if (gate || TF64(tf, tf_cs) != VK->k_UCODESEL)
        VEC_STAT(compat_syscalls);
    c.kind = VC_SYSCALL;
    c.t0 = lkl_vec_perf_on() ? perf_tsc() : 0;
    c.action = 0;
    lkl_vec_regs_from_tf(tf, TD_PCB(td), priv, &c.regs);
    if (gate) {
        native_rsp = c.regs.rsp = (u32)c.regs.rsp;
        c.regs.rcx = (u32)c.regs.r10;        /* native fetch moved saved R10 out of TF_RCX */
        vec_vdso32_unwind(tf, &c.regs, gate + LKL_VDSO32_RETURN, cs32);
    }
    c.regs.rax = priv;                          /* the image's rax is the number Linux runs; the arguments stay in ebx/ecx/edx where Linux reads them */
#if defined(LKL_PF) && LKL_PF
    vec_pf_begin(&pf, kt, td, pf_enter, nr, &c.regs, LKL_TRACE_FLAG_IA32);
#endif
    if (vec_trace_on()) {
        trace_t0 = vec_trace_tsc();
        kt->fault_valid = 0;
    }
    switch (vec_fast_try_ia32(td, kt, &c.regs)) {
    case VF_DONE:
        (void)lkl_vec_regs_to_tf(tf, TD_PCB(td), &c.regs, kt->ia32_process);
        if (gate)
            vec_vdso32_return(tf, gate, cs32, native_rsp);
        if (trace_t0 != 0)
            vec_trace_syscall(kt, (u32)nr, trace_t0, (s32)c.regs.rax, LKL_TRACE_FLAG_IA32 | LKL_TRACE_FLAG_FAST);
#if defined(LKL_PF) && LKL_PF
        vec_pf_complete(&pf, td, (u64)(long long)(s32)c.regs.rax, LKL_TRACE_FLAG_FAST, 0);
#endif
        return LKL_VEC_EJUSTRETURN;
    case VF_DEAD:
        leave_dead(td);
        return LKL_VEC_EJUSTRETURN;
    default:
        break;
    }
    left = vec_handle(td, kt, &c);
    if (!left && gate)
        vec_vdso32_return(tf, gate, cs32, native_rsp);
    if (!left && !gate && (u32)c.regs.rax == (u32)-LKL_VEC_ENOSYS_LINUX)
        VEC_STAT(int80_enosys);
#if defined(LKL_PF) && LKL_PF
    vec_pf_complete(&pf, td, (u64)(long long)(s32)c.regs.rax,
                    left || ((nr == 11 || nr == 358) && (s32)c.regs.rax >= 0) ?
                    LKL_TRACE_FLAG_NORETURN : 0, left);
#endif
    if (trace_t0 != 0) {
        int noret = left || ((nr == 11 || nr == 358) && (s32)c.regs.rax >= 0);
        vec_trace_syscall(kt, (u32)nr, trace_t0,
            noret ? 0 : (s32)c.regs.rax,
            LKL_TRACE_FLAG_IA32 | (noret ? LKL_TRACE_FLAG_NORETURN : 0));
    }
    return LKL_VEC_EJUSTRETURN;
}

int
vec_int80(void *td, struct lkl_ktask *kt, void *tf)
{
    return vec_ia32(td, kt, tf, 0, 0);
}

static lkl_u32 ept_track;      /* LKL_EPT_PROBE: record the last syscall of every endpoint (lkl_vec_ept_track_enable) */

void
lkl_vec_ept_track_enable(int on)
{
    __atomic_store_n(&ept_track, on != 0, __ATOMIC_RELAXED);
}

static inline void
ept_begin(struct lkl_ktask *kt, const struct lkl_vec_regs *r)
{
    kt->ept_nr = r->orig_rax;
    kt->ept_a0 = r->rdi;
    kt->ept_a1 = r->rsi;
    kt->ept_a2 = r->rdx;
    kt->ept_fast = 0;
    kt->ept_start_tsc = perf_tsc();
    __atomic_store_n(&kt->ept_entries, kt->ept_entries + 1, __ATOMIC_RELAXED);
}

static inline void
ept_end(struct lkl_ktask *kt, lkl_u32 fast)
{
    kt->ept_fast = fast;
    __atomic_store_n(&kt->ept_end_tsc, perf_tsc(), __ATOMIC_RELAXED);
}

int
lkl_dispatch(void *td, void *uap)
{
    struct lkl_ktask *kt = vec_ktask_of(td);
    struct vec_call c;
    void *tf = TD_FRAME(td);
    u64 t_trace = 0, nr_trace = 0;
#if defined(LKL_PF) && LKL_PF
    struct vec_pf_call pf;
    u64 pf_enter = lkl_pf_active() ? lkl_pf_now_ns() : 0;
#endif

    (void)uap;
    __atomic_add_fetch(&vec_syscalls[vec_cpu_slot(td)].n, 1, __ATOMIC_RELAXED);
    if (!vec_usable(kt)) {
        VEC_STAT(no_task);
        TF64(tf, tf_rax) = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        __atomic_fetch_or(&FLD32(TD_PCB(td), VK->pcb_pcb_flags), VK->k_PCB_FULL_IRET, __ATOMIC_RELAXED);
        return LKL_VEC_EJUSTRETURN;
    }
#if defined(LKL_PF) && LKL_PF
    vec_pf_entry(kt, tf, LKL_PF_CPU_PC_ENTRY, 1);
#endif
    if (TF64(tf, tf_cs) != VK->k_UCODESEL || vec_entry_is_int80(tf))
        return vec_int80(td, kt, tf);
    if (kt->ia32_process) {
        u32 cs32;
        u64 gate = lkl_ext_user_vdso32_entry(kt->handle, &cs32);

        if (gate && TF64(tf, tf_rip) == gate + LKL_VDSO32_LRET)
            return vec_ia32(td, kt, tf, gate, cs32);
    }
    c.kind = VC_SYSCALL;
    c.t0 = lkl_vec_perf_on() ? perf_tsc() : 0;
    lkl_vec_regs_from_tf(tf, TD_PCB(td), TF64(tf, tf_rax), &c.regs);
#if defined(LKL_PF) && LKL_PF
    vec_pf_begin(&pf, kt, td, pf_enter, c.regs.orig_rax, &c.regs, 0);
#endif
    if (__builtin_expect(__atomic_load_n(&ept_track, __ATOMIC_RELAXED), 0))
        ept_begin(kt, &c.regs);
    lkl_prof(LKL_PROF_SYS_ENTER, (u64)(unsigned long)kt, c.regs.orig_rax | ((c.regs.rsi & 0xffff) << 16));      /* arg: nr | (rsi << 16): the futex op */
    c.action = 0;
    /* The numbers from LKL_NR_PRIVATE_BASE up are the core's own (the i386-ABI calls it generates above); a user `syscall` can never reach them. */
    if (__builtin_expect(c.regs.rax >= LKL_NR_PRIVATE_BASE, 0))
        c.regs.rax = c.regs.orig_rax = 0xffffffffull;
    if (c.regs.orig_rax == 0)
        VEC_STAT(syscall_read0);
    /* LKL_BOOT_F_TRACE (default off: this branch is the whole cost): stamp the entry; a syscall also ends the "last fault" window
     * (a fault signal is attributed to a native fault only if no syscall ran in between). */
    if (vec_trace_on()) {
        t_trace = vec_trace_tsc();
        nr_trace = c.regs.orig_rax;                         /* a successful execve overwrites the registers with the new image's start */
        kt->fault_valid = 0;
    }
    /* Raw time fast table (vec_fast.c): served without the Linux lease, or refused with everything untouched.  Excluded from
     * LKL_BOOT_F_PERF phase timing (they are not entries into Linux). */
    switch (vec_fast_try(td, kt, &c.regs)) {
    case VF_DONE:
        (void)lkl_vec_regs_to_tf(tf, TD_PCB(td), &c.regs, kt->ia32_process);
        if (__builtin_expect(__atomic_load_n(&ept_track, __ATOMIC_RELAXED), 0))
            ept_end(kt, 1);
        if (t_trace != 0)
            vec_trace_syscall(kt, (lkl_u32)nr_trace, t_trace, (lkl_s64)c.regs.rax, LKL_TRACE_FLAG_FAST);
#if defined(LKL_PF) && LKL_PF
        vec_pf_complete(&pf, td, c.regs.rax, LKL_TRACE_FLAG_FAST, 0);
#endif
        return LKL_VEC_EJUSTRETURN;
    case VF_DEAD:
        leave_dead(td);                 /* does not return in the kernel */
        return LKL_VEC_EJUSTRETURN;
    default:
        break;
    }
    {
        int left = vec_handle(td, kt, &c);

        if (t_trace != 0) {
            u64 nr = nr_trace;
            /* A thread that left (exit) or a successful execve (the OLD image never sees a return: the registers are the new
             * image's start) has no result: flagged, value 0 - never an invented return value. */
            int nret = left || ((nr == 59 || nr == 322) && (long long)c.regs.rax >= 0);

            vec_trace_syscall(kt, (lkl_u32)nr, t_trace, nret ? 0 : (lkl_s64)c.regs.rax, nret ? LKL_TRACE_FLAG_NORETURN : 0);
        }
#if defined(LKL_PF) && LKL_PF
        vec_pf_complete(&pf, td, c.regs.rax,
                        left || ((pf.nr == 59 || pf.nr == 322) && (long long)c.regs.rax >= 0) ?
                        LKL_TRACE_FLAG_NORETURN : 0, left);
#endif
    }
    if (__builtin_expect(__atomic_load_n(&ept_track, __ATOMIC_RELAXED), 0))
        ept_end(kt, 0);
    lkl_prof(LKL_PROF_SYS_EXIT, (u64)(unsigned long)kt, c.regs.orig_rax | (c.regs.rax << 32));                    /* arg: nr | (result << 32) */
    return LKL_VEC_EJUSTRETURN;
}

int
lkl_vec_kick_defer(struct lkl_ktask *kt)
{
    if (kt == NULL || kt->native.tid == 0)
        return 0;
    /* Dekker with vec_handle: a frame about to return clears in_entry
     * before testing kick_pending. One side always observes the other. */
    __atomic_store_n(&kt->kick_pending, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&kt->in_entry, __ATOMIC_SEQ_CST)) {
        VEC_STAT(kicks_deferred);
        return 0;
    }
    return 1;
}

void
lkl_vec_kick(struct lkl_ktask *kt)
{
    if (lkl_vec_kick_defer(kt))
        vec_send_kick(&kt->native);
}

int
lkl_vec_sleep_priority(void)
{
    void *td = vec_curthread();
    struct lkl_ktask *kt;

    if (td == NULL)
        return 0;
    kt = vec_ktask_of(td);
    if (kt == NULL || !__atomic_load_n(&kt->in_entry, __ATOMIC_RELAXED) || __atomic_load_n(&kt->killed, __ATOMIC_RELAXED))
        return 0;
    if (vec_other_pending(td) || vec_single_exit(td))   /* PCATCH would return EINTR forever: delivered at the user boundary */
        return 0;
    return (int)VK->k_PCATCH;
}

void
lkl_vec_sleep_interrupted(void)
{
    void *td = vec_curthread();
    struct lkl_ktask *kt;

    if (td == NULL)
        return;
    kt = vec_ktask_of(td);
    if (kt == NULL || !__atomic_load_n(&kt->in_entry, __ATOMIC_RELAXED))
        return;
    VEC_STAT(sleep_eintr);
    if (!vec_dying(td) || __atomic_exchange_n(&kt->killed, 1, __ATOMIC_ACQ_REL))
        return;
    VEC_STAT(sleep_kills);
    if (vec_ops != NULL && vec_ops->kill_task != NULL)
        vec_ops->kill_task(kt);             /* Linux SIGKILL for the group, asynchronously; the sleeps now ignore signals */
}

int
lkl_vec_vfork_wait(void *td, struct lkl_ktask *kt, const struct lkl_vec_regs *regs)
{
    struct vec_call c;

    if (!vec_usable(kt))
        return 0;
    c.kind = VC_VFORK;
    c.regs = *regs;
    c.action = 0;
    return vec_handle(td, kt, &c);
}
