/* Native-only import cases.  All temporary objects belong to this invocation.
 * Cases whose native KPIs can sleep without a deadline (socket creation and
 * teardown) run on the persistent supervisor through iface_isolation_run_owned;
 * the CLI's wait stays signal/deadline cancellable, but an already-entered
 * native KPI is never claimed interrupted.  Cases that only use M_NOWAIT/
 * NOSLEEP KPIs run directly on the ioctl thread.  Every case that acquires a
 * resource holds it live across FIXTURE/RUNNING gates (outside every native
 * lock) and releases it unconditionally if a gate reports cancellation.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/errno.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/proc.h>
#include <sys/kthread.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/callout.h>
#include <sys/time.h>
#include <sys/smp.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/sockbuf.h>
#include <sys/uio.h>
#include <sys/poll.h>
#include <net/vnet.h>
#include <netinet/in.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_page.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "../lkl_loader/lkl_compat110.h"	/* stock 11.0: nstosbt, sbttons, C_CATCH */
#include "iface_isolation.h"
#include "iface_control.h"
#include <sys/resourcevar.h>
#include <sys/signalvar.h>
#include <sys/syscallsubr.h>
#include <vm/vm_param.h>
#include <vm/vm_extern.h>


static uint64_t
ib_now(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

typedef int (*ib_case_fn)(struct iface_context *);

/* FIXTURE/RUNNING gate for a case that holds its real resources.  No native
 * lock may be held.  A nonzero return means stop: the caller must run its
 * unconditional cleanup, never skip it.
 */
static int
ib_gate(struct iface_context *ctx, unsigned int stage)
{
    int error;

    error = iface_case_checkpoint(ctx, stage);
    if (error == 0 && iface_isolation_cancelled(ctx))
        error = ECANCELED;
    if (error != 0) {
        ctx->result->observed_errno = error;
        iface_check(ctx, false,
            "case cancelled by the control plane or deadline before completion");
    }
    return (error);
}

/* Runs on the executing worker (curthread): establish a real native VNET scope
 * before any V_ use, restore it, and verify critical nesting is unchanged.
 */
static int
ib_scoped(struct iface_context *ctx, ib_case_fn fn)
{
    struct thread *td = curthread;
    u_int entry_critnest = td->td_critnest;
    int error;
#ifdef VIMAGE
    struct vnet *target = curvnet != NULL ? curvnet : vnet0;

    if (!iface_check(ctx, target != NULL &&
        target->vnet_magic_n == VNET_MAGIC_N,
        "native VNET context is invalid on the executing worker"))
        return (ENXIO);
    CURVNET_SET_QUIET(target);
    error = fn(ctx);
    if (!iface_check(ctx, curvnet == target,
        "owned native case leaked its native VNET context"))
        curvnet = target; /* restore only this worker's owned scope */
    CURVNET_RESTORE();
#else
    error = fn(ctx);
#endif
    iface_check(ctx, td->td_critnest == entry_critnest,
        "owned native callback leaked critical nesting");
    return (error);
}

static bool
ib_error(struct iface_context *ctx, int error, int expected, const char *why)
{
    ctx->result->observed_errno = error;
    return (iface_check(ctx, error == expected, why));
}

/* No externally shared locks: an incorrect import cannot be hidden by an
 * inline native fast path.  Each member of a lock family runs the lifecycle.
 */
static int
ib_mutex(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct mtx m;

    bzero(&m, sizeof(m));
    (i->mtx_init)(__DEVOLATILE(void *, &m.mtx_lock), "iface mutex", NULL, MTX_DEF);
    IFACE_SHARED_MUTEX_INIT(ctx, mtx_initialized(&m) && m.mtx_lock == MTX_UNOWNED);
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) != 0 ||
        ib_gate(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;
    (i->mtx_lock_flags_)(__DEVOLATILE(void *, &m.mtx_lock), 0, __FILE__, __LINE__);
    IFACE_SHARED_MUTEX_OWNED(ctx, mtx_owned(&m));
    (i->mtx_unlock_flags_)(__DEVOLATILE(void *, &m.mtx_lock), 0, __FILE__, __LINE__);
    IFACE_SHARED_MUTEX_RELEASED(ctx, m.mtx_lock == MTX_UNOWNED);
out:
    (i->mtx_destroy_)(__DEVOLATILE(void *, &m.mtx_lock));
    IFACE_SHARED_MUTEX_DESTROYED(ctx, !mtx_initialized(&m));
    return (0);
}

static int
ib_sx(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct sx s;
    int error;

    bzero(&s, sizeof(s));
    (i->sx_init_flags)(&s, "iface sx", 0);
    IFACE_SHARED_SX_INIT(ctx, s.sx_lock == SX_LOCK_UNLOCKED);
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) != 0 ||
        ib_gate(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;
    error = (i->sx_xlock_)(&s, 0, __FILE__, __LINE__);
    ib_error(ctx, error, 0, "sx_xlock returned error");
    IFACE_SHARED_SX_XOWNED(ctx, sx_xlocked(&s));
    (i->sx_xunlock_)(&s, __FILE__, __LINE__);
    IFACE_SHARED_SX_XRELEASED(ctx, s.sx_lock == SX_LOCK_UNLOCKED);
    error = (i->sx_slock_)(&s, 0, __FILE__, __LINE__);
    ib_error(ctx, error, 0, "sx_slock returned error");
    IFACE_SHARED_SX_SOWNED(ctx, (s.sx_lock & SX_LOCK_SHARED) != 0 &&
        SX_SHARERS(s.sx_lock) == 1);
    (i->sx_sunlock_)(&s, __FILE__, __LINE__);
    IFACE_SHARED_SX_SRELEASED(ctx, s.sx_lock == SX_LOCK_UNLOCKED);
out:
    (i->sx_destroy)(&s);
    IFACE_SHARED_SX_DESTROYED(ctx, s.sx_lock == SX_LOCK_DESTROYED);
    return (0);
}

static int
ib_thread_lock(struct iface_context *ctx)
{
    struct thread *td = ctx->td;
    u_int nesting;
    bool owned;

    nesting = td->td_critnest;
    (ctx->imports->thread_lock_flags_)(td, 0, __FILE__, __LINE__);
    owned = mtx_owned(td->td_lock) && td->td_critnest > nesting;
    (ctx->imports->mtx_unlock_spin_flags_)(__DEVOLATILE(void *, &td->td_lock->mtx_lock),
        0, __FILE__, __LINE__);
    iface_check(ctx, owned, "thread_lock did not acquire scheduler spin lock");
    iface_check(ctx, td->td_critnest == nesting,
        "spin unlock did not restore critical nesting");
    return (0);
}

static int
ib_malloc(struct iface_context *ctx)
{
    struct malloc_type *type = ctx->imports->m_lkl;
    unsigned char *p;
    size_t n;
    bool zero = true, stored = true;

    if (!iface_check(ctx, type != NULL, "m_lkl missing"))
        return (0);
#if __FreeBSD_version >= 1400000
    iface_check(ctx, type->ks_version == M_VERSION,
#else
    iface_check(ctx, type->ks_magic == M_MAGIC,
#endif
        "m_lkl does not describe a live native malloc type");
    iface_check(ctx, type->ks_shortdesc != NULL &&
        strcmp(type->ks_shortdesc, "lkl-ifacetest") == 0,
        "m_lkl does not describe the isolated table's malloc type");
    p = (ctx->imports->malloc)(64, type, M_NOWAIT | M_ZERO);
    if (!iface_check(ctx, p != NULL, "malloc M_NOWAIT failed")) {
        ctx->result->observed_errno = ENOMEM;
        return (0);
    }
    /* The live allocation is held across both gates; freed unconditionally. */
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) == 0 &&
        ib_gate(ctx, IFACE_CASE_RUNNING) == 0) {
        for (n = 0; n < 64; n++) {
            zero &= p[n] == 0;
            p[n] = (unsigned char)(n + 1);
        }
        for (n = 0; n < 64; n++)
            stored &= p[n] == (unsigned char)(n + 1);
        iface_check(ctx, zero, "malloc M_ZERO returned nonzero bytes");
        iface_check(ctx, stored,
            "malloc storage did not retain written bytes");
    }
    (ctx->imports->free)(p, type);
    return (0);
}

struct ib_external {
    unsigned int released;
    char bytes[16];
};

#if __FreeBSD_version >= 1400000
static void
ib_ext_free(struct mbuf *m)
{
    struct ib_external *e = m->m_ext.ext_arg1;

    e->released++;
}
#else
static void
ib_ext_free(struct mbuf *m, void *arg, void *unused)
{
    struct ib_external *e = arg;

    (void)m;
    (void)unused;
    e->released++;
}
#endif

static int
ib_mbuf(struct iface_context *ctx)
{
    struct ib_external e[2];
    struct mbuf *a, *b;

    if (!iface_check(ctx, ctx->imports->m_freem != NULL,
        "m_freem import is unbound"))
        return (0);
    bzero(e, sizeof(e));
    a = m_get(M_NOWAIT, MT_DATA);
    b = m_get(M_NOWAIT, MT_DATA);
    if (a == NULL || b == NULL) {
        m_freem(a);
        m_freem(b);
        ctx->result->observed_errno = ENOBUFS;
        iface_check(ctx, false, "M_NOWAIT mbuf fixture allocation failed");
        return (0);
    }
    m_extadd(a, e[0].bytes, sizeof(e[0].bytes), ib_ext_free,
        &e[0], NULL, 0, EXT_MOD_TYPE);
    m_extadd(b, e[1].bytes, sizeof(e[1].bytes), ib_ext_free,
        &e[1], NULL, 0, EXT_MOD_TYPE);
    a->m_next = b;
    /* The real two-mbuf chain with external buffers is live at both gates;
     * m_freem below is the cleanup on every path, cancelled or not.
     */
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) == 0)
        (void)ib_gate(ctx, IFACE_CASE_RUNNING);
    ctx->imports->m_freem(a);
    iface_check(ctx, e[0].released == 1 && e[1].released == 1,
        "m_freem did not release both chain external buffers exactly once");
    ctx->imports->m_freem(NULL);
    iface_check(ctx, e[0].released == 1 && e[1].released == 1,
        "m_freem(NULL) changed release witnesses");
    return (0);
}

/* NOWAIT no-object page fixtures have the same unmanaged/wired contract as
 * page_block_alloc, without entering its uncancellable memory-pressure wait.
 */
static vm_page_t
ib_page(void)
{
#if __FreeBSD_version >= 1400000
    return (vm_page_alloc_noobj(VM_ALLOC_WIRED | VM_ALLOC_NOWAIT));
#else
    return (vm_page_alloc(NULL, 0, VM_ALLOC_WIRED | VM_ALLOC_NOOBJ |
        VM_ALLOC_NOBUSY | VM_ALLOC_NOWAIT));
#endif
}

static void
ib_page_free(vm_page_t m)
{
#if __FreeBSD_version >= 1400000
    (void)vm_page_unwire_noq(m);
#else
    vm_page_lock(m);
    vm_page_unwire(m, PQ_NONE);
    vm_page_unlock(m);
#endif
    vm_page_free(m);
}

static int
ib_mapping(struct iface_context *ctx, const char *id)
{
    const struct lkl_kimports *i = ctx->imports;
    vm_offset_t va;
    vm_page_t m;
    void *pages[1];
    int error, stop;
    bool qmap;

    va = i->kva_alloc(PAGE_SIZE);
    if (!iface_check(ctx, va != 0, "kva_alloc failed")) {
        ctx->result->observed_errno = ENOMEM;
        return (0);
    }
    iface_check(ctx, (va & PAGE_MASK) == 0 && va >= VM_MIN_KERNEL_ADDRESS,
        "kva_alloc did not return page-aligned kernel address");
    m = ib_page();
    if (m == NULL) {
        i->kva_free(va, PAGE_SIZE);
        ctx->result->observed_errno = ENOMEM;
        iface_check(ctx, false, "NOWAIT page fixture allocation failed");
        return (0);
    }
    qmap = strcmp(id, "kimports.pmap_qenter") == 0 ||
        strcmp(id, "kimports.pmap_qremove") == 0 ||
        strcmp(id, "kimports.kva_alloc") == 0 ||
        strcmp(id, "kimports.kva_free") == 0;
    if (qmap) {
        pages[0] = m;
        i->pmap_qenter(va, pages, 1);
    } else {
        error = i->pmap_enter(kernel_pmap, va, m,
            VM_PROT_READ | VM_PROT_WRITE, PMAP_ENTER_NOSLEEP |
            VM_PROT_READ | VM_PROT_WRITE, 0);
        if (!ib_error(ctx, error, KERN_SUCCESS, "pmap_enter failed")) {
            ib_page_free(m);
            i->kva_free(va, PAGE_SIZE);
            return (0);
        }
    }
    iface_check(ctx, pmap_kextract(va) == VM_PAGE_TO_PHYS(m),
        "pmap mapping resolves to wrong physical page");
    *(volatile unsigned long *)va = (unsigned long)va;
    iface_check(ctx, *(volatile unsigned long *)va == (unsigned long)va,
        "pmap mapping is not writable");
    /* Mapped kernel page and KVA are live at both gates (no native lock). */
    stop = ib_gate(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ib_gate(ctx, IFACE_CASE_RUNNING);
    if (!qmap) {
        if (stop == 0) {
            i->pmap_protect(kernel_pmap, va, va + PAGE_SIZE, VM_PROT_READ);
            iface_check(ctx, (*vtopte(va) & (PG_V | PG_RW)) == PG_V,
                "pmap_protect did not remove PTE write permission");
            iface_check(ctx, *(volatile unsigned long *)va == (unsigned long)va,
                "pmap_protect did not preserve readable contents");
        }
        i->pmap_remove(kernel_pmap, va, va + PAGE_SIZE);
    } else {
        i->pmap_qremove(va, 1);
    }
    iface_check(ctx, (*vtopte(va) & PG_V) == 0,
        "pmap removal left a valid translation");
    ib_page_free(m);
    i->kva_free(va, PAGE_SIZE);
    return (0);
}

static int
ib_map_lock(struct iface_context *ctx)
{
    struct vm_map map;

    bzero(&map, sizeof(map));
    vm_map_init(&map, kernel_pmap, PAGE_SIZE, 2 * PAGE_SIZE);
    (ctx->imports->vm_map_lock_)(&map, __FILE__, __LINE__);
    iface_check(ctx, vm_map_locked(&map), "vm_map_lock did not acquire map");
    (ctx->imports->vm_map_unlock_)(&map, __FILE__, __LINE__);
    iface_check(ctx, !vm_map_locked(&map), "vm_map_unlock left map locked");
    iface_check(ctx, map.nentries == 0 && map.size == 0,
        "map locking modified empty private map");
    sx_destroy(&map.lock);
    mtx_destroy(&map.system_mtx);
    return (0);
}

static int
ib_vmref(struct iface_context *ctx)
{
    struct vmspace *vm;
    u_int held_refs;

    vm = ctx->imports->vmspace_acquire_ref(ctx->td->td_proc);
    if (!iface_check(ctx, vm != NULL, "vmspace_acquire_ref failed"))
        return (0);
    iface_check(ctx, vm == ctx->td->td_proc->p_vmspace && vm->vm_refcnt >= 2,
        "vmspace reference is not live invoking process address space");
    held_refs = vm->vm_refcnt;
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) == 0)
        (void)ib_gate(ctx, IFACE_CASE_RUNNING);
    ctx->imports->vmspace_free(vm);
    /* The invoking process keeps its own reference: no freed-object read.
     * Concurrent external reference churn must not be mistaken for proof.
     */
    iface_check(ctx, ctx->td->td_proc->p_vmspace == vm &&
        vm->vm_refcnt == held_refs - 1,
        "vmspace_free did not drop exactly the acquired reference");
    return (0);
}

struct ib_wake {
    struct mtx lock;
    struct callout callout;
    void (*wake)(const void *);
    bool fired;
};

static void
ib_wake_callout(void *arg)
{
    struct ib_wake *w = arg;

    mtx_assert(&w->lock, MA_OWNED);
    w->fired = true;
    w->wake(w);
}

static int
ib_wakeup(struct iface_context *ctx, bool one)
{
    struct ib_wake w;
    uint64_t remaining, start;
    sbintime_t duration;
    int error;

    start = ib_now();
    if (start >= ctx->deadline_ns) {
        ib_error(ctx, ETIMEDOUT, 0, "deadline before wakeup fixture");
        return (0);
    }
    remaining = ctx->deadline_ns - start;
    duration = nstosbt(remaining);
    if (duration <= 2 * tick_sbt) {
        ib_error(ctx, ETIMEDOUT, 0, "insufficient deadline for wakeup fixture");
        return (0);
    }
    bzero(&w, sizeof(w));
    mtx_init(&w.lock, "iface wake", NULL, MTX_DEF);
    callout_init_mtx(&w.callout, &w.lock, 0);
    w.wake = one ? ctx->imports->wakeup_one : ctx->imports->wakeup;
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) != 0 ||
        ib_gate(ctx, IFACE_CASE_RUNNING) != 0) {
        callout_drain(&w.callout);
        mtx_destroy(&w.lock);
        return (0);
    }
    mtx_lock(&w.lock);
    callout_reset_sbt(&w.callout, tick_sbt, 0, ib_wake_callout, &w, 0);
    error = ctx->imports->_sleep(&w, &w.lock.lock_object, PWAIT | PCATCH,
        "ifwake", duration, 0, 0);
    ib_error(ctx, error, 0, "wakeup did not release interruptible waiter");
    iface_check(ctx, w.fired && mtx_owned(&w.lock),
        "wakeup did not fire with sleep interlock restored");
    callout_stop(&w.callout);
    mtx_unlock(&w.lock);
    /* The callback cannot sleep or retain a reference after returning. */
    callout_drain(&w.callout);
    mtx_destroy(&w.lock);
    iface_check(ctx, ib_now() <= ctx->deadline_ns, "wakeup exceeded deadline");
    return (0);
}

static int
ib_time(struct iface_context *ctx, const char *id)
{
    uint64_t start;
    int error, first;
    sbintime_t duration;

    if (strcmp(id, "kimports.nanotime") == 0) {
        IFACE_SHARED_TIME(ctx, nanotime, ctx->imports->nanotime, struct timespec);
        return (0);
    } else if (strcmp(id, "kimports.nanouptime") == 0) {
        IFACE_SHARED_TIME(ctx, nanouptime, ctx->imports->nanouptime, struct timespec);
        return (0);
    } else {
        start = ib_now();
        duration = 2 * tick_sbt;
        if (start >= ctx->deadline_ns ||
            sbttons(duration) >= ctx->deadline_ns - start) {
            ib_error(ctx, ETIMEDOUT, 0, "insufficient deadline for timer case");
            return (0);
        }
        first = *ctx->imports->ticks;
        error = ctx->imports->pause_sbt("ifpause", duration, 0, C_CATCH);
        ib_error(ctx, error, EWOULDBLOCK, "pause_sbt did not expire");
        IFACE_SHARED_WAIT_ELAPSED(ctx, ib_now() >= start + sbttons(duration));
        IFACE_SHARED_WAIT_BOUNDED(ctx, ib_now() <= ctx->deadline_ns);
        if (strcmp(id, "kimports.ticks") == 0) {
            iface_check(ctx, ctx->imports->ticks == &ticks,
                "ticks import does not address live native ticks");
            iface_check(ctx, (unsigned int)*ctx->imports->ticks -
                (unsigned int)first > 0, "live ticks did not advance");
        }
        return (0);
    }
}

#if __FreeBSD_version >= 1400000
#define IB_RCV_LOCK(so) SOCK_RECVBUF_LOCK(so)
#define IB_RCV_UNLOCK(so) SOCK_RECVBUF_UNLOCK(so)
#define IB_RCV_MTX(so) (&(so)->so_rcv_mtx)
#define IB_SND_LOCK(so) SOCK_SENDBUF_LOCK(so)
#define IB_SND_UNLOCK(so) SOCK_SENDBUF_UNLOCK(so)
#define IB_SND_MTX(so) (&(so)->so_snd_mtx)
#else
#define IB_RCV_LOCK(so) SOCKBUF_LOCK(&(so)->so_rcv)
#define IB_RCV_UNLOCK(so) SOCKBUF_UNLOCK(&(so)->so_rcv)
#define IB_RCV_MTX(so) SOCKBUF_MTX(&(so)->so_rcv)
#define IB_SND_LOCK(so) SOCKBUF_LOCK(&(so)->so_snd)
#define IB_SND_UNLOCK(so) SOCKBUF_UNLOCK(&(so)->so_snd)
#define IB_SND_MTX(so) SOCKBUF_MTX(&(so)->so_snd)
#endif

struct ib_upcall {
    struct socket *so;
    unsigned int called;
    bool correct;
    bool listener;
};

static int
ib_upcall(void *socket, void *arg, int waitflag)
{
    struct ib_upcall *u = arg;

    u->called++;
    u->correct &= socket == u->so && waitflag == M_NOWAIT;
    if (u->listener)
        u->correct &= mtx_owned(SOCK_MTX(u->so)) != 0;
    return (SU_OK);
}

/*
 * The socket-lock contract of the loader's soupcall_set / soupcall_clear / solisten_upcall_set thunks: the KPI functions require their CALLER to hold the socket-buffer lock
 * (listener: the listener lock; 14.x SOCK_RECVBUF_LOCK / SOCK_SENDBUF_LOCK / SOLISTEN_LOCK, 11.x SOCKBUF_LOCK on so_rcv / so_snd), the core never holds one, so the thunk takes it.  Proven
 * without relying on an INVARIANTS assertion: the test thread HOLDS the lock the thunk needs, a second thread calls the import, and the registration must not happen while the lock is held
 * (the call blocks on the native mutex) and must complete once it is released; with the OTHER buffer's lock held the call must not block (the thunk takes exactly its own lock).
 */
enum { IBL_SET_RCV, IBL_SET_SND, IBL_CLEAR_RCV, IBL_CLEAR_SND, IBL_LISTEN_SET, IBL_LISTEN_CLEAR };
enum { IBL_LK_RCV, IBL_LK_SND, IBL_LK_LISTEN };

struct ib_lockwit {
    const struct lkl_kimports *i;
    struct socket *so;
    struct ib_upcall *up;
    int op;
    volatile int started, done;
};

static void
ib_lockwit_main(void *arg)
{
    struct ib_lockwit *h = arg;

    h->started = 1;
    switch (h->op) {
    case IBL_SET_RCV:
        h->i->soupcall_set(h->so, SO_RCV, ib_upcall, h->up);
        break;
    case IBL_SET_SND:
        h->i->soupcall_set(h->so, SO_SND, ib_upcall, h->up);
        break;
    case IBL_CLEAR_RCV:
        h->i->soupcall_clear(h->so, SO_RCV);
        break;
    case IBL_CLEAR_SND:
        h->i->soupcall_clear(h->so, SO_SND);
        break;
    case IBL_LISTEN_SET:
        h->i->solisten_upcall_set(h->so, ib_upcall, h->up);
        break;
    case IBL_LISTEN_CLEAR:
        h->i->solisten_upcall_set(h->so, NULL, NULL);
        break;
    }
    h->done = 1;
    kthread_exit();
}

static void
ib_lk(struct socket *so, int which, bool lock)
{
    if (which == IBL_LK_RCV) {
        if (lock)
            IB_RCV_LOCK(so);
        else
            IB_RCV_UNLOCK(so);
    } else if (which == IBL_LK_SND) {
        if (lock)
            IB_SND_LOCK(so);
        else
            IB_SND_UNLOCK(so);
    } else {
#if __FreeBSD_version >= 1400000
        if (lock)
            SOLISTEN_LOCK(so);
        else
            SOLISTEN_UNLOCK(so);
#else
        if (lock)
            IB_RCV_LOCK(so);
        else
            IB_RCV_UNLOCK(so);
#endif
    }
}

/* Is our upcall registered where `op` registers it? (read with the relevant lock held by the caller) */
static bool
ib_registered(struct socket *so, int op)
{
    typedef int (*upfn)(struct socket *, void *, int);

    if (op == IBL_SET_SND || op == IBL_CLEAR_SND)
        return (so->so_snd.sb_upcall == (upfn)ib_upcall && (so->so_snd.sb_flags & SB_UPCALL) != 0);
#if __FreeBSD_version >= 1400000
    if (op == IBL_LISTEN_SET || op == IBL_LISTEN_CLEAR)
        return (so->sol_upcall == (upfn)ib_upcall);
#endif
    /* 11.x registers the listener upcall on the receive buffer, like a plain receive upcall. */
    return (so->so_rcv.sb_upcall == (upfn)ib_upcall && (so->so_rcv.sb_flags & SB_UPCALL) != 0);
}

static void
ib_lockwit(struct iface_context *ctx, struct socket *so, struct ib_upcall *up, int op, int hold, const char *why)
{
    struct ib_lockwit h;
    struct thread *newtd = NULL;
    int need, k, error;
    bool clear, held_started, held_done, held_registered;

    need = (op == IBL_SET_SND || op == IBL_CLEAR_SND) ? IBL_LK_SND : (op == IBL_LISTEN_SET || op == IBL_LISTEN_CLEAR) ? IBL_LK_LISTEN : IBL_LK_RCV;
    clear = op == IBL_CLEAR_RCV || op == IBL_CLEAR_SND || op == IBL_LISTEN_CLEAR;
    bzero(&h, sizeof(h));
    h.i = ctx->imports;
    h.so = so;
    h.up = up;
    h.op = op;
    ib_lk(so, hold, true);
    error = kthread_add(ib_lockwit_main, &h, curproc, &newtd, 0, 0, "ifsol");
    if (error != 0) {
        ib_lk(so, hold, false);
        ib_error(ctx, error, 0, "start the lock-witness thread");
        return;
    }
    /* Busy-wait (a default mutex is held: no sleeping) until the thread is inside the import, then give it time to take or block on the lock. */
    for (k = 0; k < 2000 && !h.started; k++)
        DELAY(1000);
    for (k = 0; k < 100 && !h.done; k++)
        DELAY(1000);
    held_started = h.started != 0;
    held_done = h.done != 0;
    held_registered = ib_registered(so, op);
    ib_lk(so, hold, false);
    for (k = 0; k < 600 && !h.done; k++)
        pause_sbt("ifsol", 5 * SBT_1MS, 0, 0);
    pause_sbt("ifsol", 50 * SBT_1MS, 0, 0);
    iface_check(ctx, held_started && h.done, why);
    if (hold == need) {
        /* The import needs the lock the test holds: it must be blocked on it, the registration unchanged. */
        iface_check(ctx, !held_done && held_registered == clear,
            "the thunk did not wait for the socket lock the test held: it changed the upcall (or finished) without taking its lock");
    } else {
        iface_check(ctx, held_done, "the thunk blocked on a lock that is not its own (the wrong socket-buffer lock)");
    }
    ib_lk(so, need, true);
    iface_check(ctx, ib_registered(so, op) == !clear, "after the lock was released the import must have completed its registration change");
    ib_lk(so, need, false);
}

/* All six combinations on a datagram socket's two buffers, and the cross-lock cases. */
static void
ib_lock_proof_buffers(struct iface_context *ctx, struct socket *so, struct ib_upcall *up)
{
    /* The lock macros and members the thunks and this test use: each lock is the one it names, taken and released by its macro. */
#if __FreeBSD_version >= 1400000
    iface_check(ctx, so->so_rcv.sb_mtx == &so->so_rcv_mtx && so->so_snd.sb_mtx == &so->so_snd_mtx,
        "the sockbuf sb_mtx pointers do not address so_rcv_mtx / so_snd_mtx");
#endif
    SOCKBUF_LOCK(&so->so_rcv);
    iface_check(ctx, mtx_owned(IB_RCV_MTX(so)) && !mtx_owned(IB_SND_MTX(so)), "SOCKBUF_LOCK(&so_rcv) did not take exactly the receive-buffer lock");
    SOCKBUF_UNLOCK(&so->so_rcv);
    SOCKBUF_LOCK(&so->so_snd);
    iface_check(ctx, mtx_owned(IB_SND_MTX(so)) && !mtx_owned(IB_RCV_MTX(so)), "SOCKBUF_LOCK(&so_snd) did not take exactly the send-buffer lock");
    SOCKBUF_UNLOCK(&so->so_snd);
    IB_RCV_LOCK(so);
    iface_check(ctx, mtx_owned(IB_RCV_MTX(so)) && !mtx_owned(IB_SND_MTX(so)), "the receive-buffer lock macro did not take exactly the receive-buffer lock");
    IB_RCV_UNLOCK(so);
    IB_SND_LOCK(so);
    iface_check(ctx, mtx_owned(IB_SND_MTX(so)) && !mtx_owned(IB_RCV_MTX(so)), "the send-buffer lock macro did not take exactly the send-buffer lock");
    IB_SND_UNLOCK(so);
    ib_lockwit(ctx, so, up, IBL_SET_RCV, IBL_LK_RCV, "soupcall_set(SO_RCV) under the receive lock");
    ib_lockwit(ctx, so, up, IBL_CLEAR_RCV, IBL_LK_RCV, "soupcall_clear(SO_RCV) under the receive lock");
    ib_lockwit(ctx, so, up, IBL_SET_SND, IBL_LK_SND, "soupcall_set(SO_SND) under the send lock");
    ib_lockwit(ctx, so, up, IBL_CLEAR_SND, IBL_LK_SND, "soupcall_clear(SO_SND) under the send lock");
    ib_lockwit(ctx, so, up, IBL_SET_RCV, IBL_LK_SND, "soupcall_set(SO_RCV) with the send lock held");
    ib_lockwit(ctx, so, up, IBL_CLEAR_RCV, IBL_LK_SND, "soupcall_clear(SO_RCV) with the send lock held");
    ib_lockwit(ctx, so, up, IBL_SET_SND, IBL_LK_RCV, "soupcall_set(SO_SND) with the receive lock held");
    ib_lockwit(ctx, so, up, IBL_CLEAR_SND, IBL_LK_RCV, "soupcall_clear(SO_SND) with the receive lock held");
}

static void
ib_lock_proof_listener(struct iface_context *ctx, struct socket *so, struct ib_upcall *up)
{
    iface_check(ctx, (so->so_options & SO_ACCEPTCONN) != 0, "the listener fixture is not a listening socket (so_options)");
#if __FreeBSD_version >= 1400000
    SOLISTEN_LOCK(so);
    iface_check(ctx, mtx_owned(&so->so_lock), "SOLISTEN_LOCK did not take so_lock");
    SOLISTEN_UNLOCK(so);
    iface_check(ctx, !mtx_owned(&so->so_lock), "SOLISTEN_UNLOCK left so_lock held");
#endif
    ib_lockwit(ctx, so, up, IBL_LISTEN_SET, IBL_LK_LISTEN, "solisten_upcall_set under the listener lock");
    ib_lockwit(ctx, so, up, IBL_LISTEN_CLEAR, IBL_LK_LISTEN, "solisten_upcall_set(NULL) under the listener lock");
}

static int
ib_receive(struct iface_context *ctx)
{
    static const char payload[] = "iface native datagram";
    struct socket *so;
    struct mbuf *m;
    struct sockaddr_in from;
    struct ib_upcall up;
    struct iovec iov;
    struct uio uio;
    char bytes[sizeof(payload)];
    int error, flags, events;

    error = socreate(AF_INET, &so, SOCK_DGRAM, IPPROTO_UDP,
        ctx->td->td_ucred, ctx->td);
    if (!ib_error(ctx, error, 0, "UDP socket fixture creation failed"))
        return (0);
    up.so = so;
    up.called = 0;
    up.correct = true;
    up.listener = false;
    /* The thunk takes the receive-buffer lock itself: it is called with NO socket lock held and returns with none held. */
    ctx->imports->soupcall_set(so, SO_RCV, ib_upcall, &up);
    iface_check(ctx, !mtx_owned(IB_RCV_MTX(so)), "soupcall_set returned with the receive-buffer lock held");
    IB_RCV_LOCK(so);
    iface_check(ctx, so->so_rcv.sb_upcallarg == &up &&
        (so->so_rcv.sb_flags & SB_UPCALL) != 0 &&
        so->so_rcv.sb_upcall == (int (*)(struct socket *, void *, int))ib_upcall,
        "soupcall_set did not register callback and argument");
    IB_RCV_UNLOCK(so);
    /* Socket and registered upcall are live; no socket-buffer lock is held. */
    if (ib_gate(ctx, IFACE_CASE_FIXTURE) != 0)
        goto out;
    m = m_gethdr(M_NOWAIT, MT_DATA);
    if (m == NULL) {
        ctx->result->observed_errno = ENOBUFS;
        iface_check(ctx, false, "receive mbuf fixture allocation failed");
        goto out;
    }
    bcopy(payload, mtod(m, void *), sizeof(payload));
    m->m_len = sizeof(payload);
    m->m_pkthdr.len = sizeof(payload);
    bzero(&from, sizeof(from));
    from.sin_len = sizeof(from);
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (ib_gate(ctx, IFACE_CASE_RUNNING) != 0) {
        m_freem(m);
        goto out;
    }
    IB_RCV_LOCK(so);
    /* The real UDP input path uses the same socket-buffer insertion primitive.
     * No network traffic, routing, port allocation, or external peer is needed.
     */
    error = sbappendaddr_locked(&so->so_rcv, (struct sockaddr *)&from, m, NULL);
    if (error == 0) {
        IB_RCV_UNLOCK(so);
        m_freem(m);
        ctx->result->observed_errno = ENOBUFS;
        iface_check(ctx, false, "receive socket-buffer insertion failed");
        goto out;
    }
    sorwakeup_locked(so); /* releases receive lock after invoking the upcall */
    iface_check(ctx, up.called == 1 && up.correct,
        "native receive wakeup did not invoke registered upcall correctly");
    /* Readable data prevents sopoll from registering a persistent selrecord. */
    events = ctx->imports->sopoll(so, POLLIN | POLLRDNORM,
        ctx->td->td_ucred, ctx->td);
    iface_check(ctx, (events & (POLLIN | POLLRDNORM)) == (POLLIN | POLLRDNORM),
        "sopoll did not report queued native datagram readable");
    bzero(&uio, sizeof(uio));
    bzero(bytes, sizeof(bytes));
    iov.iov_base = bytes;
    iov.iov_len = sizeof(bytes);
    uio.uio_iov = &iov;
    uio.uio_iovcnt = 1;
    uio.uio_resid = sizeof(bytes);
    uio.uio_segflg = UIO_SYSSPACE;
    uio.uio_rw = UIO_READ;
    uio.uio_td = ctx->td;
    flags = MSG_DONTWAIT;
    error = ctx->imports->soreceive(so, NULL, &uio, NULL, NULL, &flags);
    ib_error(ctx, error, 0, "soreceive failed for queued datagram");
    IFACE_SHARED_UIO_TRANSFER(ctx, uio.uio_resid,
        memcmp(bytes, payload, sizeof(payload)) == 0);
    iov.iov_base = bytes;
    iov.iov_len = sizeof(bytes);
    uio.uio_iov = &iov;
    uio.uio_iovcnt = 1;
    uio.uio_resid = sizeof(bytes);
    uio.uio_offset = 0;
    flags = MSG_DONTWAIT;
    error = ctx->imports->soreceive(so, NULL, &uio, NULL, NULL, &flags);
    ib_error(ctx, error, EWOULDBLOCK,
        "empty nonblocking soreceive did not return EWOULDBLOCK");
    IFACE_SHARED_UIO_EMPTY(ctx, uio.uio_resid, sizeof(bytes));
out:
    ctx->imports->soupcall_clear(so, SO_RCV);
    iface_check(ctx, !mtx_owned(IB_RCV_MTX(so)), "soupcall_clear returned with the receive-buffer lock held");
    IB_RCV_LOCK(so);
    iface_check(ctx, so->so_rcv.sb_upcall == NULL &&
        so->so_rcv.sb_upcallarg == NULL &&
        (so->so_rcv.sb_flags & SB_UPCALL) == 0,
        "soupcall_clear retained callback state");
    IB_RCV_UNLOCK(so);
    ib_lock_proof_buffers(ctx, so, &up);
    error = soclose(so);
    iface_check(ctx, error == 0, "UDP fixture close failed");
    return (0);
}

static int
ib_listener(struct iface_context *ctx)
{
    struct socket *so;
    struct sockaddr_in address;
    struct ib_upcall up;
    int error, stop;

    error = socreate(AF_INET, &so, SOCK_STREAM, IPPROTO_TCP,
        ctx->td->td_ucred, ctx->td);
    if (!ib_error(ctx, error, 0, "listener fixture creation failed"))
        return (0);
    bzero(&address, sizeof(address));
    address.sin_len = sizeof(address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    error = sobind(so, (struct sockaddr *)&address, ctx->td);
    if (!ib_error(ctx, error, 0, "listener loopback bind failed"))
        goto out;
    error = solisten(so, 1, ctx->td);
    if (!ib_error(ctx, error, 0, "listener transition failed"))
        goto out;
    up.so = so;
    up.called = 0;
    up.correct = true;
    up.listener = true;
#if __FreeBSD_version >= 1400000
    ctx->imports->solisten_upcall_set(so, ib_upcall, &up);
    iface_check(ctx, !mtx_owned(&so->so_lock), "solisten_upcall_set returned with the listener lock held");
    SOLISTEN_LOCK(so);
    iface_check(ctx, so->sol_upcallarg == &up &&
        so->sol_upcall == (int (*)(struct socket *, void *, int))ib_upcall,
        "listener upcall registration did not update native listener");
    SOLISTEN_UNLOCK(so);
    /* Listening socket and registered upcall stay live across the gates. */
    stop = ib_gate(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ib_gate(ctx, IFACE_CASE_RUNNING);
    if (stop == 0) {
        /* Use the native notification path, never call the callback directly.
         * It delivers synchronously under the listener lock and unlocks it. */
        SOLISTEN_LOCK(so);
        solisten_wakeup(so);
        iface_check(ctx, up.called == 1 && up.correct,
            "native listener wake did not invoke the locked M_NOWAIT callback");
    }
    ctx->imports->solisten_upcall_set(so, NULL, NULL);
    iface_check(ctx, !mtx_owned(&so->so_lock), "solisten_upcall_set(NULL) returned with the listener lock held");
    SOLISTEN_LOCK(so);
    iface_check(ctx, so->sol_upcall == NULL && so->sol_upcallarg == NULL,
        "listener upcall clear retained native callback");
    SOLISTEN_UNLOCK(so);
    SOLISTEN_LOCK(so);
    solisten_wakeup(so);
    iface_check(ctx, up.called == (stop == 0 ? 1U : 0U),
        "cleared listener callback ran on a subsequent native wake");
#else
    ctx->imports->solisten_upcall_set(so, ib_upcall, &up);
    iface_check(ctx, !mtx_owned(IB_RCV_MTX(so)), "solisten_upcall_set returned with the receive-buffer lock held");
    IB_RCV_LOCK(so);
    iface_check(ctx, so->so_rcv.sb_upcallarg == &up &&
        (so->so_rcv.sb_flags & SB_UPCALL) != 0 &&
        so->so_rcv.sb_upcall == (int (*)(struct socket *, void *, int))ib_upcall,
        "listener thunk did not register native receive upcall");
    IB_RCV_UNLOCK(so);
    /* Listening socket and registered upcall stay live across the gates. */
    stop = ib_gate(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ib_gate(ctx, IFACE_CASE_RUNNING);
    if (stop == 0) {
        IB_RCV_LOCK(so);
        sorwakeup_locked(so);
        iface_check(ctx, up.called == 1 && up.correct,
            "native listener receive wake did not invoke its locked callback");
    }
    ctx->imports->solisten_upcall_set(so, NULL, NULL);
    iface_check(ctx, !mtx_owned(IB_RCV_MTX(so)), "solisten_upcall_set(NULL) returned with the receive-buffer lock held");
    IB_RCV_LOCK(so);
    iface_check(ctx, so->so_rcv.sb_upcall == NULL &&
        so->so_rcv.sb_upcallarg == NULL &&
        (so->so_rcv.sb_flags & SB_UPCALL) == 0,
        "listener thunk did not clear native receive upcall");
    IB_RCV_UNLOCK(so);
    IB_RCV_LOCK(so);
    sorwakeup_locked(so);
    iface_check(ctx, up.called == (stop == 0 ? 1U : 0U),
        "cleared listener receive callback ran on a subsequent wake");
#endif
    ib_lock_proof_listener(ctx, so, &up);
out:
    error = soclose(so);
    iface_check(ctx, error == 0, "listener fixture close failed");
    return (0);
}

/* The supervisor owns this stopped real child's complete lifetime.  Its
 * inherited references are released and reacquired while the source thread
 * retains its own references; no detached-thread allocation is necessary.
 */
static int
ib_cow_stopped(struct iface_context *ctx)
{
    struct thread *child = ctx->td;
    struct thread *source = curthread;
    struct plimit *limit = source->td_limit;
    int references;

    if (!iface_check(ctx, child != source &&
        child->td_ucred == source->td_ucred && child->td_limit == limit,
        "stopped child did not inherit supervisor COW references"))
        return (0);
    references = limit->pl_refcnt;
    ctx->imports->thread_cow_free(child);
    iface_check(ctx, limit->pl_refcnt == references - 1,
        "thread_cow_free did not release inherited limit reference");
    ctx->imports->thread_cow_get(child, source);
    iface_check(ctx, child->td_ucred == source->td_ucred &&
        child->td_limit == limit && child->td_cowgen == source->td_cowgen &&
        limit->pl_refcnt == references,
        "thread_cow_get did not restore inherited references and generation");
#if __FreeBSD_version >= 1400000
    iface_check(ctx, child->td_realucred == child->td_ucred,
        "thread_cow_get did not restore real credential");
#endif
    return (0);
}

static int
ib_tidhash_stopped(struct iface_context *ctx)
{
    struct thread *found;
    struct proc *p = ctx->td->td_proc;
    lwpid_t tid = ctx->td->td_tid;

    tidhash_remove(ctx->td);
    found = tdfind(tid, p->p_pid);
    iface_check(ctx, found == NULL, "removed child remained in native TID hash");
    if (found != NULL)
        PROC_UNLOCK(found->td_proc);
    ctx->imports->tidhash_add(ctx->td);
    found = tdfind(tid, p->p_pid);
    iface_check(ctx, found == ctx->td,
        "tidhash_add did not restore lookup of actual child");
    if (found != NULL)
        PROC_UNLOCK(found->td_proc);
    return (0);
}

static int
ib_signal_child(struct iface_context *ctx)
{
    struct thread *td = ctx->td;
    struct proc *p = td->td_proc;
    struct sigaction action, oldaction;
    sigset_t mask, oldmask;
    int error;

    bzero(&action, sizeof(action));
    action.sa_handler = SIG_DFL;
    SIGEMPTYSET(action.sa_mask);
    error = ctx->imports->kern_sigaction(td, SIGUSR1, &action, &oldaction, 0);
    if (!ib_error(ctx, error, 0, "isolated signal disposition setup failed"))
        return (0);
    SIGEMPTYSET(mask);
    SIGADDSET(mask, SIGUSR1);
    error = kern_sigprocmask(td, SIG_BLOCK, &mask, &oldmask, 0);
    if (!ib_error(ctx, error, 0, "isolated signal masking failed"))
        goto restore_action;
    PROC_LOCK(p);
    if (iface_check(ctx, !SIGISMEMBER(td->td_sigqueue.sq_signals, SIGUSR1),
        "isolated child already had pending test signal")) {
        ctx->imports->tdsignal(td, SIGUSR1);
        iface_check(ctx, SIGISMEMBER(td->td_sigqueue.sq_signals, SIGUSR1),
            "tdsignal did not queue blocked signal on actual target thread");
        sigqueue_delete(&td->td_sigqueue, SIGUSR1);
        iface_check(ctx, !SIGISMEMBER(td->td_sigqueue.sq_signals, SIGUSR1),
            "isolated signal queue cleanup failed");
    }
    PROC_UNLOCK(p);
    error = kern_sigprocmask(td, SIG_SETMASK, &oldmask, NULL, 0);
    ib_error(ctx, error, 0, "isolated signal mask restoration failed");
restore_action:
    error = ctx->imports->kern_sigaction(td, SIGUSR1, &oldaction, NULL, 0);
    ib_error(ctx, error, 0, "isolated signal disposition restoration failed");
    return (0);
}

static int
ib_receive_owned(struct iface_context *ctx)
{
    return (ib_scoped(ctx, ib_receive));
}

static int
ib_listener_owned(struct iface_context *ctx)
{
    return (ib_scoped(ctx, ib_listener));
}

static int
ib_cow_scoped(struct iface_context *ctx)
{
    return (ib_scoped(ctx, ib_cow_stopped));
}

static int
ib_tidhash_scoped(struct iface_context *ctx)
{
    return (ib_scoped(ctx, ib_tidhash_stopped));
}

static int
ib_signal_scoped(struct iface_context *ctx)
{
    return (ib_scoped(ctx, ib_signal_child));
}

int
iface_run_import_b(const char *id, struct iface_context *ctx)
{
#define IS(name) (strcmp(id, "kimports." #name) == 0)
    /* Keep the ownership boundary explicit: every ID here executes a real
     * case, and lifecycle/VM IDs are routed centrally, never handled here.
     */
    if (strncmp(id, "kimports.", sizeof("kimports.") - 1) != 0 ||
        strcmp(id, "kimports.kproc_kthread_add") <= 0)
        return (ENOENT);
    if (IS(mtx_init) || IS(mtx_destroy_) || IS(mtx_lock_flags_) ||
        IS(mtx_unlock_flags_))
        return (ib_mutex(ctx));
    if (IS(sx_init_flags) || IS(sx_destroy) || IS(sx_slock_) ||
        IS(sx_sunlock_) || IS(sx_xlock_) || IS(sx_xunlock_))
        return (ib_sx(ctx));
    if (IS(thread_lock_flags_) || IS(mtx_unlock_spin_flags_))
        return (ib_thread_lock(ctx));
    if (IS(m_lkl) || IS(malloc))
        return (ib_malloc(ctx));
    if (IS(m_freem))
        return (ib_mbuf(ctx));
    if (IS(kva_alloc) || IS(kva_free) || IS(pmap_enter) || IS(pmap_remove) ||
        IS(pmap_protect) || IS(pmap_qenter) || IS(pmap_qremove))
        return (ib_mapping(ctx, id));
    if (IS(vm_map_lock_) || IS(vm_map_unlock_))
        return (ib_map_lock(ctx));
    if (IS(vmspace_acquire_ref) || IS(vmspace_free))
        return (ib_vmref(ctx));
    if (IS(nanotime) || IS(nanouptime) || IS(pause_sbt) || IS(ticks))
        return (ib_time(ctx, id));
    if (IS(mp_ncpus)) {
        iface_check(ctx, ctx->imports->mp_ncpus == &mp_ncpus &&
            *ctx->imports->mp_ncpus > 0 && *ctx->imports->mp_ncpus <= MAXCPU,
            "mp_ncpus is not the live native configured CPU count");
        return (0);
    }
    if (IS(wakeup) || IS(wakeup_one))
        return (ib_wakeup(ctx, IS(wakeup_one)));
    /* socreate/soclose can sleep without a deadline: supervisor-owned. */
    if (IS(sopoll) || IS(soreceive) || IS(soupcall_set) || IS(soupcall_clear))
        return (iface_isolation_run_owned(ctx, ib_receive_owned));
    if (IS(solisten_upcall_set))
        return (iface_isolation_run_owned(ctx, ib_listener_owned));
    if (IS(printf)) {
#if LKL_CORE_TEST
        int written;

        if (!iface_check(ctx, ctx->imports->printf != NULL,
            "LKL_CORE_TEST table did not bind printf"))
            return (0);
        written = ctx->imports->printf("%s", "");
        IFACE_SHARED_PRINTF_EMPTY(ctx, written);
#else
        /* The production table must never bind a printing import. */
        iface_check(ctx, ctx->imports->printf == NULL,
            "production table binds printf; kernel paths must never print");
#endif
        return (0);
    }
    if (IS(thread_cow_get) || IS(thread_cow_free))
        return (iface_isolation_run_stopped(ctx, ib_cow_scoped, NULL));
    if (IS(tidhash_add))
        return (iface_isolation_run_stopped(ctx, ib_tidhash_scoped, NULL));
    if (IS(tdsignal))
        return (iface_isolation_run_child(ctx, ib_signal_scoped));
#undef IS
    return (ENOENT);
}
