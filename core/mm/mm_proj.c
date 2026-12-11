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
 * No printing, no FreeBSD panic: failures are returned as negative errnos.
 */
#include <stddef.h>
#include "lkl_mm.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_mm_counter.h"
#include "window.h"
#include "lkl_target.h"

/*
 * Projection trace (test blobs only): with the quartet shim every attach, operation and release is written to the core's log ring as one compact line, so a FreeBSD-VM run of the real
 * Linux quartet kernel (an exec, a fork, a static ELF) yields the exact sequence the PS5 projector will have to follow; tests/core_mm_host.py --ps5 replays such a trace against the
 * Sony pmap model (docs/PS5_P3_MEMORY_SEQUENCE.md).  Lines (hex unless noted, one space apart):
 *   mmt A <mm_id> <pid> <tid>                                       attach (the projector answered the granule)
 *   mmt O <mm_id> <kind> <address> <length> <physical_offset> <prot> <reserved> <rc>   one operation; rc is the signed result in decimal
 *   mmt R <mm_id>                                                   release
 * Defined by -DLKL_QUARTET_SHIM=1 unless -DLKL_MM_TRACE_OFF=1; never present in a production blob.
 */
#if defined(LKL_QUARTET_SHIM) && !defined(LKL_MM_TRACE_OFF)
#define LKL_MM_TRACE 1
static void
mmt_emit(char kind, int nwords, const lkl_u64 *w, int rc, int with_rc)
{
    char line[160];
    int n = 0, i, k;

    line[n++] = 'm'; line[n++] = 'm'; line[n++] = 't'; line[n++] = ' '; line[n++] = kind;
    for (i = 0; i < nwords; i++) {
        line[n++] = ' ';
        for (k = 60; k > 0 && ((w[i] >> k) & 0xf) == 0; k -= 4)
            ;
        for (; k >= 0; k -= 4)
            line[n++] = "0123456789abcdef"[(w[i] >> k) & 0xf];
    }
    if (with_rc) {
        char dec[12];
        int d = 0;
        unsigned u = rc < 0 ? (unsigned)(-rc) : (unsigned)rc;

        line[n++] = ' ';
        if (rc < 0)
            line[n++] = '-';
        do { dec[d++] = (char)('0' + u % 10); u /= 10; } while (u != 0);
        while (d != 0)
            line[n++] = dec[--d];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, n);
}
static void
mmt_op(lkl_u64 mm_id, const struct lkl_mm_projection *o, int rc)
{
    lkl_u64 w[7] = { mm_id, o->kind, o->address, o->length, o->physical_offset, o->prot, o->reserved };

    mmt_emit('O', 7, w, rc, 1);
}
static void
mmt_ev(char kind, lkl_u64 mm_id, lkl_s32 pid, lkl_s32 tid)
{
    lkl_u64 w[3] = { mm_id, (lkl_u64)(lkl_u32)pid, (lkl_u64)(lkl_u32)tid };

    mmt_emit(kind, kind == 'A' ? 3 : 1, w, 0, 0);
}
#endif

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
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    lkl_u32 ptx_registered;
#endif
#if LKL_TARGET_RAM_DONATION
    lkl_u32 upper_charged;            /* conservative upper-table charge until this pmap is destroyed */
    lkl_u64 reclaim_cursor;          /* next projection window to consider under PT pressure */
#endif
};

static struct mm_counter_slot {
    struct lkl_mm_stats stats;
    struct { lkl_u64 n, tsc, max; } optim[3];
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


/*
 * The projection granule.  A target whose native mapping granule exceeds 4 KiB (core/target/<t>/mm_proj_target.inc on the include path; docs/PS5_QUARTET_DESIGN.md) supplies
 * granule_op() and granule_remove_all(); the test-only quartet shim (-DLKL_QUARTET_SHIM=1, mm_proj_quartet_shim.inc) does the same over the 4 KiB pmap.  The constant tests
 * on MM_PROJ_GRANULE are folded away on the 4 KiB targets, whose code is unchanged.
 */
#if __has_include("mm_proj_target.inc")
#include "mm_proj_target.inc"
#elif defined(LKL_QUARTET_SHIM) && LKL_QUARTET_SHIM
#include "mm_proj_quartet_shim.inc"
#else
#define MM_PROJ_GRANULE LKL_TARGET_PMAP_GRANULE
static int granule_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o) __attribute__((unused));
static int granule_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o) { (void)vp; (void)o; return -E_INVAL; }
static void granule_remove_all(struct lkl_vmproj *vp) __attribute__((unused));
static void granule_remove_all(struct lkl_vmproj *vp) { (void)vp; }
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

#ifndef MM_PROJ_ATTACH_GRANULE
#define MM_PROJ_ATTACH_GRANULE MM_PROJ_GRANULE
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
    vp->lock = OPS->mutex_alloc(0);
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
    OPS->mutex_lock(vp->lock);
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

    OPS->mutex_lock(vp->lock);
    if (vp->state == ST_ATTACHED && KB->pmap_pm_stats != LKL_KABI_ABSENT) {
        long r = *(volatile long *)(vp->pmap + KB->pmap_pm_stats);     /* pm_stats.resident_count */

        n = (r > 0 ? (lkl_u64)r : 0) * (LKL_TARGET_PMAP_GRANULE / PAGE_SZ);   /* resident_count counts native mapping groups: 1 page per group on the 4 KiB targets */
    }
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
    OPS->mutex_lock(vp->lock);
    if (vp->state == ST_ATTACHED) {
        err = -E_BUSY;
    } else if (vp->state == ST_RELEASED) {
        err = -E_SHUTDOWN;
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
#ifdef LKL_MM_TRACE
            mmt_ev('A', mm_id, pid, tid);
#endif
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
range_ok(lkl_u64 address, lkl_u64 length)
{
    return (address & (PAGE_SZ - 1)) == 0 && (length & (PAGE_SZ - 1)) == 0 && length != 0 &&
           address + length > address && address + length <= USER_MAX;
}


static int
one_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    lkl_u64 end;
    lkl_u32 prot = o->prot;

    if (MM_PROJ_GRANULE != PAGE_SZ)
        return granule_op(vp, o);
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
        end = o->address + o->length;
        KI->pmap_remove(vp->pmap, o->address, end);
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
}

/* Per-op timers (the PS5's lease-phase dump, `ps5: lease: ops`): how long MAP / UNMAP / PROTECT run inside the projector (the lease is held across them).  Off where no stats period is set. */
static lkl_u64
op_tsc(void)
{
    unsigned int aux;

    return __builtin_ia32_rdtscp(&aux);
}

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

static int
mm_project(void *opaque, const struct lkl_mm_projection *ops, lkl_u32 count)
{
    struct lkl_vmproj *vp = opaque;
    lkl_u32 i;
    int err = 0;

    if (vp == NULL || (ops == NULL && count != 0))
        return -E_INVAL;
    OPS->mutex_lock(vp->lock);
    if (vp->state == ST_NEW) {
        err = -E_INVAL;
    } else {
        for (i = 0; i < count && err == 0; i++) {
            if (LKL_TARGET_STATS_PERIOD_NS != 0) {
                const lkl_u64 t0 = op_tsc();

                err = one_op(vp, &ops[i]);
                op_timed(ops[i].kind == LKL_MM_PROJECT_MAP ? 0u : ops[i].kind == LKL_MM_PROJECT_UNMAP ? 1u : ops[i].kind == LKL_MM_PROJECT_PROTECT ? 2u : 3u, op_tsc() - t0);
            } else {
                err = one_op(vp, &ops[i]);
            }
#ifdef LKL_MM_TRACE
            mmt_op(vp->mm_id, &ops[i], err);
#endif
        }
    }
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
    lkl_u32 i;
    int err = 0;

    if (!vp || !seq || (!ops && count))
        return -E_INVAL;
    OPS->mutex_lock(vp->lock);
    if (__atomic_load_n(seq, __ATOMIC_SEQ_CST) != expected)
        err = -E_STALE;
    else if (vp->state != ST_ATTACHED)
        err = -E_NODEV;
    else {
        for (i = 0; i < count && !err; i++) {
            if (LKL_TARGET_STATS_PERIOD_NS != 0) {
                const lkl_u64 t0 = op_tsc();

                err = one_op(vp, &ops[i]);
                op_timed(ops[i].kind == LKL_MM_PROJECT_MAP ? 0u : ops[i].kind == LKL_MM_PROJECT_UNMAP ? 1u : ops[i].kind == LKL_MM_PROJECT_PROTECT ? 2u : 3u, op_tsc() - t0);
            } else {
                err = one_op(vp, &ops[i]);
            }
#ifdef LKL_MM_TRACE
            mmt_op(vp->mm_id, &ops[i], err);
#endif
        }
    }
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
    OPS->mutex_lock(vp->lock);
    if (vp->state == ST_RELEASED) {
        /* idempotent */
    } else if (vp->state == ST_NEW || vp->mm_id != mm_id) {
        err = -E_INVAL;
    } else {
        /* Linux frees the frames after the mm release: leave no native entry behind. */
#if defined(MM_PROJ_TARGET_HOOKS) && defined(LKL_SMP)
        ptx_set_domain(vp->pmap, 0);
#endif
        if (MM_PROJ_GRANULE != PAGE_SZ)
            granule_remove_all(vp);
        else
            KI->pmap_remove(vp->pmap, 0, USER_MAX);
#ifdef MM_PROJ_TARGET_HOOKS
        ptx_upper_release(vp);       /* pmap_remove emptied the guest's upper tables */
#endif
        vp->pmap = NULL;
        __atomic_store_n(&vp->state, ST_RELEASED, __ATOMIC_RELEASE);
        STAT_ADD(releases, 1);
        STAT_SUB(attached, 1);
#ifdef LKL_MM_TRACE
        mmt_ev('R', mm_id, 0, 0);
#endif
    }
    OPS->mutex_unlock(vp->lock);
    if (err != 0)
        STAT_ADD(errors, 1);
    return err;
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
        *pa = lkl_ram_frame[idx].pa;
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
