/*
 * mm_proj.c - one native projector: attach / project / release for a vmspace.
 * See lkl_mm.h for the contract with the Linux side.
 *
 * Locking.  Every vmproj has its own sleepable mutex (the host mutex, so DEAD
 * releases waiters).  Lock order for the whole core: CPU lease -> Linux
 * projection_lock (taken by Linux before it calls project/release) -> vmproj
 * lock -> pmap internals. The vmproj lock serializes a batch's pmap calls
 * with release; project() after release is a no-op (UNMAP, PROTECT) or
 * ENODEV (MAP). MAP never waits for memory. Destruction drops the vmspace
 * reference outside the projection lock and the vmproj mutex.
 *
 * No printing (except lkl_mm_vplock_line, the periodic stats hook), no FreeBSD panic: failures are returned as negative errnos.
 */
#include <stddef.h>
#include "lkl_mm.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_mm_counter.h"
#include "window.h"
#include "lkl_target.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));
/* Linux symbol (kernel/arch/lkl/kernel/ext_user/mm_kernel.inc) */
int lkl_ext_user_register_projection_ops(const void *ops);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
int lkl_ext_user_register_projection_ops_audit(const void *ops, lkl_u32 size);
#endif

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

#define E_NOENT      2
#define E_NOSYS     38
#define E_2BIG      7
#define E_OPNOTSUPP 95
#define E_SRCH       3
#define E_AGAIN     11
#define E_NOMEM     12
#define E_BUSY      16
#define E_EXIST    17
#define E_NODEV     19
#define E_INVAL     22
#define E_RANGE     34
#define E_STALE    116
#define E_SHUTDOWN 108

#define PAGE_SZ        4096ull
#define USER_MAX       (1ull << 47)     /* exclusive end of the user half on amd64 */

enum { ST_NEW = 0, ST_ATTACHED = 1, ST_RELEASED = 2 };

struct lkl_vmproj {
    struct lkl_mutex *lock;
    void *proc;                         /* struct proc * */
    void *vmspace;                      /* referenced while ATTACHED */
    char *pmap;                         /* &vmspace->vm_pmap */
    lkl_u64 mm_id;
    lkl_s32 pid, tid;
    lkl_u32 state;
#if LKL_TARGET_RAM_DONATION
    lkl_u64 reclaim_cursor;          /* next 1 GiB window to evict under page-table pressure */
#endif
};

static struct mm_counter_slot {
    struct lkl_mm_stats stats;
    struct { lkl_u64 n, tsc, max; } optim[3];
    struct { lkl_u64 n, contended, wait, max; } vpl[5];    /* vmproj lock acquires by caller class (vpl_class): count, acquires that had to block, cycles blocked, longest block */
    char pad[64];
} __attribute__((aligned(64))) counters[LKL_MM_COUNTER_CPUS + 1];

static void stat_change(lkl_u64 *field, lkl_u64 delta, unsigned slot)
{
    if (slot == LKL_MM_COUNTER_CPUS)
        __atomic_fetch_add(field, delta, __ATOMIC_RELAXED);
    else
        *field += delta;
}
#define STAT_ADD(f, n) do { unsigned slot_ = lkl_mm_counter_slot(); \
    stat_change(&counters[slot_].stats.f, (n), slot_); } while (0)
#define STAT_SUB(f, n) STAT_ADD(f, -(lkl_u64)(n))

/* The vmproj mutex is a host futex mutex (host_mutex.c) allocated LKL_HOST_MUTEX_SPIN: a contended acquire polls for about one sleep/wake round trip before it sleeps, and the unlocker wakes a sleeper only if one registered.  Where a stats period is set (the PS5) every acquire is tried first; only a failed try is timed
 * around the blocking lock.  Classes: the kind of the ops of the batch (MAP, UNMAP, PROTECT), FLUSH = a batch of mixed kinds (the Linux side's queued revocations), OTHER = attach, release, resident, empty batches. */
enum { VPL_MAP, VPL_UNMAP, VPL_PROT, VPL_FLUSH, VPL_OTHER, VPL_KINDS };
#ifdef LKL_SMP
int host_op_mutex_trylock(struct lkl_mutex *m);
#endif

static lkl_u64
op_tsc(void)
{
    unsigned int aux;

    return __builtin_ia32_rdtscp(&aux);
}

static unsigned
vpl_class(const struct lkl_mm_projection *ops, lkl_u32 count)
{
    lkl_u32 i;

    if (ops == NULL || count == 0)
        return VPL_OTHER;
    for (i = 1; i < count; i++)
        if (ops[i].kind != ops[0].kind)
            return VPL_FLUSH;
    switch (ops[0].kind) {
    case LKL_MM_PROJECT_MAP:
    case LKL_MM_PROJECT_MAP2M:
        return VPL_MAP;
    case LKL_MM_PROJECT_UNMAP:
        return VPL_UNMAP;
    case LKL_MM_PROJECT_PROTECT:
        return VPL_PROT;
    default:
        return VPL_OTHER;
    }
}

static void
vpl_note(unsigned cls, int blocked, lkl_u64 cycles)
{
    const unsigned slot = lkl_mm_counter_slot();
    struct mm_counter_slot *s = &counters[slot];

    if (slot == LKL_MM_COUNTER_CPUS) {
        lkl_u64 cur = __atomic_load_n(&s->vpl[cls].max, __ATOMIC_RELAXED);

        __atomic_fetch_add(&s->vpl[cls].n, 1, __ATOMIC_RELAXED);
        if (blocked) {
            __atomic_fetch_add(&s->vpl[cls].contended, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->vpl[cls].wait, cycles, __ATOMIC_RELAXED);
            while (cur < cycles && !__atomic_compare_exchange_n(&s->vpl[cls].max, &cur, cycles, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                ;
        }
    } else {
        s->vpl[cls].n++;
        if (blocked) {
            s->vpl[cls].contended++;
            s->vpl[cls].wait += cycles;
            if (cycles > s->vpl[cls].max)
                s->vpl[cls].max = cycles;
        }
    }
}

static void
vp_lock(struct lkl_vmproj *vp, unsigned cls)
{
    if (LKL_TARGET_STATS_PERIOD_NS == 0) {
        OPS->mutex_lock(vp->lock);
        return;
    }
#ifdef LKL_SMP
    {
        lkl_u64 t0;

        if (host_op_mutex_trylock(vp->lock)) {
            vpl_note(cls, 0, 0);
            return;
        }
        t0 = op_tsc();
        OPS->mutex_lock(vp->lock);
        vpl_note(cls, 1, op_tsc() - t0);
    }
#else
    OPS->mutex_lock(vp->lock);                  /* one CPU at a time (the lease): nothing can contend, the acquires are only counted */
    vpl_note(cls, 0, 0);
#endif
}

/* Host memory shortage (plan: docs/PS5_MEMORY_PRESSURE_NOTE.md).  pmap_enter is called with PMAP_ENTER_NOSLEEP (0x100 on 11.0, 11.4 and 14.4, vm/pmap.h): without it a page-table /
 * pv page shortage sleeps in vm_wait WITH THE CPU LEASE HELD (the fault entry is a lease hold), stalling every Linux task behind one host allocation.  With it pmap_enter returns
 * KERN_RESOURCE_SHORTAGE (6): the MAP returns -EAGAIN, nothing was installed, the Linux side resumes the task (it faults again) and lkl_mm_shortage_backoff(), called by the
 * faulting thread BEFORE it enters Linux (no lease), sleeps while the shortage window is open.  Each shortage extends the window by SHORTAGE_WINDOW_MS. */
#define PMAP_ENTER_NOSLEEP      0x100u
#define KERN_RESOURCE_SHORTAGE  6
#define SHORTAGE_WINDOW_MS      20u
#define SHORTAGE_NAP_MS         5u
#if defined(LKL_CORE_TEST) && LKL_CORE_TEST
static lkl_u32 shortage_inject;                 /* test blobs: the next N MAPs find "no page" without calling pmap_enter (a real shortage is hard to reach in a VM) */
void lkl_mm_test_shortage(lkl_u32 n) { __atomic_store_n(&shortage_inject, n, __ATOMIC_SEQ_CST); }
static int
shortage_injected(void)
{
    lkl_u32 n = __atomic_load_n(&shortage_inject, __ATOMIC_RELAXED);

    while (n && !__atomic_compare_exchange_n(&shortage_inject, &n, n - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        ;
    return n != 0;
}
#else
#define shortage_injected() 0
#endif
static lkl_u64 shortage_until_ns;
static lkl_u32 shortage_word;

static void
shortage_note(void)
{
    lkl_u64 until = OPS->time() + (lkl_u64)SHORTAGE_WINDOW_MS * 1000000ull;

    __atomic_store_n(&shortage_until_ns, until, __ATOMIC_RELEASE);
    STAT_ADD(map_shortage, 1);
}

/* Called by a thread about to enter Linux for a page fault, without the lease: while a MAP found the host short of memory a moment ago, nap here (outside the lease) so the
 * host's page daemon gets the CPU and the free pages instead of a refault storm.  Bounded by the window; returns the number of naps. */
unsigned
lkl_mm_shortage_backoff(void)
{
    unsigned naps = 0;

    while (OPS->time() < __atomic_load_n(&shortage_until_ns, __ATOMIC_ACQUIRE)) {
        (void)lkl_host_wait_ms(&shortage_word, 0, SHORTAGE_NAP_MS);
        naps++;
        if (naps >= 4 * SHORTAGE_WINDOW_MS / SHORTAGE_NAP_MS)
            break;
    }
    if (naps)
        STAT_ADD(map_backoff_naps, naps);
    return naps;
}

static int
range_ok(lkl_u64 address, lkl_u64 length)
{
    return (address & (PAGE_SZ - 1)) == 0 && (length & (PAGE_SZ - 1)) == 0 && length != 0 &&
           address + length > address && address + length <= USER_MAX;
}

/*
 * A target that maps through page tables of its own (core/target/<t>/mm_proj_target.inc on the include path: the PS5, docs/PS5_OWNED_PAGE_TABLES.md) defines MM_PROJ_TARGET_HOOKS and
 * supplies target_op() and target_remove_all(); every other target uses its native pmap (pmap_enter / pmap_remove / pmap_protect).  The native unit is one 4 KiB frame on both.
 */
#if __has_include("mm_proj_target.inc")
#include "mm_proj_target.inc"
#endif
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT && !defined(MM_PROJ_TARGET_HOOKS)
/* FreeBSD VM tiers lack an imported read-only PTE/access walk. Report
 * unsupported rather than pretending pmap_extract proves access bits.
 */
static int target_audit_next(struct lkl_vmproj *vp, lkl_u64 start, lkl_u64 end,
                             lkl_u64 *address, lkl_u64 *pa, lkl_u32 *prot)
{
    (void)vp; (void)start; (void)end; (void)address; (void)pa; (void)prot;
    return -E_NOSYS;
}
#endif

#ifndef MM_PROJ_TARGET_HOOKS
/* The FreeBSD targets: the UNMAPs of one project() call are removed together, with one TLB shootdown (lkl_kimports.h pmap_remove_ranges).  An installing op removes them first. */
struct target_batch {
    char *pmap;
    unsigned count;
    struct lkl_pmap_range range[LKL_PMAP_RANGES];
};
static void
target_batch_init(struct target_batch *b)
{
    b->count = 0;
}
static void
target_batch_end(struct target_batch *b)
{
    if (b->count != 0)
        KI->pmap_remove_ranges(b->pmap, b->range, b->count);
    b->count = 0;
}
#endif

#ifndef MM_PROJ_ATTACH_GRANULE
#define MM_PROJ_ATTACH_GRANULE PAGE_SZ
#endif

void
lkl_mm_stats(struct lkl_mm_stats *out)
{
    *out = (struct lkl_mm_stats){0};
    for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++) {
        const struct mm_counter_slot *s = &counters[cpu];
#define SUM(f) out->f += __atomic_load_n(&s->stats.f, __ATOMIC_RELAXED)
        SUM(vmproj_live); SUM(attached); SUM(attaches); SUM(releases);
        SUM(map_ro); SUM(map_rw); SUM(unmap_calls); SUM(unmap_pages);
        SUM(protect_calls); SUM(stale_ops); SUM(errors);
        SUM(map_shortage); SUM(map_backoff_naps);
#undef SUM
        for (unsigned k = 0; k < 3; k++) {
            lkl_u64 max = __atomic_load_n(&s->optim[k].max, __ATOMIC_RELAXED);
            out->op_n[k] += __atomic_load_n(&s->optim[k].n, __ATOMIC_RELAXED);
            out->op_tsc[k] += __atomic_load_n(&s->optim[k].tsc, __ATOMIC_RELAXED);
            if (max > out->op_max[k])
                out->op_max[k] = max;
        }
    }
}

extern int lkl_printf(const char *fmt, ...);

/* `ps5: stats: vplock`, one line per caller class that took the vmproj lock at least once (core/target/ps5 lkl_target_stats_line, the 15 s hook): n = acquires, cont = acquires that found it held and slept, wait = TSC cycles slept
 * summed, max = the longest single sleep.  Silent where no stats period is set (nothing is counted). */
void
lkl_mm_vplock_line(void)
{
    static const char *const name[VPL_KINDS] = { "map", "unmap", "prot", "flush", "other" };
    unsigned k, cpu;

    for (k = 0; k < VPL_KINDS; k++) {
        lkl_u64 n = 0, cont = 0, wait = 0, max = 0;

        for (cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++) {
            const lkl_u64 m = __atomic_load_n(&counters[cpu].vpl[k].max, __ATOMIC_RELAXED);

            n += __atomic_load_n(&counters[cpu].vpl[k].n, __ATOMIC_RELAXED);
            cont += __atomic_load_n(&counters[cpu].vpl[k].contended, __ATOMIC_RELAXED);
            wait += __atomic_load_n(&counters[cpu].vpl[k].wait, __ATOMIC_RELAXED);
            if (m > max)
                max = m;
        }
        if (n != 0)
            lkl_printf("ps5: stats: vplock cls=%s n=%llu cont=%llu wait=%llu max=%llu\n", name[k], (unsigned long long)n, (unsigned long long)cont, (unsigned long long)wait, (unsigned long long)max);
    }
}

struct lkl_vmproj *
lkl_mm_vmproj_create(void *proc)
{
    struct lkl_vmproj *vp;
    unsigned long i;

    if (proc == NULL)
        return NULL;
    vp = OPS->mem_alloc(sizeof(*vp));
    if (vp == NULL)
        return NULL;
    for (i = 0; i < sizeof(*vp); i++)
        ((char *)vp)[i] = 0;
    vp->lock = OPS->mutex_alloc(LKL_HOST_MUTEX_SPIN);
    if (vp->lock == NULL) {
        OPS->mem_free(vp);
        return NULL;
    }
#ifdef MM_PROJ_TARGET_HOOKS
    ptx_prepare();
#endif
    vp->proc = proc;
    STAT_ADD(vmproj_live, 1);
    return vp;
}

int
lkl_mm_vmproj_destroy(struct lkl_vmproj *vp)
{
    if (vp == NULL)
        return 0;
    vp_lock(vp, VPL_OTHER);
    if (vp->state == ST_ATTACHED) {
        OPS->mutex_unlock(vp->lock);
        return LKL_EBUSY;
    }
    OPS->mutex_unlock(vp->lock);
#ifdef MM_PROJ_TARGET_HOOKS
    target_vp_destroying(vp);
#endif
    /* Release revoked every Linux frame synchronously. Dropping the last
     * native vmspace reference can run map/pager teardown, so do it here,
     * outside Linux's projection_lock and the projector mutex. */
    if (vp->vmspace != NULL)
        KI->vmspace_free(vp->vmspace);
    OPS->mutex_free(vp->lock);
    OPS->mem_free(vp);
    STAT_SUB(vmproj_live, 1);
    return 0;
}

lkl_u64
lkl_mm_vmproj_resident(struct lkl_vmproj *vp)
{
    lkl_u64 n = 0;

    vp_lock(vp, VPL_OTHER);
#ifdef MM_PROJ_RESIDENT
    if (vp->state == ST_ATTACHED)
        n = MM_PROJ_RESIDENT(vp);                                      /* the native pages the target's own tables hold */
#else
    if (vp->state == ST_ATTACHED && KB->pmap_pm_stats != LKL_KABI_ABSENT) {
        long r = *(volatile long *)(vp->pmap + KB->pmap_pm_stats);     /* pm_stats.resident_count */

        n = r > 0 ? (lkl_u64)r : 0;
    }
#endif
    OPS->mutex_unlock(vp->lock);
    return n;
}

lkl_u32
lkl_mm_vmproj_state(const struct lkl_vmproj *vp)
{
    return __atomic_load_n(&vp->state, __ATOMIC_RELAXED);
}

lkl_u64
lkl_mm_vmproj_mm_id(const struct lkl_vmproj *vp)
{
    return vp->mm_id;
}

/* ---- ops ------------------------------------------------------------------------- */

static int
mm_attach(void *opaque, lkl_u64 mm_id, lkl_s32 pid, lkl_s32 tid, lkl_u64 *granule)
{
    struct lkl_vmproj *vp = opaque;
    void *vm;
    int err = 0;

    if (vp == NULL || granule == NULL || mm_id == 0)
        return -E_INVAL;
    vp_lock(vp, VPL_OTHER);
    if (vp->state == ST_ATTACHED) {
        err = -E_BUSY;
    } else if (vp->state == ST_RELEASED) {
        err = -E_SHUTDOWN;
#ifndef MM_PROJ_TARGET_HOOKS
    } else if (KI->pmap_young == NULL || KI->pmap_remove_ranges == NULL) {
        err = -E_NOSYS;                         /* a FreeBSD loader without the pmap thunks (lkl_kimports.h v8, v10) cannot age or revoke the endpoint's pages */
#endif
    } else {
        vm = KI->vmspace_acquire_ref(vp->proc);
        if (vm == NULL) {
            err = -E_SRCH;
        } else {
            vp->vmspace = vm;
            vp->pmap = (char *)vm + KB->vmspace_vm_pmap;
            vp->mm_id = mm_id;
            vp->pid = pid;
            vp->tid = tid;
#if defined(MM_PROJ_TARGET_HOOKS) && defined(LKL_SMP)
            target_vp_attached(vp);         /* register while the pmap and vp are locked, before publication */
#endif
            __atomic_store_n(&vp->state, ST_ATTACHED, __ATOMIC_RELEASE);
            STAT_ADD(attaches, 1);
            STAT_ADD(attached, 1);
            *granule = MM_PROJ_ATTACH_GRANULE;
        }
    }
    OPS->mutex_unlock(vp->lock);
#if defined(MM_PROJ_TARGET_HOOKS) && !defined(LKL_SMP)
    if (err == 0)
        target_vp_attached(vp);                 /* the PS5: registry + the private page-table pool (mm_proj_target.inc) */
#endif
    if (err != 0)
        STAT_ADD(errors, 1);
    return err;
}


static int
one_op(struct lkl_vmproj *vp, struct target_batch *tb, const struct lkl_mm_projection *o)
{
#ifdef MM_PROJ_TARGET_HOOKS
    return target_op(vp, tb, o);
#else
    lkl_u64 end;
    lkl_u32 prot = o->prot;

    if (o->mm_id != vp->mm_id)
        return -E_INVAL;
    if ((prot & ~7u) != 0)
        return -E_INVAL;
    switch (o->kind) {
    case LKL_MM_PROJECT_MAP: {
        lkl_u64 idx;
        void *page;
        int e;

        /* exactly one 4 KiB frame; x86 has no write-only mapping */
        if (!range_ok(o->address, o->length) || o->length != PAGE_SZ || (o->physical_offset & (PAGE_SZ - 1)) ||
            !(prot & LKL_MM_PROT_READ))
            return -E_INVAL;
        idx = o->physical_offset / PAGE_SZ;
        if (lkl_ram_frame == NULL)
            return -E_RANGE;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return -E_NODEV;
        }
        if (idx < lkl_ram_nframes) {
            page = lkl_ram_frame[idx].page;
        } else {
            /* Beyond LKL RAM: a page of the shared-memory window (Linux only emits such an offset for a live hostshm file).  Its address is
             * RAM base + offset, wrapping like Linux's own physical addresses.  An unknown, retired or revoked slot, a write to a read-only
             * object or any execute is refused (the task gets SIGBUS), never fatal. */
            if (lkl_win_page(lkl_host_ram_base() + o->physical_offset, prot, &page) != 0)
                return -E_RANGE;
        }
        target_batch_end(tb);
        /* flags = the access type (== prot) | NOSLEEP: never sleep for a page under the lease; no WIRED: evictable only by us */
        e = shortage_injected() ? KERN_RESOURCE_SHORTAGE : KI->pmap_enter(vp->pmap, o->address, page, (lkl_u8)prot, prot | PMAP_ENTER_NOSLEEP, 0);
        if (e == KERN_RESOURCE_SHORTAGE) {
            shortage_note();
            return -E_AGAIN;
        }
        if (e != 0)
            return -E_NOMEM;
        if (prot & LKL_MM_PROT_WRITE)
            STAT_ADD(map_rw, 1);
        else
            STAT_ADD(map_ro, 1);
        return 0;
    }
    case LKL_MM_PROJECT_UNMAP:
        if (!range_ok(o->address, o->length))
            return -E_INVAL;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return 0;
        }
        if (tb->count == LKL_PMAP_RANGES)
            target_batch_end(tb);
        tb->pmap = vp->pmap;
        tb->range[tb->count++] = (struct lkl_pmap_range){ o->address, o->address + o->length };
        STAT_ADD(unmap_calls, 1);
        STAT_ADD(unmap_pages, o->length / PAGE_SZ);
        return 0;
    case LKL_MM_PROJECT_PROTECT:
        if (!range_ok(o->address, o->length))
            return -E_INVAL;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return 0;
        }
        end = o->address + o->length;
        if (!(prot & LKL_MM_PROT_READ))
            KI->pmap_remove(vp->pmap, o->address, end);       /* nothing readable remains */
        else
            KI->pmap_protect(vp->pmap, o->address, end, (lkl_u8)prot);
        STAT_ADD(protect_calls, 1);
        return 0;
    default:
        return -E_INVAL;                    /* PARK and anything else */
    }
#endif
}

/* Per-op timers (the PS5's lease-phase dump, `ps5: lease: ops`): how long MAP / UNMAP / PROTECT run inside the projector (the lease is held across them).  Off where no stats period is set. */
static void
op_timed(unsigned kind, lkl_u64 cycles)
{
    unsigned slot;
    struct mm_counter_slot *s;

    if (kind > 2)
        return;
    slot = lkl_mm_counter_slot();
    s = &counters[slot];
    if (slot == LKL_MM_COUNTER_CPUS) {
        lkl_u64 cur = __atomic_load_n(&s->optim[kind].max, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->optim[kind].n, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->optim[kind].tsc, cycles, __ATOMIC_RELAXED);
        while (cur < cycles && !__atomic_compare_exchange_n(&s->optim[kind].max, &cur, cycles, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
    } else {
        s->optim[kind].n++;
        s->optim[kind].tsc += cycles;
        if (cycles > s->optim[kind].max)
            s->optim[kind].max = cycles;
    }
}

/* The timer slot of an op kind (0 MAP, 1 UNMAP, 2 PROTECT, 3 other). */
static unsigned
op_slot(lkl_u32 kind)
{
    return kind == LKL_MM_PROJECT_MAP ? 0u : kind == LKL_MM_PROJECT_UNMAP ? 1u : kind == LKL_MM_PROJECT_PROTECT ? 2u : 3u;
}

/* End of a batch (vp->lock held): the target issues what the batch's ops deferred (ONE invalidate for the whole call).  Its time is charged to the last op's kind (cycles only, not a call: `ps5: lease: ops`). */
static void
batch_end(struct target_batch *tb, const struct lkl_mm_projection *ops, lkl_u32 count)
{
    if (LKL_TARGET_STATS_PERIOD_NS != 0 && count != 0 && ops != NULL) {
        const lkl_u64 t0 = op_tsc();
        const unsigned kind = op_slot(ops[count - 1].kind);
        const unsigned slot = lkl_mm_counter_slot();

        target_batch_end(tb);
        if (kind <= 2) {
            if (slot == LKL_MM_COUNTER_CPUS)
                __atomic_fetch_add(&counters[slot].optim[kind].tsc, op_tsc() - t0, __ATOMIC_RELAXED);
            else
                counters[slot].optim[kind].tsc += op_tsc() - t0;
        }
    } else {
        target_batch_end(tb);
    }
}

static int
mm_project(void *opaque, const struct lkl_mm_projection *ops, lkl_u32 count)
{
    struct lkl_vmproj *vp = opaque;
    struct target_batch tb;
    lkl_u32 i;
    int err = 0;

    if (vp == NULL || (ops == NULL && count != 0))
        return -E_INVAL;
    vp_lock(vp, vpl_class(ops, count));
    target_batch_init(&tb);
    if (vp->state == ST_NEW) {
        err = -E_INVAL;
    } else {
        for (i = 0; i < count && err == 0; i++) {
            if (LKL_TARGET_STATS_PERIOD_NS != 0) {
                const lkl_u64 t0 = op_tsc();

                err = one_op(vp, &tb, &ops[i]);
                op_timed(op_slot(ops[i].kind), op_tsc() - t0);
            } else {
                err = one_op(vp, &tb, &ops[i]);
            }
        }
    }
    batch_end(&tb, ops, count);                 /* before the vmproj lock drops, whatever the result: a cleared translation must not outlive the call */
    OPS->mutex_unlock(vp->lock);
    if (err != 0)
        STAT_ADD(errors, 1);
    return err;
}

static int
mm_project_checked(void *opaque, const struct lkl_mm_projection *ops,
                   lkl_u32 count, const lkl_u64 *seq, lkl_u64 expected)
{
    struct lkl_vmproj *vp = opaque;
    struct target_batch tb;
    lkl_u32 i;
    int err = 0;

    if (!vp || !seq || (!ops && count))
        return -E_INVAL;
    vp_lock(vp, vpl_class(ops, count));
    target_batch_init(&tb);
    /* Acquire: pairs with the Linux side's release increments of the sequence (queue, notifier START); the vmproj lock just taken already orders every drain that completed before this compare. */
    if (__atomic_load_n(seq, __ATOMIC_ACQUIRE) != expected)
        err = -E_STALE;
    else if (vp->state != ST_ATTACHED)
        err = -E_NODEV;
    else {
        for (i = 0; i < count && !err; i++) {
            if (LKL_TARGET_STATS_PERIOD_NS != 0) {
                const lkl_u64 t0 = op_tsc();

                err = one_op(vp, &tb, &ops[i]);
                op_timed(op_slot(ops[i].kind), op_tsc() - t0);
            } else {
                err = one_op(vp, &tb, &ops[i]);
            }
        }
    }
    batch_end(&tb, ops, count);
    OPS->mutex_unlock(vp->lock);
    if (err && err != -E_STALE)
        STAT_ADD(errors, 1);
    return err;
}

static int
mm_release(void *opaque, lkl_u64 mm_id)
{
    struct lkl_vmproj *vp = opaque;
    int err = 0;

    if (vp == NULL)
        return -E_INVAL;
    vp_lock(vp, VPL_OTHER);
    if (vp->state == ST_RELEASED) {
        /* idempotent */
    } else if (vp->state == ST_NEW || vp->mm_id != mm_id) {
        err = -E_INVAL;
    } else {
        /* Linux frees the frames after the mm release: leave no native entry behind. */
#ifdef MM_PROJ_TARGET_HOOKS
        target_remove_all(vp);
#else
        KI->pmap_remove(vp->pmap, 0, USER_MAX);
#endif
        vp->pmap = NULL;
        __atomic_store_n(&vp->state, ST_RELEASED, __ATOMIC_RELEASE);
        STAT_ADD(releases, 1);
        STAT_SUB(attached, 1);
    }
    OPS->mutex_unlock(vp->lock);
    if (err != 0)
        STAT_ADD(errors, 1);
    return err;
}

/*
 * Accessed bit (lkl_mm.h `young`).  Linux holds a PTE spinlock and has pinned this projector (detach and release wait for the pin), so the vmproj mutex is never taken:
 * state and pmap were published before the attach's release store and stay until release, which cannot run while the pin is held.  The target reads and clears the
 * bits: the PS5 walks the tables it owns without a lock (mm_proj_target.inc); the FreeBSD targets ask the loader's pmap thunk, which only TRIES the pmap lock.
 */
static int
mm_young(void *opaque, lkl_u64 mm_id, lkl_u64 address, lkl_u64 length)
{
    struct lkl_vmproj *vp = opaque;

    if (vp == NULL || !range_ok(address, length))
        return -E_INVAL;
    if (__atomic_load_n(&vp->state, __ATOMIC_ACQUIRE) != ST_ATTACHED || vp->mm_id != mm_id)
        return 0;
#ifdef MM_PROJ_TARGET_HOOKS
    return target_young(vp, address, length);
#else
    return KI->pmap_young(vp->pmap, address, address + length) != 0;
#endif
}

#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
/* Diagnostic-only read-only walk: vp->lock precedes the native pmap lock. */
static int mm_audit_next(void *opaque, lkl_u64 start, lkl_u64 end,
                         lkl_u64 *address, lkl_u64 *pa, lkl_u32 *prot)
{
    struct lkl_vmproj *vp = opaque;
    int result;

    if (!vp || !address || !pa || !prot || start >= end)
        return -E_INVAL;
    OPS->mutex_lock(vp->lock);
    result = vp->state == ST_ATTACHED
        ? target_audit_next(vp, start, end, address, pa, prot)
        : -E_NODEV;
    OPS->mutex_unlock(vp->lock);
    return result;
}
#endif
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
static int mm_audit_frame(lkl_u64 offset, lkl_u64 *pa)
{
    lkl_u64 idx;

    if (!pa || (offset & (PAGE_SZ - 1)))
        return -E_INVAL;
    idx = offset / PAGE_SZ;
    if (idx < lkl_ram_nframes) {
        *pa = lkl_ram_frame_pa(idx);
        return 0;
    }
#ifdef MM_PROJ_TARGET_HOOKS
    return lkl_win_pa(lkl_host_ram_base() + offset, LKL_MM_PROT_READ, pa);
#else
    return -E_NOSYS;
#endif
}
#endif
const struct lkl_mm_ops lkl_mm_ops = {
    .attach = mm_attach,
    .project = mm_project,
    .release = mm_release,
    .project_checked = mm_project_checked,
    .young = mm_young,
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
    .size = sizeof(struct lkl_mm_ops),
    .audit_next = mm_audit_next,
    .audit_frame = mm_audit_frame,
#endif
};

int
lkl_mm_register(void)
{
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
    return lkl_ext_user_register_projection_ops_audit(&lkl_mm_ops,
                                                      sizeof(lkl_mm_ops));
#else
    return lkl_ext_user_register_projection_ops(&lkl_mm_ops);
#endif
}
