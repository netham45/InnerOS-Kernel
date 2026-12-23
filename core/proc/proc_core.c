/*
 * proc_core.c - lkl_proc_init/fini, the lkl-spawn kthread (fork1 from the kproc), the lkl-reap kthread
 * (kern_wait6), the lkl-handle kthread (Linux task handle release), the process/thread records and
 * lkl_endpoint_create (plan 3.1).
 */
#include "proc_internal.h"
#include "../vec/vec_fast.h"
#include "../vec/vec_wrec.h"
#include "../entry/eptwatch.h"

struct proc_global proc_g;
/* HALT/DEAD callers may overlap. Only one may join workers and destroy
 * proc_g's mutexes, semaphores and callout at a time. */
static u32 proc_fini_active;
#ifdef LKL_SMP
/* Priority IRQ work can outlive a native endpoint. Close admission and
 * drain in-flight lookups before proc_fini frees the endpoint table lock. */
static lkl_u32 priority_open, priority_inflight;
static void proc_priority_dead_exit(void *td, struct lkl_ktask *kt);
#endif

static const struct lkl_vec_ops proc_ops_table = {
    .lifecycle = proc_lifecycle,
    .forward_signal = NULL,                 /* default: lkl_vec_forward_default */
    .kill_task = proc_kill_task,
    .thread_detach = proc_thread_detach,
#ifdef LKL_SMP
    .dead_exit = proc_priority_dead_exit,
#endif
};

const struct lkl_vec_ops *
proc_vec_ops(void)
{
    return &proc_ops_table;
}

void *
proc_alloc(unsigned long n)
{
    u8 *p = PHOST->mem_alloc(n);
    unsigned long i;

    if (p != NULL)
        for (i = 0; i < n; i++)
            p[i] = 0;
    return p;
}

void
proc_free(void *p)
{
    if (p != NULL)
        PHOST->mem_free(p);
}

/* g.lock is a FreeBSD MTX_DEF mutex (like wait_mtx), NOT a host mutex.  After DEAD/HALT a contended host mutex_lock unwinds the calling
 * kthread (host_mutex.c: it never returns): a reaper unwound there skipped its epilogue (reap_running stuck at 1: lkl_proc_fini answered
 * EBUSY for ever - the v14 HALT EBUSY) or died between reap_detach and reap_finish (nlive never reached 0).  A BSD mutex blocks properly
 * (turnstile, woken by the unlock) and DEAD never touches it.  No critical section sleeps, calls a host op or enters Linux. */
void *
proc_mtx_alloc(const char *name)
{
    u8 *m = PHOST->mem_alloc(VK->sizeof_mtx);
    unsigned i;

    if (m == NULL)
        return NULL;
    for (i = 0; i < VK->sizeof_mtx; i++)
        m[i] = 0;
    VI->mtx_init(m + VK->mtx_mtx_lock, name, NULL, 0 /* MTX_DEF */);
    return m;
}

void
proc_mtx_free(void *m)
{
    if (m == NULL)
        return;
    VI->mtx_destroy_((u8 *)m + VK->mtx_mtx_lock);
    PHOST->mem_free(m);
}

void
proc_lock(void)
{
    VI->mtx_lock_flags_((u8 *)proc_g.lock + VK->mtx_mtx_lock, 0, "lkl", 0);
}

void
proc_unlock(void)
{
    VI->mtx_unlock_flags_((u8 *)proc_g.lock + VK->mtx_mtx_lock, 0, "lkl", 0);
}

/* Profiler endpoint metadata is registry-protected, but native td state
 * is not: the endpoint can outlive its exiting native thread. Report only
 * the registry-owned and guest-published fields here. */
void
lkl_proc_ept_probe(struct lkl_ept_probe *out)
{
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    lkl_u32 n = 0, i;

    out->n = 0;
    if (!proc_g.ready)
        return;
    proc_lock();
    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL && n < LKL_EPT_PROBE_MAX; ep = ep->enext) {
            const char *c = ep->comm[0] ? ep->comm : pr->comm;

            if (ep->td == NULL || ep->magic != LKL_EP_MAGIC)
                continue;
            out->e[n].pid = ep->linux_pid;
            out->e[n].state = (lkl_u32)-1; /* native state unavailable here */
            out->e[n].in_entry = __atomic_load_n(&ep->kt.in_entry, __ATOMIC_RELAXED);
            out->e[n].entries = __atomic_load_n(&ep->kt.ept_entries, __ATOMIC_RELAXED);
            out->e[n].nr = ep->kt.ept_nr;
            out->e[n].a0 = ep->kt.ept_a0;
            out->e[n].a1 = ep->kt.ept_a1;
            out->e[n].a2 = ep->kt.ept_a2;
            out->e[n].start_tsc = ep->kt.ept_start_tsc;
            out->e[n].end_tsc = __atomic_load_n(&ep->kt.ept_end_tsc, __ATOMIC_RELAXED);
            out->e[n].fast = ep->kt.ept_fast;
            out->e[n].phase = (lkl_u32)lkl_external_task_phase(ep->handle, &out->e[n].phase_tsc);
            for (i = 0; i < 15 && c[i]; i++)
                out->e[n].comm[i] = c[i];
            out->e[n].comm[i] = 0;
            n++;
        }
    proc_unlock();
    out->n = n;
}

/* The stranded-endpoint watch's sampler (core/entry/eptwatch.h).  Registry slice under the proc lock with a reference on each endpoint, then each native thread is resolved with
 * tdfind (native proc lock) WITHOUT the registry lock held: the order the profiler sampler uses.  Reads only plain td words and the ktask's own counters.  Every field of a sample is
 * assigned (no struct zeroing: the blob has no memset). */
lkl_u32
lkl_proc_stall_sample(lkl_u32 *cursor, struct lkl_ept_stall_sample *out, lkl_u32 cap)
{
    static struct {
        struct lkl_native_thread native;
        struct lkl_endpoint *ep;
        lkl_s32 pid;
        lkl_u32 phase;
        char comm[16];
    } t[LKL_EPT_STALL_CAP];
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    lkl_u32 total = 0, idx = 0, start, take, n = 0, i, k, got = 0, cur;

    if (!proc_g.ready)
        return 0;
    if (cap > LKL_EPT_STALL_CAP)
        cap = LKL_EPT_STALL_CAP;
    proc_lock();
    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext)
            if (ep->td != NULL && ep->magic == LKL_EP_MAGIC)
                total++;
    cur = *cursor;
    proc_pf_cursor_slice(total, &cur, cap, &start, &take);
    *cursor = cur;
    for (pr = proc_g.live; pr != NULL && n < take; pr = pr->next)
        for (ep = pr->eps; ep != NULL && n < take; ep = ep->enext) {
            const char *c = ep->comm[0] ? ep->comm : pr->comm;
            lkl_u64 ptsc;

            if (ep->td == NULL || ep->magic != LKL_EP_MAGIC)
                continue;
            if (idx++ < start)
                continue;
            t[n].native = ep->kt.native;
            t[n].ep = ep;
            t[n].pid = ep->linux_pid;
            t[n].phase = (lkl_u32)lkl_external_task_phase(ep->handle, &ptsc);
            for (i = 0; i < 15 && c[i]; i++)
                t[n].comm[i] = c[i];
            t[n].comm[i] = 0;
            __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
            n++;
        }
    proc_unlock();
    for (i = 0; i < n; i++) {
        const struct lkl_native_thread *id = &t[i].native;
        struct lkl_ept_stall_sample *o = &out[got];
        struct lkl_host_td_wait w;
        struct lkl_ktask *kt;
        void *p, *td;

        if (id->tid == 0 || !(p = vec_native_lock(id)))
            goto done;
        td = id->td;
        kt = vec_ktask_of(td);
        if (!vec_usable(kt))
            goto unlock;
        o->linux_pid = t[i].pid;
        o->ntid = id->tid;
        o->state = (lkl_s32)__atomic_load_n(&FLD32(td, VK->thread_td_state), __ATOMIC_RELAXED);
        o->oncpu = VK->thread_td_oncpu != LKL_KABI_ABSENT ? (lkl_s32)(__atomic_load_n(&FLD32(td, VK->thread_td_oncpu), __ATOMIC_RELAXED) & 0xffu) : -1;
        o->in_entry = __atomic_load_n(&kt->in_entry, __ATOMIC_ACQUIRE);
        o->phase = t[i].phase;
        o->have_uticks = VK->thread_td_uticks != LKL_KABI_ABSENT;
        o->uticks = o->have_uticks ? __atomic_load_n(&FLD32(td, VK->thread_td_uticks), __ATOMIC_RELAXED) : 0;
        o->entries = __atomic_load_n(&kt->ept_entries, __ATOMIC_RELAXED);
        o->nr = kt->ept_nr;
        o->have_wait = lkl_host_thread_wait(td, &w) == 0;
        o->wait_kind = o->have_wait ? w.kind : 0;
        o->wait_chan = o->have_wait ? w.chan : 0;
        o->wait_obj = o->have_wait ? w.obj : 0;
        o->wait_tsc = o->have_wait ? w.armed_tsc : 0;
        for (k = 0; k < 16; k++)
            o->comm[k] = t[i].comm[k];
        o->have_probe = 0;
        if (lkl_host_td_sched_read != NULL && o->state != (lkl_s32)LKL_TARGET_TDS_RUNNING && !o->in_entry)
            o->have_probe = lkl_host_td_sched_read(td, &o->probe) == 0;
        got++;
unlock:
        proc_punlock(p);
done:
        proc_ep_put(t[i].ep);
    }
    return got;
}

/* The per-CPU view of a stranded report (eptwatch.h): the target's per-CPU scheduler words, and which of our endpoints are the occupant / the chosen thread of each CPU.  The two pointer values are
 * compared with the registry's tds under the proc lock and never dereferenced; an occupant is then probed through the same pinned path as a stranded thread (lock order as lkl_proc_stall_sample). */
lkl_u32
lkl_proc_cpu_census(lkl_u32 pri, struct lkl_ept_census_cpu *out, lkl_u32 cap)
{
    static struct {
        struct lkl_native_thread native;
        struct lkl_endpoint *ep;
        lkl_u32 idx;
    } occ[LKL_HOST_RQ_CPUS];
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    lkl_u32 n = 0, c, i, k, nocc = 0;

    if (!proc_g.ready || lkl_host_rq_cpu_read == NULL)
        return 0;
    if (cap > LKL_HOST_RQ_CPUS)
        cap = LKL_HOST_RQ_CPUS;
    for (c = 0; c < LKL_HOST_RQ_CPUS && n < cap; c++) {
        struct lkl_ept_census_cpu *o = &out[n];

        if (lkl_host_rq_cpu_read(c, pri, &o->rq) != 0)
            continue;
        o->cpu = c;
        o->occ_pid = 0;
        o->sel_pid = 0;
        o->occ_ntid = 0;
        o->sel_ntid = 0;
        o->occ_comm[0] = 0;
        o->have_occ_probe = 0;
        n++;
    }
    proc_lock();
    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext) {
            const lkl_u64 tdv = (lkl_u64)(unsigned long)ep->td;

            if (ep->td == NULL || ep->magic != LKL_EP_MAGIC)
                continue;
            for (i = 0; i < n; i++) {
                if (out[i].rq.outstanding == tdv && out[i].sel_pid == 0) {
                    out[i].sel_pid = ep->linux_pid != 0 ? ep->linux_pid : -1;
                    out[i].sel_ntid = ep->kt.native.tid;
                }
                if (out[i].rq.cur == tdv && out[i].occ_pid == 0 && nocc < LKL_HOST_RQ_CPUS) {
                    const char *cm = ep->comm[0] ? ep->comm : pr->comm;

                    out[i].occ_pid = ep->linux_pid != 0 ? ep->linux_pid : -1;
                    out[i].occ_ntid = ep->kt.native.tid;
                    for (k = 0; k < 15 && cm[k]; k++)
                        out[i].occ_comm[k] = cm[k];
                    out[i].occ_comm[k] = 0;
                    occ[nocc].native = ep->kt.native;
                    occ[nocc].ep = ep;
                    occ[nocc].idx = i;
                    __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
                    nocc++;
                }
            }
        }
    proc_unlock();
    for (i = 0; i < nocc; i++) {
        const struct lkl_native_thread *id = &occ[i].native;
        void *p;

        if (id->tid != 0 && lkl_host_td_sched_read != NULL && (p = vec_native_lock(id)) != NULL) {
            out[occ[i].idx].have_occ_probe = lkl_host_td_sched_read(id->td, &out[occ[i].idx].occ) == 0;
            proc_punlock(p);
        }
        proc_ep_put(occ[i].ep);
    }
    return n;
}

/* Next slice of a registry of `total` live endpoints for the profiler's rotating cursor: [*start, *start + *n), at most `cap` long.  Advances
 * *cursor and wraps it to 0 after the last endpoint, so ceil(total/cap) consecutive calls cover everything exactly once. */
void
proc_pf_cursor_slice(lkl_u32 total, lkl_u32 *cursor, lkl_u32 cap, lkl_u32 *start, lkl_u32 *n)
{
    if (*cursor >= total)
        *cursor = 0;
    *start = *cursor;
    *n = total - *cursor < cap ? total - *cursor : cap;
    *cursor += *n;
    if (*cursor >= total)
        *cursor = 0;
}

#if defined(LKL_PF) && LKL_PF
/* Window-boundary heartbeat (ps5_pf.c): where the sampler is, for the pf hb thread to print beside the kernel lock words.  Weak: host builds that
 * do not link ps5_pf.c see a null pointer. */
extern void lkl_pf_hb_samp(unsigned stage, unsigned idx, unsigned n, const void *td, unsigned tid) __attribute__((weak));
#define PF_HB_SAMP(...) do { if (lkl_pf_hb_samp) lkl_pf_hb_samp(__VA_ARGS__); } while (0)
/* Rotating cursor: one tick pins and probes at most LKL_PF_SAMPLE_CAP endpoints, so the window-open tick no longer runs 384 tdfind + PROC_LOCK in a
 * burst.  The cursor advances through the whole registry (it is not limited to LKL_EPT_PROBE_MAX), a full lap takes ceil(total/cap) ticks.
 *
 * td_state/td_oncpu are still read under the process lock, deliberately: a lock-free read is NOT provable.  FreeBSD 11 (and the Sony kernel,
 * same thread_zone) allocates struct thread from a plain UMA zone, not UMA_ZONE_NOFREE, so the slab can return to the VM after thread_reap(); tdfind()
 * only returns a thread with PROC_LOCK held, and thread_exit() removes it from the tid hash under that lock.  Without PROC_LOCK the thread (and, here,
 * its ktask via td_emuldata) may be gone or reused by another process between the lookup and the read. */
#define LKL_PF_SAMPLE_CAP 24u

static struct {
    lkl_u64 ticks, pinned;
    lkl_u32 cursor, total, over, laps;
} pf_samp;

/*
 * PS5 has no bound rendezvous/frame callback, and a cross-thread td_frame
 * is a stale saved pointer, never a live register set. The sampler therefore
 * reads no registers: for a pinned endpoint that is on CPU in user code it
 * only stores a request tick in the ktask. The thread answers from its own
 * next entry, trap or signal (vec_pf_entry) with its own RIP/RSP.
 */
void
lkl_proc_pf_sample(uint64_t tick)
{
    static struct {
        struct lkl_native_thread native;
        struct lkl_endpoint *ep;
    } targets[LKL_PF_SAMPLE_CAP];
    const u32 running = LKL_TARGET_TDS_RUNNING;
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    unsigned int i, n = 0;
    lkl_u32 total = 0, idx = 0, start, take, cursor;
    u32 sampled = 0;

    if (!proc_g.ready)
        return;
    PF_HB_SAMP(2, 0, n, NULL, 0);
    proc_lock();
    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext)
            if (ep->td != NULL && ep->magic == LKL_EP_MAGIC)
                total++;
    cursor = pf_samp.cursor;
    proc_pf_cursor_slice(total, &cursor, LKL_PF_SAMPLE_CAP, &start, &take);
    if (total != 0 && cursor == 0 && take != 0)
        pf_samp.laps++;
    pf_samp.cursor = cursor;
    pf_samp.total = total;
    pf_samp.over = total > LKL_EPT_PROBE_MAX ? total - LKL_EPT_PROBE_MAX : 0;
    for (pr = proc_g.live; pr != NULL && n < take; pr = pr->next)
        for (ep = pr->eps; ep != NULL && n < take; ep = ep->enext) {
            if (ep->td == NULL || ep->magic != LKL_EP_MAGIC)
                continue;
            if (idx++ < start)
                continue;
            targets[n].native = ep->kt.native;
            targets[n].ep = ep;
            __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
            n++;
        }
    proc_unlock();
    __atomic_add_fetch(&pf_samp.ticks, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pf_samp.pinned, n, __ATOMIC_RELAXED);

    /* The registry pins its links, not the endpoints after proc_unlock().
     * A dying native thread can unlink and free its ktask while tdfind
     * still holds the native process mutex. Pin candidates under the
     * registry lock, then use tdfind without nesting the two locks. */
    for (i = 0; i < n; i++) {
        const struct lkl_native_thread *id = &targets[i].native;
        void *p, *td;
        struct lkl_ktask *kt;
        unsigned int cpu;
        uint64_t t;

        PF_HB_SAMP(3, i, n, id->td, id->tid);
        if (id->tid == 0 || !(p = vec_native_lock(id)))
            goto done;
        PF_HB_SAMP(4, i, n, id->td, id->tid);
        td = id->td;
        kt = vec_ktask_of(td);
#ifdef PROC_TEST_PF_EXIT_RACE
        extern void proc_test_pf_after_ktask(void *td);
        proc_test_pf_after_ktask(td);
#endif
        if (!vec_usable(kt) || kt->linux_tid <= 0)
            goto unlock;
        cpu = __atomic_load_n(&FLD32(td, VK->thread_td_oncpu), __ATOMIC_RELAXED);
        if (cpu >= LKL_TARGET_PS5_ALL_CPUS || (sampled & (1u << cpu)) ||
            __atomic_load_n(&FLD32(td, VK->thread_td_state), __ATOMIC_RELAXED) != running)
            goto unlock;
        t = lkl_pf_now_ns();
        if (!lkl_pf_on(t) || lkl_pf_window(t) != lkl_pf_window(tick))
            goto unlock;
        /* Inside an entry the thread is in Linux or blocked; only a thread in
         * user mode answers at its next entry with a meaningful RIP. */
        if (__atomic_load_n(&kt->in_entry, __ATOMIC_ACQUIRE))
            goto unlock;
        sampled |= 1u << cpu;
        {
            uint64_t none = 0;

            (void)__atomic_compare_exchange_n(&kt->pf_sample_req, &none, t, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
unlock:
        proc_punlock(p);
done:
        proc_ep_put(targets[i].ep);
    }
    PF_HB_SAMP(5, n, n, NULL, 0);
}

/*
 * The stutter attribution's state sample (core/entry/stutter_run.c, 200 Hz): every target thread.  A thread inside a Linux entry needs no look at its native thread (its wait record says what
 * it is in, and its blocks reach the guest's wait records); one in user mode does (running or queued for a CPU), under its process lock as above, at most LKL_PF_SAMPLE_CAP a call, rotating.
 */
void
lkl_proc_stutter_sample(void (*fn)(void *ctx, const struct lkl_stutter_thread *t), void *ctx)
{
    static struct {
        struct lkl_native_thread native;
        struct lkl_endpoint *ep;
    } look[LKL_PF_SAMPLE_CAP];
    static u32 cursor;
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    unsigned int i, n = 0;
    u32 user = 0, first;

    if (!proc_g.ready)
        return;
    proc_lock();
    first = cursor;
    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext) {
            struct lkl_stutter_thread t;

            if (ep->td == NULL || ep->magic != LKL_EP_MAGIC || !lkl_pf_target_for(&ep->kt) || ep->kt.linux_tid <= 0)
                continue;
            t.tid = (u32)ep->kt.linux_tid;
            t.tgid = (u32)ep->kt.linux_tgid;
            t.cpu = 0;
            t.rip = 0;
            t.in_entry = lkl_vec_inflight(&ep->kt, &t.kind, &t.nr, &t.a0, &t.a1, t.comm);
            if (t.in_entry || __atomic_load_n(&ep->kt.in_entry, __ATOMIC_ACQUIRE)) {
                t.state = LKL_STUTTER_IN_LINUX;
                fn(ctx, &t);
                continue;
            }
            if (user++ < first || n == LKL_PF_SAMPLE_CAP)
                continue;
            look[n].native = ep->kt.native;
            look[n].ep = ep;
            __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
            n++;
        }
    cursor = first + n < user ? first + n : 0;
    proc_unlock();
    for (i = 0; i < n; i++) {
        const struct lkl_native_thread *id = &look[i].native;
        struct lkl_stutter_thread t;
        void *p;

        if (id->tid != 0 && (p = vec_native_lock(id)) != NULL) {
            void *td = id->td;
            struct lkl_ktask *kt = vec_ktask_of(td);

            if (vec_usable(kt) && kt->linux_tid > 0) {
                const u32 state = __atomic_load_n(&FLD32(td, VK->thread_td_state), __ATOMIC_RELAXED);

                t.tid = (u32)kt->linux_tid;
                t.tgid = (u32)kt->linux_tgid;
                t.cpu = __atomic_load_n(&FLD32(td, VK->thread_td_oncpu), __ATOMIC_RELAXED) & 0xffu;
                t.rip = 0;
                {   /* In user mode: every kernel entry from it, a timer interrupt too, writes its registers at the top of this thread's kernel stack, where td_frame points. */
                    void *tf = (void *)(unsigned long)__atomic_load_n(&FLD64(td, VK->thread_td_frame), __ATOMIC_RELAXED);

                    if (tf != NULL && (TF64(tf, tf_cs) & 3u) == 3u)
                        t.rip = TF64(tf, tf_rip);
                }
                t.state = state == LKL_TARGET_TDS_RUNNING ? LKL_STUTTER_RUNNING :
                          state == LKL_TARGET_TDS_RUNNING - 1 || state == LKL_TARGET_TDS_RUNNING - 2 ? LKL_STUTTER_QUEUED : LKL_STUTTER_OFF;      /* RUNQ, CAN_RUN */
                t.in_entry = 0;
                (void)lkl_vec_inflight(kt, &t.kind, &t.nr, &t.a0, &t.a1, t.comm);
                fn(ctx, &t);
            }
            proc_punlock(p);
        }
        proc_ep_put(look[i].ep);
    }
}

void
lkl_proc_pf_sample_stats(struct lkl_proc_pf_sample_stats *out)
{
    out->ticks = __atomic_load_n(&pf_samp.ticks, __ATOMIC_RELAXED);
    out->pinned = __atomic_load_n(&pf_samp.pinned, __ATOMIC_RELAXED);
    out->cursor = __atomic_load_n(&pf_samp.cursor, __ATOMIC_RELAXED);
    out->total = __atomic_load_n(&pf_samp.total, __ATOMIC_RELAXED);
    out->over_probe_max = __atomic_load_n(&pf_samp.over, __ATOMIC_RELAXED);
    out->laps = __atomic_load_n(&pf_samp.laps, __ATOMIC_RELAXED);
}
#endif

void
proc_plock(void *proc)
{
    VI->mtx_lock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
}

void
proc_punlock(void *proc)
{
    VI->mtx_unlock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
}

/* ---- WAIT wakeups --------------------------------------------------------------------------------- */

void
proc_bump_exit_gen(void)
{
    if (proc_g.wait_mtx == NULL)
        return;
    VI->mtx_lock_flags_((u8 *)proc_g.wait_mtx + VK->mtx_mtx_lock, 0, "lkl", 0);
    proc_g.exit_gen++;
    VI->mtx_unlock_flags_((u8 *)proc_g.wait_mtx + VK->mtx_mtx_lock, 0, "lkl", 0);
    VI->wakeup(&proc_g.exit_gen);
}
#ifdef LKL_SMP
unsigned int
lkl_proc_guest_priority_apply(void *handle, lkl_u64 generation,
			      struct lkl_host_priority *priority)
{
	struct lkl_eproc *pr;
	struct lkl_endpoint *ep;
	unsigned int applied = 0;

	__atomic_add_fetch(&priority_inflight, 1, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&priority_open, __ATOMIC_SEQ_CST) ||
	    lkl_host_is_dead() || lkl_host_pri_apply == NULL)
		goto done;
	proc_lock();
	if (proc_g.stopping || lkl_host_is_dead())
		goto out;
	for (pr = proc_g.live; pr != NULL; pr = pr->next)
		for (ep = pr->eps; ep != NULL; ep = ep->enext) {
			if (ep->handle != handle ||
			    ep->handle_generation != generation ||
			    ep->td == NULL || ep->priority_retired ||
			    __atomic_load_n(&ep->state, __ATOMIC_ACQUIRE) < EP_QUEUED ||
			    __atomic_load_n(&ep->state, __ATOMIC_ACQUIRE) > EP_RUNNING)
				continue;
			/* A native SIGKILL can bypass vec EXIT and leave a stale
			 * endpoint until the reaper.  Do not dereference ep->td
			 * without the target's own native identity/lifetime pin. */
			applied = lkl_host_pri_apply(ep->td, ep->bsd_tid,
						     pr->bsd_pid, priority);
			goto out;
		}
out:
	proc_unlock();
done:
	__atomic_sub_fetch(&priority_inflight, 1, __ATOMIC_SEQ_CST);
	return applied;
}
#endif

static void proc_dead_sweep(void);

/* An endpoint unbound its exited Linux task: every release that found the task still bound can go again. */
void
proc_unbind_event(void)
{
    struct handle_rec *r;
    unsigned n = 0;

    if (!proc_g.ready)
        return;
    proc_lock();
    proc_g.unbind_gen++;
    __atomic_store_n(&proc_g.drain_req, 1, __ATOMIC_RELEASE);       /* a task of the launcher may be a zombie now */
    while ((r = proc_g.release_busy) != NULL) {
        proc_g.release_busy = r->next;
        r->next = proc_g.release_q;
        proc_g.release_q = r;
        n++;
    }
    proc_unlock();
    while (n--)
        PHOST->sem_up(proc_g.release_sem);
    PHOST->sem_up(proc_g.release_sem);                              /* the drain request (release_main) */
    proc_umh_event();                                               /* UMH_WAIT_PROC helpers (the umh launcher's children) */
}

void
lkl_proc_wake_waiters(void)
{
    proc_bump_exit_gen();
    if (lkl_host_is_dead())
        proc_dead_sweep();
}

/* ---- endpoint records ------------------------------------------------------------------------------- */

/* Run fn(arg) so that a DEAD/HALT unwind inside it lands HERE instead of ending the calling thread at its kthread trampoline.  Needed wherever
 * a teardown path that must finish its accounting (the reaper, the orphan thread) calls something that can hit a host wait: a contended host
 * mutex (the stack pool) or a lease wait (Linux detach) unwinds under DEAD without returning.  Returns 1 when fn completed, 0 when it was
 * unwound (its effects are partial: the caller must not depend on them).  A thread with no host record has no entry frame and no unwind
 * (host_dead_unwind would park it instead): fn then runs bare. */
struct nounwind_run {
    void (*fn)(void *);
    void *arg;
    volatile int ran;
};

static void
nounwind_body(void *a)
{
    struct nounwind_run *r = a;

    r->ran = 1;
    r->fn(r->arg);
}

int
proc_call_nounwind(void (*fn)(void *), void *arg)
{
    struct lkl_host_entry fe;
    struct nounwind_run r;

    r.fn = fn;
    r.arg = arg;
    r.ran = 0;
    if (lkl_host_entry_run(&fe, nounwind_body, &r) == LKL_HOST_ENTRY_NORMAL)
        return 1;
    if (!r.ran) {
        fn(arg);
        return 1;
    }
    return 0;
}

static void
stack_free_body(void *a)
{
    struct lkl_endpoint *ep = a;

    lkl_host_stack_free(&ep->stack);
}

void
proc_ep_release_resources(struct lkl_endpoint *ep)
{
    if (ep->stack_valid) {
        /* Unwound inside the pool lock (HALT with many endpoints leaving at once): the stack is lost to the pool, not to the accounting - the
         * host layer already dropped it from its live count and RESET unmaps the RAM.  What must not be lost is the caller's remaining work. */
        (void)proc_call_nounwind(stack_free_body, ep);
        ep->stack_valid = 0;
    }
}

void
proc_ep_link(struct lkl_eproc *pr, struct lkl_endpoint *ep)
{
    proc_lock();
    ep->enext = pr->eps;
    pr->eps = ep;
    ep->linked = 1;
#ifndef PROC_TEST_PR_REF_MUTANT                             /* host-test mutant (run.sh header): the endpoint holds no reference, the record dies with its reaper */
    ep->pr_ref = 1;
    pr->refs++;                                             /* the endpoint pins its process record until the endpoint itself is freed */
#endif
    proc_unlock();
}

void
proc_pr_put(struct lkl_eproc *pr)
{
    int last;

    proc_lock();
    last = --pr->refs == 0;
    proc_unlock();
    if (last) {
        proc_vp_drop(pr);                                   /* Linux has dropped the mm by now: nobody references the record any more */
        proc_free(pr);
    }
}

void
proc_ep_unlink(struct lkl_endpoint *ep)
{
    struct lkl_endpoint **pp;

    proc_lock();
    if (ep->linked) {
        for (pp = &ep->pr->eps; *pp != NULL; pp = &(*pp)->enext)
            if (*pp == ep) {
                *pp = ep->enext;
                break;
            }
        ep->linked = 0;
    }
    proc_unlock();
}

#ifdef LKL_SMP
static void
proc_priority_dead_exit(void *td, struct lkl_ktask *kt)
{
    struct lkl_endpoint *ep = proc_ep_of_kt(kt);

    if (ep->td != td)
        return;
    /* Exclude priority delivery before native exit, but leave the endpoint
     * linked so the reaper can retire its host record and release its stack
     * and process reference. */
    proc_lock();
    ep->priority_retired = 1;
    proc_unlock();
}
#endif

/* A put (or a reference grab) on an endpoint that was already freed: its chunk may belong to anyone by now (the 14.4 K5 vmcore: a struct ucred's cr_mtx sat on
 * the endpoint header, the second free then faulted inside the registry lock and the dying thread left it owned: FreeBSD panic).  Never touch the memory:
 * one ring line (first few only), no free, no count. */
static int
proc_ep_stale(const struct lkl_endpoint *ep, const char *what, const void *ra)
{
    static lkl_u32 logged;
    char line[100];
    unsigned n = 0, i;
    lkl_u64 v = (lkl_u64)(unsigned long)ra;
    unsigned seq;
    static const char pre[] = "core: stale endpoint ";

    if (__atomic_load_n(&ep->magic, __ATOMIC_ACQUIRE) == LKL_EP_MAGIC)
        return 0;
    seq = __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED);
    if (seq < 8) {
        char d[16];
        unsigned m = 0;

        for (i = 0; i + 1 < sizeof(pre); i++)
            line[n++] = pre[i];
        for (i = 0; what[i] != '\0' && n < sizeof(line) - 24; i++)
            line[n++] = what[i];
        line[n++] = ' '; line[n++] = 'r'; line[n++] = 'a'; line[n++] = '=';
        do {
            d[m++] = "0123456789abcdef"[v & 15];
            v >>= 4;
        } while (v != 0 && m < sizeof(d));
        while (m != 0)
            line[n++] = d[--m];
        line[n++] = '\n';
        lkl_host_log_write(line, (int)n);        /* ra = the caller's return address: absolute; blob base is in the 'core: BOOT ok base=' line */
    }
    return 1;
}

__attribute__((noinline)) void                              /* noinline: __builtin_return_address names the caller in the stale line */
proc_ep_put(struct lkl_endpoint *ep)
{
    struct lkl_eproc *pr;

    if (proc_ep_stale(ep, "put", __builtin_return_address(0)))
        return;
    if (__atomic_sub_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    __atomic_store_n(&ep->magic, 0, __ATOMIC_RELEASE);      /* before anything is released: a racing second put sees it */
    lkl_vec_ktask_unregister(&ep->kt);                      /* before the memory goes: no thread may trust a stale td_emuldata */
    proc_ep_release_resources(ep);
    if (ep->done != NULL)
        PHOST->sem_free(ep->done);
    pr = ep->pr_ref ? ep->pr : NULL;
    proc_free(ep);
    if (pr != NULL)
        proc_pr_put(pr);                                    /* after the endpoint: this may free the process record */
}

/* The creator's wait for the endpoint's start/failure report.  Every poster stores the state (EP_RUNNING / EP_FAILED) BEFORE its sem_up, so a return from the
 * semaphore without it is not the verdict (a stray unit, or the host wait returning early): log it and wait again, never act on it.  Acting on it let the
 * creator free pr while do_fork was still using it (double free of pr: the 14.4 K5 FreeBSD panic). */
void
proc_ep_wait_done(struct lkl_endpoint *ep)
{
    static lkl_u32 early;

    for (;;) {
        lkl_u32 st;

        PHOST->sem_down(ep->done);
        st = __atomic_load_n(&ep->state, __ATOMIC_ACQUIRE);
        if (st >= EP_RUNNING)
            return;
        if (__atomic_fetch_add(&early, 1, __ATOMIC_RELAXED) < 8) {
            char line[40] = "core: creator woke early state=";
            unsigned n = 31;

            line[n++] = (char)('0' + (st < 10 ? st : 9));
            line[n++] = '\n';
            lkl_host_log_write(line, (int)n);
        }
    }
}

/* refs = 2: the creator and the running thread. */
struct lkl_endpoint *
proc_ep_new(void *handle, void *owner, int action, const struct lkl_vec_regs *regs, const char *comm, int is_thread)
{
    struct lkl_endpoint *ep = proc_alloc(sizeof(*ep));
    struct lkl_et_identity id;
    unsigned i;

    if (ep == NULL) {
        proc_step_note(PS_EP_REC, LKL_ENOMEM);
        return NULL;
    }
    ep->refs = 2;
    ep->magic = LKL_EP_MAGIC;
    ep->handle = handle;
#ifdef LKL_SMP
    ep->handle_generation = lkl_external_task_handle_generation(handle);
#endif
    ep->owner = owner;
    ep->action = action;
    ep->is_thread = is_thread;
    ep->regs = *regs;
    for (i = 0; i + 1 < sizeof(ep->comm) && comm != NULL && comm[i] != '\0'; i++)
        ep->comm[i] = comm[i];
    ep->done = PHOST->sem_alloc(0);
    if (ep->done == NULL) {
        proc_step_note(PS_EP_SEM, LKL_ENOMEM);
        proc_free(ep);
        return NULL;
    }
    ep->linux_pid = lkl_external_task_get_identity(handle, &id) == 0 ? id.pid : 0;
    /* Trace identity: the caller-visible (namespace-relative) thread-group id, which is what a guest's $$ shows, and the task id. */
    ep->kt.linux_tgid = ep->linux_pid != 0 ? (id.ns_pid > 0 ? id.ns_pid : id.thread_group_id) : 0;
    ep->kt.linux_tid = ep->linux_pid != 0 ? id.tid : 0;
#if defined(LKL_PF) && LKL_PF
    ep->kt.pf_global_tgid = ep->linux_pid != 0 ? (u32)id.thread_group_id : 0;
#endif
    if (lkl_host_stack_alloc(&ep->stack) != 0) {
        proc_step_note(PS_EP_STACK, LKL_ENOMEM);
        PHOST->sem_free(ep->done);
        proc_free(ep);
        return NULL;
    }
    ep->stack_valid = 1;
    ep->kt.handle = handle;
    ep->kt.stack_base = ep->stack.base;
    ep->kt.stack_size = ep->stack.size;
    if (lkl_vec_ktask_register(&ep->kt) != 0) {
        proc_step_note(PS_EP_KTASK, LKL_ENOMEM);
        lkl_host_stack_free(&ep->stack);
        PHOST->sem_free(ep->done);
        proc_free(ep);
        return NULL;
    }
    return ep;
}

/* ---- Linux task handles awaiting the Linux reap ----------------------------------------------------- */

int
proc_handle_add(int linux_pid, void *handle)
{
    struct handle_rec *hr = proc_alloc(sizeof(*hr));

    if (hr == NULL)                                         /* best effort: a leaked handle until RESET */
        return -1;
    hr->linux_pid = linux_pid;
    hr->handle = handle;
    proc_lock();
    hr->next = proc_g.handles;
    proc_g.handles = hr;
    proc_unlock();
    return 0;
}

/* Drop the registry record of a handle that never reached its reap (a creation that failed after proc_handle_add).  Must run BEFORE the
 * rollback frees the handle, so a stale record can never match a later handle at the same address. */
void
proc_handle_forget(void *handle)
{
    struct handle_rec **pp, *r;

    proc_lock();
    for (pp = &proc_g.handles; (r = *pp) != NULL; pp = &r->next)
        if (r->handle == handle) {
            *pp = r->next;
            break;
        }
    proc_unlock();
    if (r != NULL)
        proc_free(r);
}

void
lkl_proc_note_reaped(void *handle)
{
    struct handle_rec **pp, *r;

    if (!proc_g.ready || handle == NULL)
        return;
    proc_lock();
    for (pp = &proc_g.handles; (r = *pp) != NULL; pp = &r->next)
        if (r->handle == handle) {
            *pp = r->next;
            r->next = proc_g.release_q;
            proc_g.release_q = r;
            break;
        }
    proc_unlock();
    if (r != NULL)
        PHOST->sem_up(proc_g.release_sem);
}

/* The release is a Linux call through the lease: a DEAD/HALT landing between the lkl_host_is_dead() test and the call unwinds the calling kthread
 * out of the middle of release_main, and the record it had just taken off the queue (r) was then in no list at all - leaked (and the loop's
 * accounting with it).  Run it in a private frame; after an unwind Linux is gone, rc stays 0 and the record is freed like any other. */
struct rel_run {
    void *handle;
    int rc;
};

static void
release_body(void *a)
{
    struct rel_run *r = a;

    r->rc = lkl_external_task_release(r->handle);
}

static int
release_linux(void *handle)
{
    struct rel_run r;

    r.handle = handle;
    r.rc = 0;
    (void)proc_call_nounwind(release_body, &r);
    return r.rc;
}

static void
release_main(void *arg)
{
    struct handle_rec *r;
    lkl_u32 gen;

    (void)arg;
    for (;;) {
        PHOST->sem_down(proc_g.release_sem);
        if (__atomic_exchange_n(&proc_g.drain_req, 0, __ATOMIC_ACQ_REL) != 0)
            proc_launcher_drain();
        proc_lock();
        r = proc_g.release_q;
        if (r != NULL)
            proc_g.release_q = r->next;
        gen = proc_g.unbind_gen;
        proc_unlock();
        if (r == NULL) {
            if (proc_g.stopping)
                break;
            continue;
        }
        if (!lkl_host_is_dead()) {                          /* no Linux after DEAD/HALT: RESET drops the tasks */
            int rc = release_linux(r->handle);

            /* EBUSY: Linux reaped the zombie (the parent's wait4) before its endpoint unbound the task after the EXIT
             * lifecycle, so the handle is not releasable yet.  Dropping the record here leaked the handle, its task_struct
             * references and one of the kernel's thread-cap reservations (360) per such child: a guest fork loop hit
             * EAGAIN after ~320 children.  Park it; the unbind event (proc_unbind_event) puts it back on the queue.  An
             * unbind that happened between the attempt and the parking is seen through unbind_gen and re-queues at once. */
            if (rc == -16 && !proc_g.stopping) {
                proc_lock();
                if (proc_g.unbind_gen != gen) {
                    r->next = proc_g.release_q;
                    proc_g.release_q = r;
                    proc_unlock();
                    PHOST->sem_up(proc_g.release_sem);
                } else {
                    r->next = proc_g.release_busy;
                    proc_g.release_busy = r;
                    proc_unlock();
                }
                continue;
            }
        }
        PST(handles_released);
        proc_free(r);
    }
}

/* ---- lkl-sig: move signals between Linux and native thread context --------------------------------------- */

static void
kick_callout(void *arg)
{
    PHOST->sem_up(arg);
}

void
proc_kick_notifier(void *opaque)
{
    struct lkl_endpoint *ep = opaque, *old;

    /* Linux calls with spin locks held and interrupts disabled. The
     * callback can publish work and arm a native callout, but must not
     * do a tdfind, take PROC_LOCK, or post a contended host semaphore. */
    if (lkl_host_is_dead() || !__atomic_load_n(&proc_g.kick_open, __ATOMIC_SEQ_CST))
        return;
    __atomic_add_fetch(&proc_g.kick_users, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&proc_g.kick_open, __ATOMIC_SEQ_CST) &&
        lkl_vec_kick_defer(&ep->kt) &&
        !__atomic_exchange_n(&ep->kick_queued, 1, __ATOMIC_ACQ_REL)) {
        __atomic_add_fetch(&ep->refs, 1, __ATOMIC_RELAXED);
        old = __atomic_load_n(&proc_g.kick_head, __ATOMIC_RELAXED);
        do {
            ep->kick_next = old;
        } while (!__atomic_compare_exchange_n(&proc_g.kick_head, &old, ep, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
        if (old == NULL)
            (void)VI->callout_reset_sbt_on(proc_g.kick_callout, 1, 0, kick_callout, proc_g.kill_sem, -1, 0);
    }
    __atomic_sub_fetch(&proc_g.kick_users, 1, __ATOMIC_SEQ_CST);
}

static void
proc_kick_drain(void)
{
    struct lkl_endpoint *ep, *next;

    for (ep = __atomic_exchange_n(&proc_g.kick_head, NULL, __ATOMIC_ACQUIRE); ep != NULL; ep = next) {
        next = ep->kick_next;
        __atomic_store_n(&ep->kick_queued, 0, __ATOMIC_RELEASE);
        if (!lkl_host_is_dead())
            lkl_vec_kick(&ep->kt);
        proc_ep_put(ep);
    }
}

/* vec_ops->kill_task: called on the sleeping thread right after it left a host sleep (no sleeping, no allocation, no
 * BSD lock): a lock-free push of the endpoint (one reference held) and a semaphore post. */
void
proc_kill_task(struct lkl_ktask *kt)
{
    struct lkl_endpoint *ep = proc_ep_of_kt(kt);
    struct lkl_endpoint *old;

    if (proc_ep_stale(ep, "kill", __builtin_return_address(0)))
        return;
    if (__atomic_exchange_n(&ep->kill_queued, 1, __ATOMIC_ACQ_REL))
        return;
    __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
    old = __atomic_load_n(&proc_g.kill_head, __ATOMIC_RELAXED);
    do {
        ep->knext = old;
    } while (!__atomic_compare_exchange_n(&proc_g.kill_head, &old, ep, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    PHOST->sem_up(proc_g.kill_sem);
}

/* Every queued endpoint holds a reference taken by proc_kill_task: it must be put whatever happens, or the endpoint (its stack and its done
 * semaphore) is never released and the host layer cannot be finished (lkl_host_fini: a task stack is still live).  Two ways it was lost under
 * DEAD/HALT: the lkl-sig kthread unwound at its sem_down with kills still queued (nothing else drained proc_g.kill_head), or unwound inside the
 * Linux call with the rest of its chain unprocessed.  proc_kill_drain() is the one place that consumes the list (lkl-sig, the dead sweep and fini);
 * the Linux call runs in a private frame. */
struct kill_run {
    struct lkl_endpoint *ep;
    const struct lkl_vec_siginfo *si;
};

static void
kill_body(void *a)
{
    struct kill_run *r = a;

#ifdef LKL_SMP
    (void)lkl_external_task_queue_signal_checked(r->ep->handle, r->ep->handle_generation, r->si);
#else
    (void)lkl_external_task_queue_signal(r->ep->handle, r->si);
#endif
}

static void
kill_linux(struct lkl_endpoint *ep, const struct lkl_vec_siginfo *si)
{
    struct kill_run r;

    r.ep = ep;
    r.si = si;
    (void)proc_call_nounwind(kill_body, &r);
}

/* Consume the whole kill list: SIGKILL the Linux group of each live endpoint (only while Linux runs) and drop its reference. */
static void
proc_kill_drain(void)
{
    struct lkl_endpoint *ep, *next;
    struct lkl_vec_siginfo si;
    unsigned i;

    for (ep = __atomic_exchange_n(&proc_g.kill_head, NULL, __ATOMIC_ACQUIRE); ep != NULL; ep = next) {
        next = ep->knext;
        if (__atomic_load_n(&ep->state, __ATOMIC_ACQUIRE) != EP_EXITED) {
            for (i = 0; i < sizeof(si); i++)
                ((u8 *)&si)[i] = 0;
            si.signo = 9;                                   /* Linux SIGKILL; the kernel targets the thread group */
            if (!lkl_host_is_dead())
                kill_linux(ep, &si);
            PST(sig_kills_queued);
        }
        proc_ep_put(ep);
    }
}

static void
sig_main(void *arg)
{
    (void)arg;
    for (;;) {
        PHOST->sem_down(proc_g.kill_sem);
        if (__atomic_load_n(&proc_g.kick_head, __ATOMIC_ACQUIRE) == NULL &&
            __atomic_load_n(&proc_g.kill_head, __ATOMIC_ACQUIRE) == NULL && proc_g.stopping)
            break;
        proc_kick_drain();
        proc_kill_drain();
    }
}

/* ---- the lkl-spawn kthread -------------------------------------------------------------------------- */

static void
spawn_fail(struct lkl_endpoint *ep, int err)
{
    ep->error = err;
    __atomic_store_n(&ep->spawn_failed, 1, __ATOMIC_RELEASE);   /* ownership of pr passes to the creator; no child exists and do_fork returns right after the post */
    __atomic_store_n(&ep->state, EP_FAILED, __ATOMIC_RELEASE);
    PST(endpoints_failed);
    PHOST->sem_up(ep->done);
}

/* ---- pre-forked children ----------------------------------------------------------------------------- */

#if LKL_CORE_TEST
extern void host_test_famine_wait(void *site, unsigned long size) __attribute__((weak));      /* the stall model's page famine (host.c) */
#endif

/* fork1 of one RFSTOPPED child of the kproc: the PASID of its fork copy is given back, the BOOT credentials set, nothing else (no emuldata, not on a run queue).  Returns 0 and the process in
 * *p2out, or the FreeBSD errno (already noted by proc_start_failed).  Any kthread of the kproc may call it, one at a time (fork_gated). */
static int
fork_stopped_child(void *td, void **p2out)
{
    void *kproc = lkl_host_kproc();
    u64 frbuf[16];
    void *p2 = NULL, *td2;
    int err;
    unsigned i;

    /* R5 / the acceptance counter: fork1 is only ever called with a thread of the kproc "lkl" as parent. */
    if (kproc == NULL || TD_PROC(td) != kproc) {
        PST(fork1_wrong_parent);
        proc_step_note(PS_FORK_OTHER, LKL_EPERM);
        return LKL_EPERM;
    }
    if (VK->sizeof_fork_req == 0 || VK->sizeof_fork_req > sizeof(frbuf)) {
        proc_step_note(PS_FORK_OTHER, LKL_EINVAL);
        return LKL_EINVAL;
    }
    for (i = 0; i < sizeof(frbuf) / sizeof(frbuf[0]); i++)
        frbuf[i] = 0;
    /* The kproc's sigacts must not make exit1 reparent the child (PS_NOCLDWAIT | PS_CLDSIGIGN): proc_init cleared them once, but the console showed the flag back (0x1) after BOOT, so it is cleared
     * again under the lock right before every fork, and a recurrence is logged (once per BOOT: PST). */
    {
        void *ps = FLDPTR(kproc, VK->proc_p_sigacts);
        u32 f;

        VI->mtx_lock_flags_(vec_ps_lock(ps), 0, "lkl", 0);
        f = FLD32(ps, VK->sigacts_ps_flag);
        FLD32(ps, VK->sigacts_ps_flag) = f & ~(VK->k_PS_NOCLDWAIT | VEC_BSD_PS_CLDSIGIGN);
        VI->mtx_unlock_flags_(vec_ps_lock(ps), 0, "lkl", 0);
        if ((f & (VK->k_PS_NOCLDWAIT | VEC_BSD_PS_CLDSIGIGN)) != 0 && !proc_g.nocld_logged) {
            char line[64] = "core: kproc sigacts flag was set before fork: ";
            unsigned n = 46;

            line[n++] = (char)('0' + (f & 7));
            line[n++] = '\n';
            proc_g.nocld_logged = 1;
            lkl_host_log_write(line, (int)n);
        }
    }
    FLD32(frbuf, VK->fork_req_fr_flags) = P_RFPROC | P_RFCFDG | P_RFSTOPPED;
    FLD32(frbuf, VK->fork_req_fr_pages) = 0;
    FLDPTR(frbuf, VK->fork_req_fr_procp) = &p2;
    {
#if LKL_NATIVE_VM_RETRY
        unsigned delay = 1;
#endif
        for (;;) {
            lkl_u64 ft0 = proc_step_tsc();
            int injected = PROC_INJECT(PI_FORK1);

            p2 = NULL;
            if (!injected && proc_pasid_wait() != 0) {          /* no PASID: Sony's vmspace_fork would lose a page-table-pool page (proc_start.c), so it is not called */
                err = LKL_ENOMEM;
                break;
            }
#if LKL_CORE_TEST
            if (host_test_famine_wait != NULL)
                host_test_famine_wait(NULL, 1ul << 20);       /* the stall model's famine: a fork1 needs a kstack, a vmspace, pmap pages */
#endif
            PST(fork1_calls);
            err = injected ? LKL_ENOMEM : VI->fork1(td, frbuf);
            proc_step_fork1(ft0, err != 0 || p2 == NULL);
#if LKL_NATIVE_VM_RETRY
            if (err == LKL_ENOMEM && p2 == NULL && !injected && delay <= 1024 &&
                !__atomic_load_n(&proc_g.stopping, __ATOMIC_ACQUIRE) && !lkl_host_is_dead()) {
                PST(fork1_retries);
                proc_native_vm_retry_pause(delay);
                delay <<= 1;
                continue;
            }
            if (err == LKL_ENOMEM && p2 == NULL && !injected)
                PST(fork1_retry_failed);
#endif
            break;
        }
    }
    if (err != 0 || p2 == NULL)
        return proc_start_failed(PS_FORK1, err != 0 ? err : LKL_EINVAL);
    proc_pasid_drop(FLDPTR(p2, VK->proc_p_vmspace));            /* the fork copy needs no PASID: back at once, before the child can run (and before the next fork1 reads the table) */
    td2 = FLDPTR(p2, VK->proc_p_threads);
    if (proc_g.cred != NULL)
        (void)VI->endpoint_cred_set(p2, td2, proc_g.cred);
    *p2out = p2;
    return 0;
}

/* One fork1 at a time across the kthreads that call fork_stopped_child (a sem as the lock: the holder may sleep in fork1 for as long as the host has no pages). */
static int
fork_gated(void *td, void **p2out)
{
    int err;

    if (proc_g.fork_gate != NULL)
        PHOST->sem_down(proc_g.fork_gate);
    err = fork_stopped_child(td, p2out);
    if (proc_g.fork_gate != NULL)
        PHOST->sem_up(proc_g.fork_gate);
    return err;
}

#if defined(LKL_PROC_TEST) || LKL_CORE_TEST
int proc_test_spares = -1;                                      /* tests: the number of parked children wanted (-1 = PROC_SPARES; 0 = no pre-forking) */
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }
#endif

static unsigned
spare_target(void)
{
#if defined(LKL_PROC_TEST) || LKL_CORE_TEST
    if (proc_test_spares >= 0)
        return (unsigned)proc_test_spares < PROC_SPARES ? (unsigned)proc_test_spares : PROC_SPARES;
    {
        unsigned long n = lkl_core_user_option("proc_spares", PROC_SPARES);      /* test blobs: proc_spares=0 is the A side of the stall comparison */

        return n < PROC_SPARES ? (unsigned)n : PROC_SPARES;
    }
#endif
    return PROC_SPARES;
}

/* A parked child's only code: leave.  Runs in the child on its first schedule (fork_trampoline), as the vanilla FreeBSD process it still is: no emuldata, no Linux task. */
static void
spare_exit(void *arg, void *frame)
{
    (void)arg;
    (void)frame;
    VI->exit1(vec_curthread(), 0, 0);
}

/* A child that fork1 made and no endpoint will own (a parked spare at fini, a start that failed after fork1): make it run spare_exit.  Nothing else ever schedules it, so without this it
 * stays RFSTOPPED for ever and the kproc never loses its child.  The zombie is reaped by lkl-reap (nstray makes it wait; no live record exists, reap_detach finds none and just frees it). */
static void
spare_dispose(void *p2)
{
    void *td2, *pinned;
    struct lkl_native_thread id;

    proc_lock();
    td2 = FLDPTR(p2, VK->proc_p_threads);
    id = (struct lkl_native_thread){ td2, FLD32(td2, VK->thread_td_tid), (s32)FLD32(p2, VK->proc_p_pid), NULL };
    pinned = vec_native_lock(&id);
    if (pinned != p2) {                                         /* gone already (killed from outside): nothing of ours is left */
        if (pinned != NULL)
            proc_punlock(pinned);
        proc_unlock();
        return;
    }
    VI->thread_lock_flags_(td2, 0, "lkl", 0);
    if (FLD32(td2, VK->thread_td_state) != 0) {                 /* not the unborn child fork1 hands over: leave it to whoever runs it */
        VI->mtx_unlock_spin_flags_(proc_td_lockword(td2), 0, "lkl", 0);
        proc_punlock(p2);
        proc_unlock();
        return;
    }
    proc_g.nstray++;                                            /* before it can exit: the reaper must already be waiting for it */
    VI->cpu_fork_kthread_handler(td2, (void (*)(void *))(void *)spare_exit, NULL);
    FLD32(td2, VK->thread_td_state) = VK->k_TDS_CAN_RUN;
    VI->sched_add(td2, P_SRQ_BORING | (int)VK->k_SRQ_HOLDTD);
    VI->mtx_unlock_spin_flags_(proc_td_lockword(td2), 0, "lkl", 0);
    proc_punlock(p2);
    proc_unlock();
    (void)__atomic_add_fetch(&proc_g.spare_disposed, 1, __ATOMIC_RELAXED);
    PHOST->sem_up(proc_g.reap_sem);
}

/* Park a made child, or dispose it when parking is closed. */
static void
spare_put(void *p2)
{
    int closed;

    proc_lock();
    closed = proc_g.spare_closed || proc_g.stopping || proc_g.nspare >= PROC_SPARES;
    if (!closed)
        proc_g.spare_p[proc_g.nspare++] = p2;
    proc_unlock();
    if (closed)
        spare_dispose(p2);
    else
        (void)__atomic_add_fetch(&proc_g.spare_made, 1, __ATOMIC_RELAXED);
}

/* The oldest parked child, or 0.  Wakes lkl-fork to make the next one. */
static int
spare_take(void **p2out)
{
    void *p = NULL;
    unsigned i;

    proc_lock();
    if (proc_g.nspare != 0) {
        p = proc_g.spare_p[0];
        for (i = 1; i < proc_g.nspare; i++)
            proc_g.spare_p[i - 1] = proc_g.spare_p[i];
        proc_g.nspare--;
    }
    proc_unlock();
    if (p == NULL) {
        (void)__atomic_add_fetch(&proc_g.spare_miss, 1, __ATOMIC_RELAXED);
        return 0;
    }
    (void)__atomic_add_fetch(&proc_g.spare_hit, 1, __ATOMIC_RELAXED);
    if (proc_g.fork_sem != NULL)
        PHOST->sem_up(proc_g.fork_sem);
    *p2out = p;
    return 1;
}

/* Close parking and dispose every parked child (fini, dead sweep); idempotent. */
static void
spare_drain(void)
{
    void *p;

    for (;;) {
        proc_lock();
        proc_g.spare_closed = 1;
        p = proc_g.nspare != 0 ? proc_g.spare_p[--proc_g.nspare] : NULL;
        proc_unlock();
        if (p == NULL)
            break;
        spare_dispose(p);
    }
}

/* The lkl-fork kthread: keeps PROC_SPARES children parked.  Woken once the kproc catches signals, and by every take.  A fork1 that sleeps for host pages sleeps here, not in the creation that
 * needs a child: while the stall lasts the parked ones are used up, then creations wait for fork1 as before. */
static void
fork_main(void *arg)
{
    void *td = vec_curthread();

    (void)arg;
    for (;;) {
        int stop = 0;

        PHOST->sem_down(proc_g.fork_sem);
        for (;;) {
            void *p2 = NULL;
            int want;

            proc_lock();
            stop = proc_g.stopping;
            want = !stop && !proc_g.spare_closed && proc_g.nspare < spare_target() && __atomic_load_n(&proc_g.signals_ready, __ATOMIC_ACQUIRE);
            proc_unlock();
            if (!want || lkl_host_is_dead())
                break;
            if (fork_gated(td, &p2) != 0) {
                VI->pause_sbt("lklspare", 10 * PROC_SBT_10MS, 0, 0);      /* the next take or the next request tries again */
                break;
            }
            spare_put(p2);
        }
        if (stop || lkl_host_is_dead())
            break;
    }
}

static void
do_fork(struct lkl_endpoint *ep)
{
    void *td = vec_curthread();
    struct lkl_eproc *pr = ep->pr;
    void *p2 = NULL, *td2, *pinned;
    struct lkl_native_thread id;
    unsigned long long born = 0;
    int err;

    if (!spare_take(&p2)) {
        err = fork_gated(td, &p2);
        if (err != 0) {
            spawn_fail(ep, err);
            return;
        }
    }

    /* RFSTOPPED hands the creator its child before the child is on a run
     * queue. Capture identity before any subsequent rediscovery of the td. */
    td2 = FLDPTR(p2, VK->proc_p_threads);
    id = (struct lkl_native_thread){ td2, FLD32(td2, VK->thread_td_tid),
                                   (s32)FLD32(p2, VK->proc_p_pid), NULL };

    /* HALT takes g.lock then PROC_LOCK. Keep publication and enqueue in
     * the same critical section so HALT cannot signal a half-built child.
     * The native pin also excludes reuse independently of the live list. */
    proc_lock();
    pinned = vec_native_lock(&id);
    if (pinned != p2) {
        if (pinned != NULL)
            proc_punlock(pinned);
        proc_unlock();
        spawn_fail(ep, proc_start_failed(PS_START_DEAD, LKL_ENXIO));
        return;
    }
    VI->thread_lock_flags_(td2, 0, "lkl", 0);
    if (FLD32(td2, VK->thread_td_state) != 0) {
        VI->mtx_unlock_spin_flags_(proc_td_lockword(td2), 0, "lkl", 0);
        proc_punlock(p2);
        proc_unlock();
        spawn_fail(ep, proc_start_failed(PS_START_DEAD, LKL_ENXIO));
        return;
    }
    if (lkl_host_born_hook != NULL)
        born = lkl_host_born_hook(LKL_BORN_FORK1, td, td2, 0);
    FLDPTR(p2, VK->proc_p_sysent) = proc_g.vec;
    FLDPTR(p2, VK->proc_p_emuldata) = pr;
    lkl_vec_ktask_set_native(&ep->kt, td2, p2);
    FLDPTR(td2, VK->thread_td_emuldata) = &ep->kt;
    pr->proc = p2;
    pr->nthreads = 1;
    pr->bsd_pid = id.pid;
    ep->td = td2;
    ep->bsd_tid = id.tid;
    /* fork_trampoline calls the handler with (arg, trapframe). */
    VI->cpu_fork_kthread_handler(td2, (void (*)(void *))(void *)lkl_endpoint_start, ep);
    if (lkl_host_born_hook != NULL)
        (void)lkl_host_born_hook(LKL_BORN_FORK1, td, td2, born);
    if (lkl_host_cpu_hook != NULL)
        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_FORK1, td2, NULL);
    if (proc_g.vec_inc != NULL)
        proc_g.vec_inc();
    proc_g.nlive++;
    pr->forked = 1;
    pr->next = proc_g.live;
    proc_g.live = pr;
    __atomic_store_n(&ep->state, EP_FORKED, __ATOMIC_RELEASE);
    __atomic_store_n(&pr->runnable_set, 1, __ATOMIC_RELEASE);
    FLD32(td2, VK->thread_td_state) = VK->k_TDS_CAN_RUN;
    VI->sched_add(td2, P_SRQ_BORING | (int)VK->k_SRQ_HOLDTD);
    VI->mtx_unlock_spin_flags_(proc_td_lockword(td2), 0, "lkl", 0);
    proc_punlock(p2);
    proc_unlock();
    PHOST->sem_up(proc_g.reap_sem);
}

static void
spawn_main(void *arg)
{
    struct lkl_endpoint *ep;
    int stop;
    int signals_ready = 0;

    (void)arg;
    for (;;) {
        PHOST->sem_down(proc_g.spawn_sem);
        proc_lock();
        ep = proc_g.q_head;
        if (ep != NULL) {
            proc_g.q_head = ep->qnext;
            if (proc_g.q_head == NULL)
                proc_g.q_tail = NULL;
            ep->qnext = NULL;
            proc_g.spawning = 1;
        }
        stop = proc_g.stopping;
        proc_unlock();
        if (ep == NULL) {
            if (stop)
                break;
            continue;
        }
        /* This thread belongs to the kproc, unlike the BOOT caller. Fork1
         * inherits its signal dispositions; a failed setup leaves this
         * endpoint unstarted and is retried for the next request. */
        if (!signals_ready) {
            void *td = vec_curthread();
            int err = TD_PROC(td) == lkl_host_kproc()
                ? proc_catch_signals(td, 0) : LKL_EPERM;

            if (err != 0)
                spawn_fail(ep, proc_start_failed(PS_SIGNALS, err));
            else {
                signals_ready = 1;
                __atomic_store_n(&proc_g.signals_ready, 1, __ATOMIC_RELEASE);
                if (proc_g.fork_sem != NULL)
                    PHOST->sem_up(proc_g.fork_sem);          /* lkl-fork may start parking children */
            }
        }
        if (signals_ready)
            do_fork(ep);
        proc_lock();
        proc_g.spawning = 0;
        proc_unlock();
    }
}

/* ---- the lkl-reap kthread ----------------------------------------------------------------------------- */

/* Retire a vmspace projector: detach it from the Linux mm first (needed when another CLONE_VM process keeps the Linux
 * mm alive, so the mm-release notifier would never run for this opaque; BlobBuild kernel contract), outside BSD
 * proc/map locks, then free it.  EBUSY from destroy (Linux still releasing) leaves it for a later retry. */
static struct lkl_vmproj *
vp_retire(struct lkl_vmproj *vp)
{
    if (vp == NULL)
        return NULL;
    if (lkl_mm_vmproj_state(vp) == 1) {
        if (lkl_host_is_dead())                             /* Linux can no longer release it: do what its mm notifier would */
            (void)lkl_mm_ops.release(vp, lkl_mm_vmproj_mm_id(vp));
        else
            (void)lkl_ext_user_detach_vmspace(lkl_mm_vmproj_mm_id(vp), vp);
    }
    return lkl_mm_vmproj_destroy(vp) == 0 ? NULL : vp;
}

void
proc_vp_retire_old(struct lkl_vmproj **slot)
{
    *slot = vp_retire(*slot);
}

static void
vp_drop_body(void *a)
{
    struct lkl_eproc *pr = a;

    pr->vp = vp_retire(pr->vp);
    pr->vp_old = vp_retire(pr->vp_old);
}

/* vp_retire() detaches from Linux (lease wait) unless DEAD: DEAD arriving mid-call unwinds it.  Retry once after an unwind: DEAD is set now, so
 * the retry takes the release-without-Linux branch. */
void
proc_vp_drop(struct lkl_eproc *pr)
{
    if (!proc_call_nounwind(vp_drop_body, pr))
        (void)proc_call_nounwind(vp_drop_body, pr);
}

/* ---- the lkl-orphan kthread: Linux tasks whose FreeBSD thread died first (plan 3.4 / K3 kill -9) ------------------ */

static void orphan_complete(struct lkl_endpoint *ep);

void
proc_orphan_queue(struct lkl_endpoint *ep, int unbound)
{
    ep->orphan_unbound = (lkl_u32)unbound;
    ep->onext = NULL;
    if (lkl_host_is_dead()) {                               /* the lkl-orphan kthread is gone and Linux cannot run: just account it */
        __atomic_add_fetch(&proc_g.norphans, 1, __ATOMIC_ACQ_REL);
        PST(orphans_gone);
        orphan_complete(ep);
        return;
    }
    proc_lock();
    if (proc_g.orphan_tail != NULL)
        proc_g.orphan_tail->onext = ep;
    else
        proc_g.orphan_head = ep;
    proc_g.orphan_tail = ep;
    proc_unlock();
    __atomic_add_fetch(&proc_g.norphans, 1, __ATOMIC_ACQ_REL);
    PHOST->sem_up(proc_g.orphan_sem);
}

lkl_u32
lkl_proc_orphans_pending(void)
{
    return __atomic_load_n(&proc_g.norphans, __ATOMIC_ACQUIRE);
}

struct orphan_call {
    void *handle;
    long action;
};

static int
orphan_frame(void *arg)
{
    struct orphan_call *oc = arg;
    struct lkl_vec_regs regs;
    unsigned i;

    for (i = 0; i < sizeof(regs); i++)
        ((u8 *)&regs)[i] = 0;
    /* Exit-to-user work with SIGKILL pending: Linux runs do_exit and reports the EXIT lifecycle action. */
    oc->action = lkl_ext_user_resume(oc->handle, &regs);
    return 0;
}

static void
orphan_kill(void *handle)
{
    struct lkl_vec_siginfo si;
    unsigned i;

    for (i = 0; i < sizeof(si); i++)
        ((u8 *)&si)[i] = 0;
    si.signo = 9;                                           /* Linux SIGKILL for the thread group */
    (void)lkl_external_task_queue_signal(handle, &si);
}

/* Drive one orphaned Linux task through its exit.  The task is at the user boundary (the BSD thread can only die there:
 * its host sleeps are PCATCH sleeps that return instead of exiting, thread_suspend_check(return_instead)), so its kernel
 * stack is clean; this kthread binds it as its host thread, lets Linux process the pending SIGKILL on the dead thread's
 * LKL stack, acknowledges the EXIT action and unbinds.  Linux wait state stays authoritative: the zombie is reaped by
 * its Linux parent (SIGCHLD as usual), the handle is released by the reap notification. */
/* Rare-path diagnostic into the log ring: "core: orphan <what> <value>". */
static void
orphan_log(const char *what, int value)
{
    char line[64];
    unsigned n = 0, i;
    char digits[12];
    unsigned long v = value < 0 ? (unsigned long)(-(long)value) : (unsigned long)value;

    for (i = 0; "core: orphan "[i]; i++)
        line[n++] = "core: orphan "[i];
    for (i = 0; what[i] && n < 40; i++)
        line[n++] = what[i];
    line[n++] = ' ';
    if (value < 0)
        line[n++] = '-';
    i = 0;
    do {
        digits[i++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0 && i < sizeof(digits));
    while (i != 0)
        line[n++] = digits[--i];
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

static void
orphan_drive(struct lkl_endpoint *ep)
{
    struct lkl_et_lifecycle lc;
    struct orphan_call oc;
    void *h = ep->handle;
    int r, fr, tries, exited = 0;

    if (ep->orphan_unbound == 2 || lkl_host_is_dead()) {    /* PID 1: Linux ignores SIGKILL for init, see reap_finish; DEAD/HALT: no Linux */
        PST(orphans_gone);
        return;
    }
    (void)lkl_external_task_set_signal_notifier(h, NULL, NULL);     /* the kick target is dead */
    ep->kt.handle = h;                                      /* the LKL stack frame needs a usable ktask */
    orphan_kill(h);
    r = ep->orphan_unbound ? lkl_external_task_bind(h) : lkl_external_task_adopt_orphan(h);
    if (r < 0) {                                            /* EXITED / REAPED: Linux already ended the task */
        orphan_log(ep->orphan_unbound ? "bind" : "adopt", r);
        PST(orphans_gone);
        return;
    }
    PST(orphans_adopted);
    for (tries = 0; tries < 8 && !exited; tries++) {
        oc.handle = h;
        oc.action = 0;
        fr = lkl_vec_run_frame(&ep->kt, orphan_frame, &oc);
        if (fr != 0 || oc.action < 0)
            break;
        if (oc.action == LKL_EXT_USER_EXIT) {
            exited = 1;
            break;
        }
        orphan_kill(h);                                     /* nothing happened: signal again and retry */
    }
    if (exited && lkl_ext_user_take_lifecycle(h, &lc) == 0)
        (void)lkl_ext_user_lifecycle_started(h, LKL_EXT_USER_EXIT);
    (void)lkl_external_task_unbind(h);
    proc_unbind_event();
    if (exited)
        PST(orphans_exited);
    else
        PST(orphans_failed);
}

/* The endpoint's Linux task is done with (driven to exit, or Linux is gone): release the endpoint.  The last orphan of a
 * reaped process releases its projector (Linux has dropped the mm by now) and the record. */
static void
orphan_complete(struct lkl_endpoint *ep)
{
    struct lkl_eproc *pr = ep->pr;

    __atomic_store_n(&ep->state, EP_EXITED, __ATOMIC_RELEASE);
    proc_ep_release_resources(ep);
    if (pr != NULL) {                                       /* before the put below: the endpoint's reference keeps pr alive until then */
        proc_lock();
        pr->orphans--;
        proc_unlock();
    }
    proc_ep_put(ep);                                        /* the running-thread reference that never got dropped; the last reference of the whole process
                                                             * (reaped, every endpoint freed) frees the record and its projector in here */
    __atomic_sub_fetch(&proc_g.norphans, 1, __ATOMIC_ACQ_REL);
}

/* orphan_drive() calls into Linux outside any entry frame; a host sleep in there under DEAD/HALT unwinds the thread to its kthread trampoline, which
 * ends the thread and would leak the endpoint's orphan accounting (proc_fini busy orphans=1, teardown EBUSY).  Run it in its own entry frame so the
 * unwind lands here and the endpoint is released like any other dead-mode orphan. */
static void
orphan_drive_body(void *arg)
{
    orphan_drive((struct lkl_endpoint *)arg);
}

static void
orphan_main(void *arg)
{
    struct lkl_endpoint *ep;

    (void)arg;
    for (;;) {
        PHOST->sem_down(proc_g.orphan_sem);
        proc_lock();
        ep = proc_g.orphan_head;
        if (ep != NULL) {
            proc_g.orphan_head = ep->onext;
            if (proc_g.orphan_head == NULL)
                proc_g.orphan_tail = NULL;
            ep->onext = NULL;
        }
        proc_unlock();
        if (ep == NULL) {
            if (proc_g.stopping)
                break;
            continue;
        }
        {
            struct lkl_host_entry fe;

            (void)lkl_host_entry_run(&fe, orphan_drive_body, ep);    /* LKL_HOST_ENTRY_DEAD: unwound mid-drive, complete it all the same */
        }
        orphan_complete(ep);
    }
}

/* sv_thread_detach: a sibling thread suicides at the user boundary because another thread is exiting the process.  The task
 * is idle in user mode: unbind it cleanly here, then the adopter kills it.
 * The two Linux calls go through lease/host waits that DEAD/HALT unwinds, and this hook runs on the dying endpoint thread with no entry frame of
 * its own: unwound there the thread was PARKED for good (host_dead_unwind with no frame: nparked, the process never exits, HALT EBUSY) with the
 * endpoint still linked.  Run them in a private frame; after an unwind Linux is gone, the endpoint is simply released as a dead-mode orphan. */
struct detach_run {
    struct lkl_endpoint *ep;
    int unbound;
};

static void
detach_linux_body(void *a)
{
    struct detach_run *r = a;

    (void)lkl_external_task_set_signal_notifier(r->ep->handle, NULL, NULL);
    r->unbound = lkl_external_task_unbind(r->ep->handle) == 0;
}

void
proc_thread_detach(void *td, struct lkl_ktask *kt)
{
    struct lkl_endpoint *ep = proc_ep_of_kt(kt);
    struct detach_run run;

    PST(thread_detaches);
    run.ep = ep;
    run.unbound = 0;
    (void)proc_call_nounwind(detach_linux_body, &run);      /* unwound: unbound stays 0 (DEAD: nothing will be driven) */
#ifndef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    ep->kt.handle = NULL;                                   /* ep->handle stays for the adopter; the vec layer sees no task */
    proc_lock();
    ep->pr->nthreads--;
    ep->pr->orphans++;
    proc_unlock();
    proc_ep_unlink(ep);
    lkl_host_thread_forget();
#ifdef LKL_SMP
    FLDPTR(td, VK->thread_td_emuldata) = NULL;
#endif
    PST(abandoned_endpoints);
    proc_orphan_queue(ep, run.unbound);
}

/* ---- reaping ------------------------------------------------------------------------------------------------------ */

/* Phase 1, with the zombie still intact (kern_wait6 WNOWAIT): take the process off the live list and detach its endpoints
 * that never reported EXIT.  No Linux call and no host wait in here: the unlink is the point of no return (nlive stays up until
 * reap_finish), so nothing that can unwind the thread may run between the unlink and the hand-over to the caller. */
static struct lkl_eproc *
reap_detach(int bsd_pid, struct lkl_endpoint **eps_out)
{
    struct lkl_eproc **pp, *pr = NULL;
    struct lkl_endpoint *eps = NULL, *ep;

    proc_lock();
    for (pp = &proc_g.live; *pp != NULL; pp = &(*pp)->next)
        if ((*pp)->bsd_pid == bsd_pid) {
            pr = *pp;
            *pp = pr->next;
            /* nlive stays up until reap_finish has queued the orphans: nothing may look finished before that */
            /* Endpoints still listed never reported EXIT: FreeBSD ended the process first (SIGKILL of the last thread in
             * user mode: sigexit, no hook of ours runs; 11.4 has no sv_onexit). */
            eps = pr->eps;
            pr->eps = NULL;
            for (ep = eps; ep != NULL; ep = ep->enext) {
                ep->linked = 0;
                pr->orphans++;
            }
            break;
        }
    proc_unlock();
    *eps_out = eps;
    if (pr == NULL)
        return NULL;
    PST(reaped);
    if (eps != NULL)
        PST(exits_before_linux);
    return pr;
}

/* Clear the kick notifiers of the detached endpoints (Linux calls through DEAD-aware host waits).  The reaper is a kthread with no entry
 * frame of its own: a DEAD/HALT landing between the lkl_host_is_dead() test and the call unwound it right here, with the process already
 * off the live list, nlive never decremented and the zombie never freed (live=1 for ever, the dead-mode reaper then spinning on ECHILD).
 * Inside a private frame the unwind lands here and the reaper carries on without Linux. */
static void
reap_clear_notifiers(void *arg)
{
    struct lkl_endpoint *ep;

    for (ep = (struct lkl_endpoint *)arg; ep != NULL; ep = ep->enext) {
        if (lkl_host_is_dead())                             /* DEAD/HALT: Linux cannot kick anything any more */
            return;
        (void)lkl_external_task_set_signal_notifier(ep->handle, NULL, NULL);
    }
}

static void
reap_release_eps(struct lkl_endpoint *eps)
{
    struct lkl_host_entry fe;
    struct lkl_endpoint *ep;

    if (eps != NULL && !lkl_host_is_dead())
        (void)lkl_host_entry_run(&fe, reap_clear_notifiers, eps);          /* DEAD: unwound mid-call; nothing more to clear */
    /* Endpoints that never ran lkl_host_thread_forget() leave TLS bindings
     * behind. Only the last td is pinned by the zombie: pass the original
     * TID so a recycled sibling's td cannot select a live native thread. */
    for (ep = eps; ep != NULL; ep = ep->enext)
        lkl_host_thread_forget_dead(ep->td, ep->bsd_tid);
}

/* Phase 2, after the BSD process is gone. */
static void
reap_finish(struct lkl_eproc *pr, struct lkl_endpoint *eps)
{
    struct lkl_endpoint *ep, *next;

    if (proc_g.vec_dec != NULL)
        proc_g.vec_dec();
    for (ep = eps; ep != NULL; ep = next) {                 /* their Linux tasks are driven to exit by the adopter */
        next = ep->enext;
        PST(abandoned_endpoints);
        if (ep->handle == proc_g.init_handle) {
            /* FreeBSD killed PID 1's endpoint: Linux ignores SIGKILL for init, nothing can be driven.  The system is gone:
             * tell the core exactly like a crash of PID 1 (HALT/DEAD handling is the core's). */
            struct lkl_proc_pid1_exit pe = { 0, 0, 9, 0 };

            proc_lock();
            proc_g.init_exited = 1;
            proc_unlock();
            PST(pid1_exits);
            if (proc_g.on_pid1_exit != NULL && !lkl_host_is_dead())     /* DEAD/HALT already is the verdict */
                proc_g.on_pid1_exit(&pe);
            proc_orphan_queue(ep, 2);                       /* only released by the orphan thread, not driven */
            continue;
        }
        proc_orphan_queue(ep, 0);
    }
    proc_lock();
    pr->reaped = 1;
    proc_g.nlive--;
    proc_unlock();
    proc_pr_put(pr);                                        /* the record's own reference: the last endpoint (an orphan, a thread still starting) frees it */
    proc_bump_exit_gen();                                   /* a WAIT sleeper may be waiting for the whole BSD exit */
}

/* Dead-mode reconcile.  kern_wait6 on the kproc answered ECHILD: it has no child process left, so every process still on the live list has
 * lost its BSD side (its zombie was freed without reaching reap_finish: the reaper unwound mid-iteration, or a creator failed after the
 * list insert).  Waiting for it can never end and lkl_proc_fini would stay EBUSY on nlive for ever: finish each one exactly as a reaped
 * process (its endpoints become dead-mode orphans, released by proc_dead_sweep without Linux).  Only called under DEAD/HALT: no endpoint
 * thread of such a process exists (they are BSD threads of a process that is gone), and dead-mode creation is closed. */
static int
reap_reconcile(void)
{
    struct lkl_eproc *pr;
    struct lkl_endpoint *eps, *ep;
    int n = 0;

    for (;;) {
        proc_lock();
        pr = proc_g.live;
        eps = NULL;
        if (pr != NULL) {
            proc_g.live = pr->next;
            eps = pr->eps;
            pr->eps = NULL;
            for (ep = eps; ep != NULL; ep = ep->enext) {
                ep->linked = 0;
                pr->orphans++;
            }
        }
        proc_unlock();
        if (pr == NULL)
            break;
        PST(reaped);
        if (eps != NULL)
            PST(exits_before_linux);
        reap_finish(pr, eps);
        n++;
    }
    if (n != 0)
        orphan_log("reaper reconciled", n);                 /* "core: orphan reaper reconciled N": rare, DEAD only */
    return n;
}

static void
reap_main(void *arg)
{
    void *td = vec_curthread();
    int status, err, n, stop, pid;
    struct lkl_eproc *pr;
    struct lkl_endpoint *eps;

    (void)arg;
    for (;;) {
        /* After DEAD/HALT every host sleep unwinds this thread (and the thread would be lost with endpoints still to
         * reap): leave the token alone and block in kern_wait6 only, which is not a host sleep. */
        if (!lkl_host_is_dead())
            PHOST->sem_down(proc_g.reap_sem);
        proc_lock();
        n = (int)(proc_g.nlive + proc_g.nstray);               /* a disposed spare is waited for like a live process */
        stop = proc_g.stopping;
        proc_unlock();
        if (n == 0) {
            if (stop || lkl_host_is_dead())
                break;
            continue;
        }
        status = 0;
        /* Blocks until one child of the kproc exits; only endpoint processes are children.  WNOWAIT: look, do not free. */
        err = VI->kern_wait6(td, P_WALL_IDTYPE, 0, &status, P_WEXITED | P_WNOWAIT, NULL, NULL);
        if (err == P_EINTR || err == P_ERESTART) {
            if (!lkl_host_is_dead())
                PHOST->sem_up(proc_g.reap_sem);            /* token not consumed */
            continue;
        }
        if (err != 0) {
            if (lkl_host_is_dead()) {                      /* ECHILD with processes counted live: nothing left to wait for */
                if (err == P_ECHILD && reap_reconcile() != 0)
                    continue;                              /* the accounting caught up with the BSD side: re-read nlive */
                VI->pause_sbt("lklreap", PROC_SBT_10MS, 0, 0);
            }
            continue;                                      /* ECHILD: nothing to reap although a token was posted */
        }
        pid = (int)FLD64(td, VK->thread_td_retval);
        pr = reap_detach(pid, &eps);
        reap_release_eps(eps);                              /* before the zombie is freed: the td must not be recycled under the records */
        err = VI->kern_wait6(td, P_PID_IDTYPE, pid, &status, P_WEXITED, NULL, NULL);       /* now free the zombie */
        if (pr != NULL)
            reap_finish(pr, eps);
        else if (err == 0) {                                   /* no record: a disposed spare (spare_dispose) was the zombie */
            proc_lock();
            if (proc_g.nstray != 0)
                proc_g.nstray--;
            proc_unlock();
        }
        if (err != 0 && pr == NULL && !lkl_host_is_dead())
            PHOST->sem_up(proc_g.reap_sem);
    }
    if (arg != NULL)                                        /* a dead-mode reaper (proc_dead_sweep) */
        __atomic_store_n(&proc_g.reap_running, 0, __ATOMIC_RELEASE);
}

/* ---- DEAD / HALT with live endpoints (plan 5, item 4) --------------------------------------------------------------- */

/* Once the host layer is DEAD (a Linux panic, lkl_bug, PID 1 gone) or HALT has stopped Linux, nothing can drive an endpoint
 * through Linux any more, and every host sleep unwinds the calling LKL kthread: lkl-reap, lkl-orphan, lkl-sig and lkl-spawn
 * are gone or leaving.  Endpoint threads asleep in Linux wake and leave through vec (leave_dead: exit1(SIGKILL)); the ones
 * in user mode never enter the vector again and the ones not yet started never will.  The teardown loop calls this on every
 * pass (lkl_proc_wake_waiters): SIGKILL every live endpoint process from the FreeBSD side, drop queued creation requests
 * and finish the queued orphans without Linux, and make sure a reaper survives to collect the zombies (the loader refuses
 * to unload while a process still points at our sysentvec). */
static void
proc_dead_sweep(void)
{
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep, *orphans;
    int need_reaper;

    proc_kill_drain();                                      /* the lkl-sig kthread may be gone: nobody else puts the queued references */
    proc_kick_drain();
    spare_drain();                                          /* parked children are not on the live list: make them exit so the reaper can free them */
    proc_lock();
    proc_g.q_head = proc_g.q_tail = NULL;                   /* creators asleep on them unwound at DEAD */
    for (pr = proc_g.live; pr != NULL; pr = pr->next) {
        ep = pr->eps;
        if (pr->reaped || ep == NULL || pr->proc == NULL)
            continue;
        /* pr (and so the process) stays valid under g.lock: the reaper unlinks it under the lock before the zombie is freed. */
        proc_plock(pr->proc);
        if ((FLD32(pr->proc, VK->proc_p_flag) & VEC_BSD_P_WEXIT) == 0) {
            /* The signalled thread comes from the PROCESS's own thread list, read under the process lock the signal needs: it is a live thread of exactly this process.  The endpoint's
             * recorded td cannot be trusted here: an endpoint whose thread already left (or a process of 2 threads whose first endpoint is the exited one) keeps a td the kernel freed
             * and may have reused for another process's thread; the PS5 adapter refuses such a call ("tdsignal refused: proc lock not held by curthread", K glmark2 teardown, 9 times)
             * and on a kernel without that guard the SIGKILL would have gone to a stranger. */
            void *td = FLDPTR(pr->proc, VK->proc_p_threads);   /* TAILQ_FIRST(&p->p_threads) */

            if (td != NULL) {
                if (lkl_host_pri_hook != NULL)
                    (void)lkl_host_pri_hook(td, LKL_PRI_ROLE_DYING);   /* a target policy lets the dying process's threads get a CPU (a FIFO guest thread behind CPU-bound ones never would) */
                VI->tdsignal(td, 9);                        /* SIGKILL: sigexit -> exit1 kills the siblings, wakes sleepers */
            }
        }
        proc_punlock(pr->proc);
    }
    orphans = proc_g.orphan_head;
    proc_g.orphan_head = proc_g.orphan_tail = NULL;
    /* The boot-time reaper may have been unwound by DEAD (its sem_down is a host sleep) without anyone knowing: always keep one
     * dead-mode reaper (it blocks in kern_wait6 only).  A second one beside a surviving original is harmless: reap_detach
     * hands each zombie to exactly one of them. */
    need_reaper = (proc_g.nlive != 0 || proc_g.nstray != 0) && __atomic_load_n(&proc_g.reap_running, __ATOMIC_ACQUIRE) == 0;
    if (need_reaper)
        __atomic_store_n(&proc_g.reap_running, 1, __ATOMIC_RELEASE);
    proc_unlock();
    while (orphans != NULL) {                               /* the lkl-orphan kthread is gone: nothing to drive, just release */
        ep = orphans;
        orphans = ep->onext;
        ep->onext = NULL;
        PST(orphans_gone);
        orphan_complete(ep);
    }
    if (need_reaper) {
        lkl_thread_t t = PHOST->thread_create(reap_main, (void *)1);

        if (t == 0)
            __atomic_store_n(&proc_g.reap_running, 0, __ATOMIC_RELEASE);
    }
}

/* ---- init / fini ----------------------------------------------------------------------------------------- */

static void
reap_notify(void *cookie, void *handle)
{
    (void)cookie;
    lkl_proc_note_reaped(handle);
}

/* Every import the endpoint/vector/projection code calls.  A loader that left one NULL would make the first call jump to
 * address 0 inside the kernel (VM panic, slot5): refuse to start instead. */
static int imports_complete(void)
{
    const struct lkl_kimports *k = VI;

    return k->fork1 && k->cpu_fork_kthread_handler && k->thread_lock_flags_ && k->mtx_unlock_spin_flags_ && k->sched_add &&
           k->exit1 && k->kern_wait6 && k->vmspace_exec && k->vm_map_insert && k->vm_map_lock_ && k->vm_map_unlock_ &&
           k->vm_map_remove && k->vmspace_acquire_ref && k->vmspace_free && k->pmap_enter && k->pmap_remove &&
           k->pmap_protect && k->kern_sigaction && k->tdsignal && k->fpugetregs && k->fpusetregs && k->crhold &&
           k->crfree && k->endpoint_cred_set && k->kern_thr_alloc && k->thread_cow_get && k->thread_cow_free &&
           k->thread_free && k->sched_fork_thread && k->kern_thr_exit && k->thread_single && k->cpu_copy_thread &&
           k->thread_link && k->tidhash_add && k->tdfind && k->_sleep && k->wakeup && k->mtx_init && k->mtx_destroy_ &&
           k->mtx_lock_flags_ && k->mtx_unlock_flags_ && k->copyin && k->copyinstr &&
           k->callout_init && k->callout_reset_sbt_on && k->callout_stop_safe;
}

/* KF1 truth: the pid of the kproc "lkl", whose descriptor table holds every native fd of the core.  The compositor sums its KERN_PROC_FILEDESC against the fd ledger. 0 before the host layer made it. */
lkl_u32
lkl_proc_kproc_pid(void)
{
    void *kproc = lkl_host_kproc();

    if (kproc == NULL || VK->proc_p_pid == LKL_KABI_ABSENT)
        return 0;
    return (lkl_u32)FLD32(kproc, VK->proc_p_pid);
}

int
lkl_proc_init(const struct lkl_proc_cfg *cfg)
{
    void *kproc = lkl_host_kproc();
    void *ps;

    if (cfg == NULL || cfg->host_ops == NULL || cfg->linux64_vec == NULL || kproc == NULL)
        return LKL_EINVAL;
    if (proc_g.ready)
        return LKL_EALREADY;
    if (VK->sizeof_fork_req == 0 || VK->proc_p_threads == LKL_KABI_ABSENT)
        return LKL_EINVAL;
    if (!imports_complete())
        return LKL_ENOSYS;                      /* the loader did not bind the K2 imports (see KPI doc section 1) */
    proc_ldt_register();                        /* optional: modify_ldt projection (the kernel refuses writes without it) */
    proc_cpu_register();                        /* getcpu = the host CPU; sched_setaffinity confines the native thread (optional cpuset_setthread) */
    proc_membarrier_register();                 /* membarrier(2): a host-wide IPI barrier when the loader provides smp_rendezvous */
    proc_cputime_register();                    /* CPU-time timers (ITIMER_VIRTUAL/PROF, CLOCK_*_CPUTIME_ID, RLIMIT_CPU) of natively running tasks */
    proc_g.ops = cfg->host_ops;
    proc_g.vec = cfg->linux64_vec;
    proc_g.vec_inc = cfg->proc_vec_inc;
    proc_g.vec_dec = cfg->proc_vec_dec;
    proc_g.on_pid1_exit = cfg->on_pid1_exit;
    proc_g.stopping = 0;
    proc_g.release_busy = NULL;
    proc_g.unbind_gen = 0;
    proc_g.pmap_base = 0;
    proc_g.pmap_base_set = 0;
    proc_g.q_head = proc_g.q_tail = NULL;
    proc_g.spawning = 0;
    proc_g.live = NULL;
    proc_g.handles = NULL;
    proc_g.release_q = NULL;
    proc_g.nlive = 0;
    proc_g.exit_gen = 0;
    proc_g.init_handle = NULL;
    proc_g.init_exited = 0;
    proc_g.launcher = NULL;
    proc_g.drain_req = 0;
    proc_g.exited_head = proc_g.exited_n = 0;
    {
        u64 *z = (u64 *)&proc_g.st;
        unsigned i;

        for (i = 0; i < sizeof(proc_g.st) / sizeof(u64); i++)
            z[i] = 0;
    }
    proc_g.lock = proc_mtx_alloc("lkl proc");
    proc_g.launcher_lock = PHOST->mutex_alloc(0);
    proc_g.spawn_sem = PHOST->sem_alloc(0);
    proc_g.reap_sem = PHOST->sem_alloc(0);
    proc_g.release_sem = PHOST->sem_alloc(0);
    proc_g.kill_sem = PHOST->sem_alloc(0);
    proc_g.kill_head = NULL;
    proc_g.kick_head = NULL;
    proc_g.kick_callout = proc_alloc(VK->sizeof_callout);
    proc_g.orphan_sem = PHOST->sem_alloc(0);
    proc_g.fork_sem = PHOST->sem_alloc(0);
    proc_g.fork_gate = PHOST->sem_alloc(1);
    proc_g.nspare = proc_g.spare_closed = proc_g.nstray = proc_g.signals_ready = 0;
    proc_g.spare_hit = proc_g.spare_miss = proc_g.spare_made = proc_g.spare_disposed = 0;
    proc_g.fork_tid = 0;
    proc_g.orphan_head = proc_g.orphan_tail = NULL;
    proc_g.norphans = 0;
    proc_g.spawn_prepare = cfg->spawn_prepare;
    if (proc_g.lock == NULL || proc_g.launcher_lock == NULL || proc_g.spawn_sem == NULL || proc_g.reap_sem == NULL ||
        proc_g.release_sem == NULL || proc_g.kill_sem == NULL || proc_g.orphan_sem == NULL || proc_g.kick_callout == NULL ||
        proc_g.fork_sem == NULL || proc_g.fork_gate == NULL)
        goto nomem;
    VI->callout_init(proc_g.kick_callout, 1);
    /* The WAIT interlock is a real BSD mutex: _sleep(chan, &mtx->lock_object, PCATCH, ...) needs one. */
    proc_g.wait_mtx = proc_mtx_alloc("lkl wait");
    if (proc_g.wait_mtx == NULL)
        goto nomem;

    /* BOOT credentials (plan 3.1): every endpoint process gets them. */
    if (cfg->boot_td != NULL)
        proc_g.cred = VI->crhold(FLDPTR(cfg->boot_td, VK->thread_td_ucred));

    /* kproc_create set PS_NOCLDWAIT on the kproc's sigacts (and, on the PS5, SIGCHLD may be ignored: PS_CLDSIGIGN): exiting children would then be reparented to
     * initproc (kern_exit.c) and never reach our reaper. */
    ps = FLDPTR(kproc, VK->proc_p_sigacts);
    VI->mtx_lock_flags_(vec_ps_lock(ps), 0, "lkl", 0);
    FLD32(ps, VK->sigacts_ps_flag) &= ~(VK->k_PS_NOCLDWAIT | VEC_BSD_PS_CLDSIGIGN);   /* 10.60 exit1 (raw 0xbd8a6d) reparents on either bit: console 2026-11-20, a child of the kproc was reparented to init and lingered */
    VI->mtx_unlock_flags_(vec_ps_lock(ps), 0, "lkl", 0);

    lkl_vec_set_ops(proc_vec_ops());
    proc_g.spawn_tid = proc_g.reap_tid = proc_g.release_tid = proc_g.kill_tid = proc_g.orphan_tid = 0;
    proc_g.spawn_tid = PHOST->thread_create(spawn_main, NULL);
    if (proc_g.spawn_tid != 0)
        proc_g.reap_tid = PHOST->thread_create(reap_main, NULL);
    if (proc_g.reap_tid != 0)
        proc_g.release_tid = PHOST->thread_create(release_main, NULL);
    if (proc_g.release_tid != 0)
        proc_g.kill_tid = PHOST->thread_create(sig_main, NULL);
    if (proc_g.kill_tid != 0)
        proc_g.orphan_tid = PHOST->thread_create(orphan_main, NULL);
    if (proc_g.orphan_tid != 0)
        proc_g.fork_tid = PHOST->thread_create(fork_main, NULL);       /* optional: without it creations fork1 for themselves */
    if (proc_g.orphan_tid == 0) {
        proc_g.stopping = 1;
        if (proc_g.kill_tid != 0) {
            PHOST->sem_up(proc_g.kill_sem);
            PHOST->thread_join(proc_g.kill_tid);
        }
        if (proc_g.spawn_tid != 0) {
            PHOST->sem_up(proc_g.spawn_sem);
            PHOST->thread_join(proc_g.spawn_tid);
        }
        if (proc_g.reap_tid != 0) {
            PHOST->sem_up(proc_g.reap_sem);
            PHOST->thread_join(proc_g.reap_tid);
        }
        if (proc_g.release_tid != 0) {
            PHOST->sem_up(proc_g.release_sem);
            PHOST->thread_join(proc_g.release_tid);
        }
        goto nomem;
    }
    proc_g.ready = 1;
    __atomic_store_n(&proc_g.kick_open, 1, __ATOMIC_SEQ_CST);
#ifdef LKL_SMP
	__atomic_store_n(&priority_open, 1, __ATOMIC_SEQ_CST);
#endif
    proc_g.vcpus = cfg->vcpus ? cfg->vcpus : 1;
    /* Linux reaps are reported from release_task(): the handles of tasks reaped by Linux parents are released then. */
    if (lkl_external_task_set_reap_notifier(reap_notify, NULL) != 0) {
        (void)lkl_proc_fini();
        return LKL_EINVAL;
    }
    return 0;

nomem:
    if (proc_g.kick_callout != NULL) {
        proc_free(proc_g.kick_callout);              /* no notifier could be installed before ready */
        proc_g.kick_callout = NULL;
    }
    proc_mtx_free(proc_g.wait_mtx);
    proc_g.wait_mtx = NULL;
    if (proc_g.cred != NULL) {
        VI->crfree(proc_g.cred);
        proc_g.cred = NULL;
    }
    proc_mtx_free(proc_g.lock);
    if (proc_g.launcher_lock != NULL)
        PHOST->mutex_free(proc_g.launcher_lock);
    if (proc_g.spawn_sem != NULL)
        PHOST->sem_free(proc_g.spawn_sem);
    if (proc_g.reap_sem != NULL)
        PHOST->sem_free(proc_g.reap_sem);
    if (proc_g.release_sem != NULL)
        PHOST->sem_free(proc_g.release_sem);
    if (proc_g.kill_sem != NULL)
        PHOST->sem_free(proc_g.kill_sem);
    if (proc_g.orphan_sem != NULL)
        PHOST->sem_free(proc_g.orphan_sem);
    if (proc_g.fork_sem != NULL)
        PHOST->sem_free(proc_g.fork_sem);
    if (proc_g.fork_gate != NULL)
        PHOST->sem_free(proc_g.fork_gate);
    proc_g.fork_sem = proc_g.fork_gate = NULL;
    proc_g.lock = proc_g.launcher_lock = proc_g.spawn_sem = proc_g.reap_sem = proc_g.release_sem = proc_g.kill_sem = proc_g.orphan_sem = NULL;
    lkl_vec_set_ops(NULL);
    return LKL_ENOMEM;
}

/* "core: proc_fini busy ..." into the log ring whenever the blocking set changes (the teardown loop calls fini every 10 ms):
 * live processes, linked endpoints, endpoints inside an LKL entry, queued spawns, orphans, dead reaper, host dead. */
/* " name=decimal" appended to a log line (the line buffer is 160 bytes: eight short fields fit). */
static unsigned
busy_kv(char *line, unsigned n, const char *name, lkl_u32 x)
{
    char d[12];
    unsigned k = 0, m;

    line[n++] = ' ';
    for (m = 0; name[m]; m++)
        line[n++] = name[m];
    line[n++] = '=';
    do {
        d[k++] = (char)('0' + x % 10);
        x /= 10;
    } while (x != 0);
    while (k != 0)
        line[n++] = d[--k];
    return n;
}

static void
proc_log_busy(void)
{
    static lkl_u32 last[8];
    lkl_u32 v[8], eps = 0, in_entry = 0, i;
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    char line[200];
    static const char *const names[8] = { "live", "eps", "in_entry", "queued", "orphans", "reaper", "dead", "busyrel" };
    unsigned n = 0;
    int changed = 0;
    const char *pre = "core: proc_fini busy";
    struct handle_rec *r;
    lkl_u32 busyrel = 0;

    for (pr = proc_g.live; pr != NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext) {
            eps++;
            if (__atomic_load_n(&ep->kt.in_entry, __ATOMIC_RELAXED))
                in_entry++;
        }
    for (r = proc_g.release_busy; r != NULL; r = r->next)
        busyrel++;
    v[0] = proc_g.nlive; v[1] = eps; v[2] = in_entry; v[3] = proc_g.q_head != NULL;
    v[4] = __atomic_load_n(&proc_g.norphans, __ATOMIC_ACQUIRE);
    v[5] = __atomic_load_n(&proc_g.reap_running, __ATOMIC_ACQUIRE); v[6] = (lkl_u32)lkl_host_is_dead(); v[7] = busyrel;
    for (i = 0; i < 8; i++)
        if (v[i] != last[i])
            changed = 1;
    if (!changed)
        return;
    for (i = 0; pre[i]; i++)
        line[n++] = pre[i];
    for (i = 0; i < 8; i++) {
        char d[12];
        unsigned k = 0, m;
        lkl_u32 x = v[i];

        last[i] = x;
        line[n++] = ' ';
        for (m = 0; names[i][m]; m++)
            line[n++] = names[i][m];
        line[n++] = '=';
        do {
            d[k++] = (char)('0' + x % 10);
            x /= 10;
        } while (x != 0);
        while (k != 0)
            line[n++] = d[--k];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
    /* Second line (the first one says THAT something is stuck, this one WHAT): the accounting behind it.  live_list = processes actually on the
     * live list (nlive > live_list: a process was unlinked by the reaper but never finished), orphq = endpoints waiting in the orphan queue
     * (norphans > orphq: orphans in flight or lost), then the first live process: its BSD pid, endpoint threads, orphans, whether reaped. */
    {
        lkl_u32 live_list = 0, orphq = 0;
        const struct lkl_endpoint *oe;
        static const char tag[] = "core: proc_fini busy2";

        for (pr = proc_g.live; pr != NULL; pr = pr->next)
            live_list++;
        for (oe = proc_g.orphan_head; oe != NULL; oe = oe->onext)
            orphq++;
        n = 0;
        for (i = 0; tag[i]; i++)
            line[n++] = tag[i];
        n = busy_kv(line, n, "live_list", live_list);
        n = busy_kv(line, n, "orphq", orphq);
        n = busy_kv(line, n, "norphans", __atomic_load_n(&proc_g.norphans, __ATOMIC_ACQUIRE));
        pr = proc_g.live;
        if (pr != NULL) {
            n = busy_kv(line, n, "pr_bsd_pid", (lkl_u32)pr->bsd_pid);
            n = busy_kv(line, n, "pr_nthreads", pr->nthreads);
            n = busy_kv(line, n, "pr_orphans", pr->orphans);
            n = busy_kv(line, n, "pr_reaped", pr->reaped);
        }
        line[n++] = '\n';
        lkl_host_log_write(line, (int)n);
    }
}

/* 0: joined (or never started); the tid is cleared.  1: the join failed, the tid is kept. */
static int
join_one(lkl_thread_t *tid)
{
    if (*tid == 0)
        return 0;
#ifdef LKL_PROC_TEST
    if (PHOST->thread_join(*tid) != 0)
#else
    if (lkl_host_thread_join_bounded(*tid, 100) != 0)
#endif
        return 1;
    *tid = 0;
    return 0;
}

static int
proc_fini_once(void)
{
    struct handle_rec *r;

    if (!proc_g.ready)
        return 0;
    spare_drain();                                          /* parked children exit and are reaped: nstray holds the teardown until they are gone */
    proc_lock();
    if (proc_g.nlive != 0 || proc_g.nstray != 0 || proc_g.q_head != NULL || proc_g.spawning ||
        __atomic_load_n(&proc_g.norphans, __ATOMIC_ACQUIRE) != 0 ||
        (lkl_host_is_dead() && __atomic_load_n(&proc_g.reap_running, __ATOMIC_ACQUIRE) != 0)) {
        proc_log_busy();
        proc_unlock();
        return LKL_EBUSY;
    }
    proc_g.stopping = 1;
    __atomic_store_n(&proc_g.kick_open, 0, __ATOMIC_SEQ_CST);
#ifdef LKL_SMP
	__atomic_store_n(&priority_open, 0, __ATOMIC_SEQ_CST);
#endif
    proc_unlock();
#ifdef LKL_SMP
	/* A lookup that passed the gate holds an in-flight pin until it
	 * drops proc_lock; late entrants recheck open before locking. */
	if (__atomic_load_n(&priority_inflight, __ATOMIC_SEQ_CST))
		return LKL_EBUSY;
#endif
    if (__atomic_load_n(&proc_g.kick_users, __ATOMIC_SEQ_CST))
        return LKL_EBUSY;
    (void)VI->callout_stop_safe(proc_g.kick_callout, 1 /* CS_DRAIN */, NULL);
    if (!lkl_host_is_dead())                                /* no Linux after DEAD/HALT (RESET restores the kernel's data) */
        (void)lkl_external_task_set_reap_notifier(NULL, NULL);     /* no more callbacks into the library */
    if (proc_umh_stop() != 0)                               /* the lkl-umh kthread: no more helpers; pending ones are cancelled */
        return LKL_EBUSY;
    PHOST->sem_up(proc_g.spawn_sem);
    PHOST->sem_up(proc_g.reap_sem);
    PHOST->sem_up(proc_g.release_sem);
    PHOST->sem_up(proc_g.kill_sem);
    PHOST->sem_up(proc_g.orphan_sem);
    PHOST->sem_up(proc_g.fork_sem);
    /* A failed join leaves its tid and all of its resources intact for a
     * later DEAD HALT. Do not wait 60 seconds per worker on a 12-second HALT. */
    if (join_one(&proc_g.spawn_tid) + join_one(&proc_g.reap_tid) + join_one(&proc_g.release_tid) + join_one(&proc_g.kill_tid) +
        join_one(&proc_g.orphan_tid) + join_one(&proc_g.fork_tid) != 0)
        return LKL_EBUSY;
    proc_kill_drain();                                      /* kills queued after the lkl-sig thread left (or while it was being unwound) */
    proc_kick_drain();
    proc_bump_exit_gen();                                   /* WAIT sleepers: they see !ready and leave */
    lkl_vec_set_ops(NULL);
    while ((r = proc_g.handles) != NULL) {                  /* Linux never reaped them: RESET drops the tasks */
        proc_g.handles = r->next;
        proc_free(r);
    }
    while ((r = proc_g.release_q) != NULL) {
        proc_g.release_q = r->next;
        proc_free(r);
    }
    while ((r = proc_g.release_busy) != NULL) {
        proc_g.release_busy = r->next;
        proc_free(r);
    }
    proc_mtx_free(proc_g.wait_mtx);
    proc_g.wait_mtx = NULL;
    if (proc_g.cred != NULL) {
        VI->crfree(proc_g.cred);
        proc_g.cred = NULL;
    }
    proc_mtx_free(proc_g.lock);
    PHOST->mutex_free(proc_g.launcher_lock);
    PHOST->sem_free(proc_g.spawn_sem);
    PHOST->sem_free(proc_g.reap_sem);
    PHOST->sem_free(proc_g.release_sem);
    PHOST->sem_free(proc_g.kill_sem);
    proc_free(proc_g.kick_callout);
    proc_g.kick_callout = NULL;
    PHOST->sem_free(proc_g.orphan_sem);
    PHOST->sem_free(proc_g.fork_sem);
    PHOST->sem_free(proc_g.fork_gate);
    proc_g.fork_sem = proc_g.fork_gate = NULL;
    proc_g.lock = proc_g.launcher_lock = proc_g.spawn_sem = proc_g.reap_sem = proc_g.release_sem = proc_g.kill_sem = proc_g.orphan_sem = NULL;
    proc_g.launcher = NULL;
    proc_g.init_handle = NULL;
    proc_g.ready = 0;
    return 0;

}
int
lkl_proc_fini(void)
{
    u32 expected = 0;
    int e;

    if (!__atomic_compare_exchange_n(&proc_fini_active, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return LKL_EBUSY;
    e = proc_fini_once();
    __atomic_store_n(&proc_fini_active, 0, __ATOMIC_RELEASE);
    return e;
}

void
lkl_proc_stats_get(struct lkl_proc_stats *out)
{
    const u64 *src = (const u64 *)&proc_g.st;
    u64 *dst = (u64 *)out;
    unsigned i;

    for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    out->live = __atomic_load_n(&proc_g.nlive, __ATOMIC_RELAXED);
    out->reserved = 0;
#if LKL_NATIVE_VM_RETRY
    {
        const int pf = lkl_target_pasid_free != NULL ? lkl_target_pasid_free() : -1;

        out->vmspace_pasid_free = pf >= 0 ? (lkl_u64)pf : 0xffffu;
    }
#else
    out->vmspace_pasid_free = 0xffffu;
#endif
}

/* ---- process creation (plan 3.1) ----------------------------------------------------------------------------- */

int
lkl_endpoint_create(void *handle, void *owner, int action, const struct lkl_vec_regs *regs, const char *comm,
                    int *linux_pid)
{
    struct lkl_endpoint *ep;
    struct lkl_eproc *pr;
    int err;

    if (!proc_g.ready)
        return LKL_ENXIO;
    if (handle == NULL || owner == NULL || regs == NULL)
        return LKL_EINVAL;
    proc_step_asked(0);
    pr = proc_alloc(sizeof(*pr));
    if (pr == NULL) {
        proc_step_note(PS_EP_PR, LKL_ENOMEM);
        return LKL_ENOMEM;
    }
    pr->refs = 1;                                           /* the record's own reference (creator, then the reaper) */
    ep = proc_ep_new(handle, owner, action, regs, comm, 0);
    if (ep == NULL) {
        proc_free(pr);
        return LKL_ENOMEM;
    }
    ep->pr = pr;
    proc_ep_link(pr, ep);
    PST(endpoints_created);

    proc_lock();
    ep->state = EP_QUEUED;
    if (proc_g.q_tail != NULL)
        proc_g.q_tail->qnext = ep;
    else
        proc_g.q_head = ep;
    proc_g.q_tail = ep;
    proc_unlock();
    PHOST->sem_up(proc_g.spawn_sem);
    proc_ep_wait_done(ep);                                  /* started, or failed */

    err = ep->error;
    if (err == 0) {
        if (linux_pid != NULL)
            *linux_pid = ep->linux_pid;
        (void)proc_handle_add(ep->linux_pid, handle);
    }
    /* Ownership of pr, decided ONLY from the endpoint (the creator holds a reference to it): once fork1 succeeded, pr belongs to do_fork and the reaper and may
     * already be reaped AND FREED here (a child that dies at once, e.g. a service that fails to start, is gone before this thread is scheduled after its wake):
     * reading or freeing pr then is a use-after-free / double free (the 14.4 K5 panic: the old `pr->forked == 0` test read the freed record and freed it again;
     * the first fix, a flag in pr, was the same bug).  spawn_fail (no child ever existed) is the only thing that gives pr to the creator. */
    if (__atomic_load_n(&ep->spawn_failed, __ATOMIC_ACQUIRE)) {
        proc_ep_unlink(ep);
        proc_pr_put(pr);                                    /* fork1 never happened: no child, no reaper token; the endpoint's reference frees it with the endpoint */
    }
    if (err != 0)
        proc_ep_put(ep);                                    /* the thread reference: the child never ran */
    proc_ep_put(ep);                                        /* creator */
    return err;
}

/* ---- SNAPSHOT sources ---------------------------------------------------------------------------------------- */

void
lkl_proc_snapshot_core(struct lkl_snap_core *out)
{
    struct lkl_vec_stats v;
    struct lkl_proc_stats p;
    struct lkl_mm_stats m;
    unsigned i;

    for (i = 0; i < sizeof(*out); i++)
        ((u8 *)out)[i] = 0;
    out->size = sizeof(*out);
    out->version = 1;
    #if LKL_CORE_TEST
    out->flags = proc_start_failure();
    #endif
    lkl_vec_stats_get(&v);
    lkl_proc_stats_get(&p);
    lkl_mm_stats(&m);
    out->vec_syscalls = v.syscalls; out->vec_syscall_read0 = v.syscall_read0;
    out->vec_page_faults = v.page_faults; out->vec_exceptions = v.exceptions;
    out->vec_kicks = v.kicks; out->vec_kicks_deferred = v.kicks_deferred; out->vec_forwarded = v.forwarded;
    out->vec_lifecycle = v.lifecycle; out->vec_ext_errors = v.ext_errors; out->vec_no_task = v.no_task;
    out->vec_dead_exits = v.dead_exits; out->vec_base_rejects = v.base_rejects;
    out->vec_sel_rejects = v.sel_rejects; out->vec_compat_syscalls = v.compat_syscalls;
    out->vec_segemu_done = v.segemu_done; out->vec_segemu_declined = v.segemu_declined; out->vec_int80_served = v.int80_served; out->vec_int80_enosys = v.int80_enosys;
    out->vec_segemu_redirect_count = v.segemu_redirect_count;
    out->vec_segemu_redirect_cycles = v.segemu_redirect_cycles;
    out->vec_sleep_eintr = v.sleep_eintr; out->vec_sleep_kills = v.sleep_kills; out->vec_tail_kills = v.tail_kills;
    out->proc_fork1_calls = p.fork1_calls; out->proc_fork1_wrong_parent = p.fork1_wrong_parent;
    out->proc_endpoints_created = p.endpoints_created; out->proc_endpoints_started = p.endpoints_started;
    out->proc_endpoints_failed = p.endpoints_failed; out->proc_exits = p.exits; out->proc_reaped = p.reaped;
    out->proc_spawn_ok = p.spawn_ok; out->proc_spawn_exec_failed = p.spawn_exec_failed; out->proc_spawn_failed = p.spawn_failed;
    out->proc_threads_created = p.threads_created; out->proc_thread_exits = p.thread_exits; out->proc_thread_failed = p.thread_failed;
    out->proc_forks = p.forks; out->proc_vforks = p.vforks; out->proc_fork_failed = p.fork_failed;
    out->proc_fork1_retries = p.fork1_retries; out->proc_fork1_retry_failed = p.fork1_retry_failed;
    out->proc_vmspace_retries = p.vmspace_retries; out->proc_vmspace_retry_failed = p.vmspace_retry_failed;
    out->proc_execs = p.execs; out->proc_exec_failed = p.exec_failed; out->proc_pid1_exits = p.pid1_exits;
    out->proc_exits_before_linux = p.exits_before_linux; out->proc_abandoned_endpoints = p.abandoned_endpoints;
    out->proc_sig_kills_queued = p.sig_kills_queued; out->proc_wait_eintr = p.wait_eintr;
    out->proc_orphans_adopted = p.orphans_adopted; out->proc_orphans_exited = p.orphans_exited;
    out->proc_orphans_failed = p.orphans_failed; out->proc_orphans_gone = p.orphans_gone;
    out->proc_thread_detaches = p.thread_detaches;
    out->linux_orphan_tasks = lkl_proc_orphans_pending();
    out->linux_user_tasks = lkl_external_count_user_tasks();
    out->proc_core_owned_tasks = lkl_proc_core_owned_tasks();
    out->proc_handles_released = p.handles_released; out->proc_live = (lkl_u32)p.live;
    out->mm_vmproj_live = m.vmproj_live; out->mm_attached = m.attached; out->mm_attaches = m.attaches;
    out->mm_releases = m.releases; out->mm_map_ro = m.map_ro; out->mm_map_rw = m.map_rw;
    out->mm_unmap_calls = m.unmap_calls; out->mm_unmap_pages = m.unmap_pages; out->mm_protect_calls = m.protect_calls;
    out->mm_stale_ops = m.stale_ops; out->mm_errors = m.errors;
    out->mm_map_shortage = m.map_shortage; out->mm_backoff_naps = m.map_backoff_naps;
    {
        lkl_u64 t, c, f;
        unsigned long a;

        lkl_irq_lease_check_get(&t, &c, &f, &a);
        out->irq_lease_violations = t; out->irq_lease_concurrent = c; out->irq_lease_free = f; out->irq_lease_caller = a;
    }
    {
        lkl_u64 n;
        int pid;

        lkl_sched_stale_new_get(&n, &pid);
        out->sched_stale_new = n; out->sched_stale_new_pid = (lkl_u64)(lkl_u32)pid;
    }
    {
        struct lkl_host_ram_stats r;

        lkl_host_ram_stats(&r);
        out->ram_alloc_ns = r.alloc_ns; out->ram_alloc_max_ns = r.max_ns; out->ram_alloc_calls = r.calls; out->ram_alloc_slow = r.slow;
    }
    {
        struct lkl_vec_fast_stats f;
        unsigned k;

        lkl_vec_fast_stats_get(&f);
        out->fast_hits = f.hits; out->fast_refused = f.refused; out->fast_refused_fault = f.refused_fault;
        out->fast_refused_policy = f.refused_policy;
        for (k = 0; k < 5; k++)
            out->fast_per_call[k] = f.per_call[k];
        for (k = 0; k < 7; k++)
            out->fast_ident_per_call[k] = f.ident_per_call[k];
        out->fast_ident_refused = f.ident_refused; out->fast_ident_policy = f.ident_policy; out->fast_ident_busy = f.ident_busy;
        out->fast_ident_stale = f.ident_stale; out->fast_ident_acct = f.ident_acct;
    }
}

struct snap_tmp {
    struct lkl_endpoint *ep;
    lkl_s32 bsd_pid;
    lkl_u32 bsd_tid, flags;
    lkl_u64 vmspace_id, ph_start, ph_end, initial_resident, resident, exec_gen;
    char comm[20];
};

#if LKL_CORE_TEST
/* Forced creation failures (LKL_CTL_TEST_PROCFAIL): armed counts per step, consumed one event at a time. */
static lkl_u32 inj_left[8];
static lkl_u64 inj_hits[8];

int
proc_inject_hit(unsigned step)
{
    lkl_u32 n;

    if (step == 0 || step >= 8)
        return 0;
    n = __atomic_load_n(&inj_left[step], __ATOMIC_ACQUIRE);
    while (n != 0) {
        if (__atomic_compare_exchange_n(&inj_left[step], &n, n - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&inj_hits[step], 1, __ATOMIC_RELAXED);
            return 1;
        }
    }
    return 0;
}

int
lkl_proc_test_procfail(lkl_u32 step, lkl_u32 count, lkl_u32 *left, lkl_u64 *hits, lkl_u32 nhits)
{
    lkl_u32 i;

    if (step >= 8)
        return LKL_EINVAL;
    if (step == 0) {
        for (i = 1; i < 8; i++)
            __atomic_store_n(&inj_left[i], 0, __ATOMIC_RELEASE);
        *left = 0;
    } else {
        *left = __atomic_exchange_n(&inj_left[step], count, __ATOMIC_ACQ_REL);
    }
    for (i = 0; i < nhits && i < 8; i++)
        hits[i] = __atomic_load_n(&inj_hits[i], __ATOMIC_RELAXED);
    return 0;
}
int
lkl_proc_test_unproject(lkl_s32 linux_tgid)
{
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    struct lkl_vmproj *vp = NULL;
#ifdef LKL_SMP
    lkl_u64 mm_id = 0;
#endif

    proc_lock();
    for (pr = proc_g.live; pr != NULL && vp == NULL; pr = pr->next)
        for (ep = pr->eps; ep != NULL; ep = ep->enext)
            if (ep->kt.linux_tgid == linux_tgid && pr->vp != NULL) {
                vp = pr->vp;
#ifdef LKL_SMP
                if (lkl_mm_vmproj_state(vp) == 1)
                    mm_id = lkl_mm_vmproj_mm_id(vp);
#endif
                break;
            }
    proc_unlock();
#ifdef LKL_SMP
    /* Exec may retire the old projector after proc_unlock(). Detach only
     * uses this pointer as a lookup key, not as a reference. */
    return mm_id != 0 && lkl_ext_user_detach_vmspace(mm_id, vp) == 0 ? 1 : 0;
#else
    if (vp == NULL || lkl_mm_vmproj_state(vp) != 1)
        return 0;
    return lkl_ext_user_detach_vmspace(lkl_mm_vmproj_mm_id(vp), vp) == 0 ? 1 : 0;
#endif
}
#endif

lkl_u32
lkl_proc_snapshot_tasks_ex(struct lkl_snap_task *out, lkl_u32 max, lkl_u32 flags, lkl_u64 *stamp_ns, lkl_u64 (*now)(void))
{
    struct snap_tmp *tmp = NULL;
    struct lkl_eproc *pr;
    struct lkl_endpoint *ep;
    lkl_u32 n = 0, total = 0, cap = 0, i;

    if (!proc_g.ready)
        return 0;
    if (max != 0) {
        /* Size the buffer by the live task count (plus slack for endpoints created meanwhile), not by `max`: callers pass 4096 and the old
         * 384 KiB M_WAITOK allocation ran twice per profiler window.  A pure count pass; nothing is allocated under the lock. */
        proc_lock();
        for (pr = proc_g.live; pr != NULL; pr = pr->next)
            for (ep = pr->eps; ep != NULL; ep = ep->enext)
                cap++;
        proc_unlock();
        cap += 16;
        if (cap > max)
            cap = max;
        tmp = PHOST->mem_alloc(sizeof(*tmp) * cap);
    }
    /* Collect everything that lives in core/BSD memory under the lock, taking a reference on each endpoint: the reaper
     * frees processes and projectors outside it.  The Linux queries below need the CPU lease, which the reap notifier
     * holds while taking this same lock, so they run unlocked, on the references only. */
#ifdef LKL_SMP
    /* The endpoint reference alone doesn't pin its Linux handle. Every
     * Linux lookup checks the generation captured when it was created. */
#endif
    proc_lock();
    for (pr = proc_g.live; pr != NULL; pr = pr->next) {
        /* The projector's resident count takes its sleep mutex (vp->lock), which an MM projection batch can hold for long, and the projector is
         * freed outside proc_lock without a reference, so it can't be queried after unlocking.  The profiler skips it (LKL_SNAP_F_NO_RESIDENT);
         * other callers pay one query per process, not per thread. */
        lkl_u64 resident = 0;
        int have_resident = 0;

        for (ep = pr->eps; ep != NULL; ep = ep->enext) {
            total++;
            if (tmp != NULL && n < cap && !proc_ep_stale(ep, "snap", __builtin_return_address(0))) {
                struct snap_tmp *s = &tmp[n++];
                unsigned j;

                if (!have_resident) {
                    resident = !(flags & LKL_SNAP_F_NO_RESIDENT) && pr->vp != NULL ? lkl_mm_vmproj_resident(pr->vp) : 0;
                    have_resident = 1;
                }
                __atomic_add_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL);
                s->ep = ep;
                s->bsd_pid = pr->bsd_pid;
                s->bsd_tid = ep->bsd_tid;
                s->flags = (ep->is_thread ? LKL_SNAP_TASK_F_THREAD : 0) |
                           (__atomic_load_n(&ep->kt.killed, __ATOMIC_RELAXED) ? LKL_SNAP_TASK_F_KILLED : 0) |
                           (ep->handle == proc_g.init_handle ? LKL_SNAP_TASK_F_PID1 : 0);
                s->vmspace_id = pr->vmspace_id;
                s->ph_start = pr->ph_start;
                s->ph_end = pr->ph_end;
                s->initial_resident = pr->initial_resident;
                s->resident = resident;
                s->exec_gen = pr->exec_gen;
                for (j = 0; j < sizeof(s->comm); j++)
                    s->comm[j] = pr->comm[j];
            }
        }
    }
    proc_unlock();

    for (i = 0; i < n; i++) {
        struct lkl_snap_task *t = &out[i];
        struct snap_tmp *s = &tmp[i];
        struct lkl_et_identity id;
        struct lkl_et_ids ids;
        unsigned j;

        for (j = 0; j < sizeof(*t); j++)
            ((u8 *)t)[j] = 0;
        t->linux_pid = s->ep->linux_pid;
        t->linux_tid = s->ep->linux_pid;
#ifdef LKL_SMP
        if (lkl_external_task_get_identity_checked(s->ep->handle, s->ep->handle_generation, &id) == 0) {
#else
        if (lkl_external_task_get_identity(s->ep->handle, &id) == 0) {
#endif
            t->linux_pid = id.pid;
            t->linux_tid = id.tid;
            t->linux_tgid = id.thread_group_id;
            t->linux_ppid = id.parent_pid;
        }
        for (j = 0; j < sizeof(ids); j++)
            ((u8 *)&ids)[j] = 0;
#ifdef LKL_SMP
        if (lkl_external_task_get_ids_checked(s->ep->handle, s->ep->handle_generation, &ids) == 0) {
#else
        if (lkl_external_task_get_ids(s->ep->handle, &ids) == 0) {
#endif
            t->uid = ids.uid; t->euid = ids.euid; t->gid = ids.gid; t->egid = ids.egid;
            t->mm_id = ids.mm_id; t->files_id = ids.files_id; t->fs_id = ids.fs_id; t->root_sb_id = ids.root_sb_id;
            t->utime_ns = ids.utime_ns; t->stime_ns = ids.stime_ns;
        }
        if (stamp_ns != NULL && now != NULL)
            stamp_ns[i] = now();          /* when this thread's utime/stime were read */
        t->bsd_pid = s->bsd_pid;
        t->bsd_tid = s->bsd_tid;
        t->flags = s->flags;
#if LKL_CORE_TEST
        t->reserved2 = lkl_vec_ia32_migration(&s->ep->kt);
#endif
        t->vmspace_id = s->vmspace_id;
        t->placeholder_start = s->ph_start;
        t->placeholder_end = s->ph_end;
        t->initial_resident_pages = s->initial_resident;
        t->resident_pages = s->resident;
        t->exec_generation = s->exec_gen;
        for (j = 0; j < sizeof(t->comm); j++)
            t->comm[j] = s->comm[j];
        proc_ep_put(s->ep);
    }
    if (tmp != NULL)
        PHOST->mem_free(tmp);
    return total;
}

lkl_u32
lkl_proc_snapshot_tasks(struct lkl_snap_task *out, lkl_u32 max)
{
    return lkl_proc_snapshot_tasks_ex(out, max, 0, NULL, NULL);
}
