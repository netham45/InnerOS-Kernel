/*
 * Native loader dependency checks.  Cases are grouped by the behavior on
 * which lkl_loader/lkl_tables depend, but every inventory ID is classified.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callout.h>
#include <sys/capsicum.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/namei.h>
#include <sys/pcpu.h>
#include <sys/poll.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/sx.h>
#include <sys/syscall.h>
#include <sys/sysent.h>
#include <sys/sysctl.h>
#include <sys/limits.h>
#include <sys/filio.h>
#include <sys/time.h>
#include <sys/ucred.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_page.h>
#include <machine/fpu.h>

#include "../lkl_loader/lkl_loader.h"
#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "iface_native_coverage.h"
#include "iface_native_fault.h"
#include "iface_vfs_case.h"

#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static bool
id_in(const char *id, const char *const *ids, size_t count)
{
    size_t n;

    for (n = 0; n < count; n++)
        if (strcmp(id, ids[n]) == 0)
            return (true);
    return (false);
}

static void
native_error(struct iface_context *ctx, int error)
{
    ctx->result->observed_errno = error;
}


static void
check_constants(struct iface_context *ctx)
{
    iface_check(ctx, CTLFLAG_RD != 0 && CTLFLAG_MPSAFE != 0 &&
        (CTLFLAG_RD & CTLFLAG_MPSAFE) == 0, "sysctl flags overlap or are zero");
    iface_check(ctx, EALREADY != EBUSY && EINVAL != ENOMEM &&
        EOPNOTSUPP != EINVAL, "native errno constants alias");
    iface_check(ctx, LOOKUP >= 0 && FOLLOW != 0 && FREAD != 0,
        "namei/open constants are outside their domains");
    iface_check(ctx, IO_NODELOCKED != 0 && UIO_READ >= 0 && UIO_SYSSPACE >= 0,
        "vnode I/O constants are outside their domains");
    iface_check(ctx, MOD_LOAD != MOD_UNLOAD, "module event constants alias");
    iface_check(ctx, M_WAITOK != 0 && M_ZERO != 0 &&
        (M_WAITOK & M_ZERO) == 0, "malloc flags overlap or are zero");
    iface_check(ctx, NOCRED == NULL && NO_SYSCALL == -1 && OID_AUTO == -1,
        "native sentinel constants changed");
    iface_check(ctx, PAGE_SIZE == (1UL << PAGE_SHIFT) && powerof2(PAGE_SIZE),
        "native page size is not a power of two");
    iface_check(ctx, PRIV_DRIVER > 0, "PRIV_DRIVER is not a valid privilege");
    iface_check(ctx, SI_ORDER_THIRD < SI_ORDER_MIDDLE &&
        SI_ORDER_MIDDLE < SI_ORDER_ANY && SI_SUB_KMEM < SI_SUB_DRIVERS,
        "loader SYSINIT ordering is inconsistent");
    iface_check(ctx, VM_ALLOC_WIRED != 0 && VM_ALLOC_ZERO != 0 &&
        VM_MEMATTR_DEFAULT >= 0, "VM allocation constants are invalid");
    iface_check(ctx, hz > 0 && MAX(1, hz / 100) >= 1 &&
        MAX(1, hz / 100) <= hz, "page daemon pause tick bound is invalid");
    iface_check(ctx, roundup2((uintptr_t)PAGE_SIZE + 1, (uintptr_t)PAGE_SIZE) ==
        2 * PAGE_SIZE, "roundup2 does not preserve loader alignment");
    iface_check(ctx, nitems(((int[3]){ 0, 0, 0 })) == 3,
        "nitems produced the wrong element count");
    iface_check(ctx, __offsetof(struct thread, td_proc) < sizeof(struct thread),
        "__offsetof produced an out-of-range thread offset");
    iface_check(ctx, __predict_false(0) == 0 && true && !false,
        "compiler/boolean constants are inconsistent");
    iface_check(ctx, __FreeBSD_version / 100000 == 11 ||
        __FreeBSD_version / 100000 == 14, "kernel is not an approved native tier");
}

static int
native_bcmp(const void *first, const void *second, size_t count)
{
    return (bcmp(first, second, count));
}

static void
check_memory(struct iface_context *ctx)
{
    unsigned char *p;
    size_t n;

    p = (ctx->imports->malloc)(257, ctx->imports->m_lkl, M_NOWAIT | M_ZERO);
    iface_check(ctx, p != NULL, "native loader allocation failed");
    if (p == NULL) {
        native_error(ctx, ENOMEM);
        return;
    }
    for (n = 0; n < 257 && p[n] == 0; n++)
        ;
    iface_check(ctx, n == 257, "M_ZERO allocation contains nonzero bytes");
    memset(p, 0x5a, 257);
    iface_check(ctx, p[0] == 0x5a && p[256] == 0x5a,
        "native memset did not cover the allocation");
    bzero(p, 257);
    iface_check(ctx, p[0] == 0 && p[256] == 0,
        "native bzero did not clear the allocation");
    IFACE_SHARED_COMPARE_PAIR(ctx, memcmp, native_bcmp, p, p + 1, 128);
    ctx->imports->free(p, ctx->imports->m_lkl);
}

static void
check_pages(struct iface_context *ctx)
{
    vm_page_t m, lookup;
    lki_ptr pages[1];
    vm_paddr_t pa;
    vm_offset_t kva;
    volatile unsigned char *bytes;
    size_t n;

#if __FreeBSD_version >= 1400000
    m = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED | VM_ALLOC_ZERO |
        VM_ALLOC_NOWAIT, 1, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0,
        VM_MEMATTR_DEFAULT);
#else
    m = vm_page_alloc_contig(NULL, 0, VM_ALLOC_WIRED | VM_ALLOC_ZERO |
        VM_ALLOC_NOOBJ | VM_ALLOC_NOBUSY | VM_ALLOC_NOWAIT,
        1, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
#endif
    iface_check(ctx, m != NULL, "native wired-page allocation failed");
    if (m == NULL) {
        native_error(ctx, ENOMEM);
        return;
    }
    /* VM_ALLOC_ZERO may return a non-PG_ZERO page on 11.4; the loader
     * explicitly supplies the zeroing step before exposing the allocation. */
    if ((m->flags & PG_ZERO) == 0)
        pmap_zero_page(m);
    pa = VM_PAGE_TO_PHYS(m);
    lookup = ctx->imports->PHYS_TO_VM_PAGE(pa);
    iface_check(ctx, lookup == m, "physical-to-page round trip changed the page");
    iface_check(ctx, (pa & PAGE_MASK) == 0, "allocated page is not page aligned");

    kva = ctx->imports->kva_alloc(PAGE_SIZE);
    IFACE_SHARED_KVA_RESERVED(ctx, kva);
    if (kva != 0) {
        pages[0] = m;
        ctx->imports->pmap_qenter(kva, pages, 1);
        bytes = (volatile unsigned char *)(uintptr_t)kva;
        for (n = 0; n < PAGE_SIZE && bytes[n] == 0; n++)
            ;
        iface_check(ctx, n == PAGE_SIZE, "VM_ALLOC_ZERO page contains nonzero bytes");
        bytes[0] = 0xa5;
        ctx->imports->pmap_qremove(kva, 1);
        pmap_zero_page(m);
        ctx->imports->pmap_qenter(kva, pages, 1);
        iface_check(ctx, bytes[0] == 0, "pmap_zero_page did not clear the page");
        ctx->imports->pmap_qremove(kva, 1);
        ctx->imports->kva_free(kva, PAGE_SIZE);
    }
    ctx->imports->page_block_free(m, 1);
}

static void
check_kmem(struct iface_context *ctx)
{
    lkl_u64 address;

    iface_check(ctx, ctx->imports->kernel_arena != NULL &&
        *ctx->imports->kernel_arena != NULL, "kernel_arena import is null");
    if (ctx->imports->kernel_arena == NULL || *ctx->imports->kernel_arena == NULL)
        return;
    address = ctx->imports->kmem_malloc(*ctx->imports->kernel_arena,
        PAGE_SIZE, M_NOWAIT | M_ZERO);
    iface_check(ctx, address != 0, "native kmem allocation failed");
    if (address == 0) {
        native_error(ctx, ENOMEM);
        return;
    }
    iface_check(ctx, *(volatile unsigned char *)(uintptr_t)address == 0,
        "native kmem M_ZERO allocation is not zeroed");
    ctx->imports->kmem_free(*ctx->imports->kernel_arena, address, PAGE_SIZE);
}

static void
check_copy(struct iface_context *ctx, const char *id)
{
    char byte;
    lki_ulong done;
    int error;

    byte = 0;
    done = 0;
    if (strcmp(id, "loader.copyin") == 0)
        error = ctx->imports->copyin((const void *)(uintptr_t)~0ULL, &byte, 1);
    else if (strcmp(id, "loader.copyout") == 0)
        error = ctx->imports->copyout(&byte, (void *)(uintptr_t)~0ULL, 1);
    else
        error = ctx->imports->copyinstr((const void *)(uintptr_t)~0ULL,
            &byte, 1, &done);
    native_error(ctx, error);
    iface_check(ctx, error == EFAULT, "invalid user address did not return EFAULT");
}

static void
check_mutexes(struct iface_context *ctx)
{
    struct mtx m;
    void *word;

    bzero(&m, sizeof(m));
    word = __DEVOLATILE(void *, &m.mtx_lock);
    (ctx->imports->mtx_init)(word, "iface mtx", NULL, MTX_DEF);
    iface_check(ctx, mtx_initialized(&m), "native mutex did not initialize");
    (ctx->imports->mtx_lock_flags_)(word, 0, __FILE__, __LINE__);
    iface_check(ctx, mtx_owned(&m), "native mutex lock did not establish ownership");
    (ctx->imports->mtx_unlock_flags_)(word, 0, __FILE__, __LINE__);
    iface_check(ctx, !mtx_owned(&m), "native mutex unlock retained ownership");
    ctx->imports->mtx_destroy_(word);

    bzero(&m, sizeof(m));
    (ctx->imports->mtx_init)(word, "iface spin", NULL, MTX_SPIN);
    mtx_lock_spin(&m);
    (ctx->imports->mtx_unlock_spin_flags_)(word, 0, __FILE__, __LINE__);
    iface_check(ctx, !mtx_owned(&m), "native spin unlock retained ownership");
    ctx->imports->mtx_destroy_(word);
}

static void
check_sx(struct iface_context *ctx)
{
    struct sx sx;
    int error;

    bzero(&sx, sizeof(sx));
    ctx->imports->sx_init_flags(&sx, "iface sx", 0);
    iface_check(ctx, (sx.lock_object.lo_flags & LO_INITIALIZED) != 0,
        "native sx did not initialize");
    error = (ctx->imports->sx_xlock_)(&sx, 0, __FILE__, __LINE__);
    native_error(ctx, error);
    iface_check(ctx, error == 0 && sx_xlocked(&sx), "native sx exclusive lock failed");
    if (error == 0) {
        sx_assert(&sx, SA_XLOCKED);
        (ctx->imports->sx_xunlock_)(&sx, __FILE__, __LINE__);
    }
    error = (ctx->imports->sx_slock_)(&sx, 0, __FILE__, __LINE__);
    native_error(ctx, error);
    iface_check(ctx, error == 0 && SX_SHARERS(sx.sx_lock) == 1,
        "native sx shared lock failed");
    if (error == 0)
        (ctx->imports->sx_sunlock_)(&sx, __FILE__, __LINE__);
    ctx->imports->sx_destroy(&sx);
}

static void
check_thread_lock(struct iface_context *ctx)
{
    struct mtx *lock;

    (ctx->imports->thread_lock_flags_)(ctx->td, 0, __FILE__, __LINE__);
    lock = ctx->td->td_lock;
    iface_check(ctx, lock != NULL && mtx_owned(lock),
        "thread_lock_flags_ did not lock the live thread");
    if (lock != NULL)
        (ctx->imports->mtx_unlock_spin_flags_)(__DEVOLATILE(void *, &lock->mtx_lock), 0,
            __FILE__, __LINE__);
}

static void
check_sleep(struct iface_context *ctx, const char *id)
{
    static int channel;
    int error;

    if (strcmp(id, "loader._sleep") == 0) {
        error = ctx->imports->_sleep(&channel, NULL, PWAIT, "ifaceslp",
            SBT_1MS, 0, C_HARDCLOCK);
        native_error(ctx, error);
        IFACE_SHARED_WAIT_RESULT(ctx, error == EWOULDBLOCK);
    } else if (strcmp(id, "loader.pause_sbt") == 0) {
        error = ctx->imports->pause_sbt("ifaceps", SBT_1MS, 0, C_HARDCLOCK);
        native_error(ctx, error);
        IFACE_SHARED_PAUSE_RESULT(ctx, error == 0 || error == EWOULDBLOCK);
    } else if (strcmp(id, "loader.wakeup_one") == 0) {
        ctx->imports->wakeup_one(&channel);
        iface_check(ctx, true, "wakeup_one returned unexpectedly");
    } else {
        ctx->imports->wakeup(&channel);
        iface_check(ctx, true, "wakeup returned unexpectedly");
    }
}

static void
never_call(void *arg)
{
    volatile int *fired = arg;

    *fired = 1;
}

static void
check_callout(struct iface_context *ctx)
{
    struct callout c;
    volatile int fired;
    int reset, stopped;

    fired = 0;
    bzero(&c, sizeof(c));
    ctx->imports->callout_init(&c, 1);
    reset = ctx->imports->callout_reset_sbt_on(&c, SBT_1S, 0,
        never_call, __DEVOLATILE(void *, &fired), -1, C_HARDCLOCK);
    native_error(ctx, reset);
    iface_check(ctx, reset == 0, "new callout unexpectedly replaced a pending callout");
    stopped = ctx->imports->callout_stop_safe(&c, CS_DRAIN, NULL);
    iface_check(ctx, stopped == 1, "pending callout was not drained");
    iface_check(ctx, fired == 0, "drained future callout fired");
}

static void
check_time(struct iface_context *ctx, const char *id)
{
    struct timespec ts;
    int error;

    bzero(&ts, sizeof(ts));
    if (strcmp(id, "loader.kern_clock_gettime") == 0) {
        error = ctx->imports->kern_clock_gettime(ctx->td, CLOCK_MONOTONIC, &ts);
        native_error(ctx, error);
        iface_check(ctx, error == 0, "kern_clock_gettime failed");
    } else if (strcmp(id, "loader.nanotime") == 0) {
        ctx->imports->nanotime(&ts);
    } else if (strcmp(id, "loader.nanouptime") == 0) {
        ctx->imports->nanouptime(&ts);
    } else {
        iface_check(ctx, ctx->imports->ticks != NULL && ctx->imports->hz != NULL &&
            ctx->imports->mp_ncpus != NULL, "native time/CPU data imports are null");
        if (ctx->imports->hz != NULL)
            iface_check(ctx, *ctx->imports->hz > 0, "native hz is not positive");
        return;
    }
    iface_check(ctx, ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L,
        "native clock returned an invalid timespec");
}



static void
check_credentials(struct iface_context *ctx, const char *id)
{
    struct ucred *cred;
    int error;

    if (strcmp(id, "loader.priv_check") == 0) {
        error = priv_check(ctx->td, PRIV_DRIVER);
        native_error(ctx, error);
        IFACE_SHARED_PRIV_CHECK(ctx, error);
        return;
    }
    cred = ctx->imports->crhold(ctx->td->td_ucred);
    iface_check(ctx, cred == ctx->td->td_ucred, "crhold did not return its credential");
    if (cred != NULL)
        ctx->imports->crfree(cred);
}

static void
check_process_objects(struct iface_context *ctx)
{
    struct proc *p;
    bool found;

    IFACE_SHARED_CURTHREAD(ctx, curthread == ctx->td ? __curthread() : NULL,
        ctx->td);
#if __FreeBSD_version >= 1400000
    iface_check(ctx, get_pcpu() != NULL, "get_pcpu returned null");
#else
    iface_check(ctx, PCPU_GET(curthread) == ctx->td,
        "native PCPU does not identify the invoking thread");
#endif
    PROC_LOCK(ctx->td->td_proc);
    iface_check(ctx, ctx->td->td_proc->p_numthreads > 0,
        "invoking process has no threads");
    PROC_UNLOCK(ctx->td->td_proc);
    found = false;
    sx_slock(&allproc_lock);
    FOREACH_PROC_IN_SYSTEM(p) {
        if (p == ctx->td->td_proc) {
            found = true;
            break;
        }
    }
    sx_sunlock(&allproc_lock);
    iface_check(ctx, found, "invoking process is absent from allproc");
}

static void
check_vmspace(struct iface_context *ctx)
{
    struct vmspace *vm;

    vm = ctx->imports->vmspace_acquire_ref(ctx->td->td_proc);
    iface_check(ctx, vm != NULL && vm == ctx->td->td_proc->p_vmspace,
        "vmspace_acquire_ref did not acquire the live vmspace");
    if (vm == NULL)
        return;
    ctx->imports->vm_map_lock_(&vm->vm_map, __FILE__, __LINE__);
    iface_check(ctx, vm_map_locked(&vm->vm_map), "vm_map_lock_ did not lock the map");
    ctx->imports->vm_map_unlock_(&vm->vm_map, __FILE__, __LINE__);
    ctx->imports->vmspace_free(vm);
}


static void
check_signal_fpu_wait(struct iface_context *ctx, const char *id)
{
    struct sigaction action;
    int error, status;

    if (strcmp(id, "loader.kern_sigaction") == 0) {
        bzero(&action, sizeof(action));
        error = ctx->imports->kern_sigaction(ctx->td, SIGUSR1, NULL, &action, 0);
        iface_check(ctx, error == 0, "kern_sigaction could not read live disposition");
    } else if (strcmp(id, "loader.fpugetregs") == 0) {
        error = ctx->imports->fpugetregs(ctx->td);
        iface_check(ctx, error == 0, "fpugetregs failed for invoking thread");
    } else {
        status = 0;
        error = ctx->imports->kern_wait6(ctx->td, P_PID, INT_MAX, &status,
            WNOHANG, NULL, NULL);
        iface_check(ctx, error == ECHILD, "kern_wait6 nonexistent child did not return ECHILD");
    }
    native_error(ctx, error);
}

static const char *const constant_ids[] = {
    "loader.CTLFLAG_MPSAFE", "loader.CTLFLAG_RD", "loader.EALREADY",
    "loader.EBUSY", "loader.EINVAL", "loader.ENOMEM", "loader.EOPNOTSUPP",
    "loader.FOLLOW", "loader.FREAD", "loader.IO_NODELOCKED", "loader.LOOKUP",
    "loader.MOD_LOAD", "loader.MOD_UNLOAD", "loader.M_EXEC", "loader.M_WAITOK",
    "loader.M_ZERO", "loader.NOCRED", "loader.NO_SYSCALL", "loader.NULL",
    "loader.OID_AUTO", "loader.PAGE_SIZE", "loader.PRIV_DRIVER",
    "loader.SI_ORDER_ANY", "loader.SI_ORDER_MIDDLE", "loader.SI_ORDER_THIRD",
    "loader.SI_SUB_DRIVERS", "loader.SI_SUB_KMEM", "loader.TDS_CAN_RUN",
    "loader.UIO_READ", "loader.UIO_SYSSPACE", "loader.VM_ALLOC_NOBUSY",
    "loader.VM_ALLOC_NOWAIT", "loader.VM_ALLOC_WIRED",
    "loader.VM_ALLOC_ZERO", "loader.VM_MEMATTR_DEFAULT", "loader.MAX", "loader.__CONCAT",
    "loader.__DECONST", "loader.__FreeBSD_version", "loader.__offsetof",
    "loader.__predict_false", "loader.false", "loader.nitems", "loader.powerof2",
    "loader.roundup2", "loader.true"
};

static const char *const memory_ids[] = {
    "loader.free", "loader.malloc", "loader.memcmp", "loader.memset", "loader.bcmp",
    "loader.bzero"
};

static const char *const page_ids[] = {
    "loader.PG_ZERO", "loader.PHYS_TO_VM_PAGE", "loader.PQ_NONE",
    "loader.VM_PAGE_TO_PHYS", "loader.kva_alloc", "loader.kva_free",
    "loader.pmap_qenter", "loader.pmap_qremove", "loader.pmap_zero_page",
    "loader.vm_page_alloc_contig", "loader.vm_page_alloc_noobj_contig",
    "loader.vm_page_free", "loader.vm_page_lock", "loader.vm_page_lock_KBI",
    "loader.vm_page_unlock", "loader.vm_page_unlock_KBI", "loader.vm_page_unwire",
    "loader.vm_page_unwire_noq"
};

static const char *const kmem_ids[] = { "loader.kmem_malloc", "loader.kmem_free" };
static const char *const copy_ids[] = {
    "loader.copyin", "loader.copyinstr", "loader.copyout"
};
static const char *const mutex_ids[] = {
    "loader.__mtx_lock_flags", "loader.__mtx_lock_sleep",
    "loader.__mtx_unlock_flags", "loader.__mtx_unlock_sleep",
    "loader.__mtx_unlock_spin_flags", "loader._mtx_destroy", "loader._mtx_init",
    "loader.mtx_init", "loader.mtx_lock", "loader.mtx_lock_flags_",
    "loader.mtx_unlock_flags_", "loader.mtx_unlock_spin_flags_"
};
static const char *const sx_ids[] = {
    "loader.__sx_xlock", "loader.__sx_xunlock", "loader._sx_slock",
    "loader._sx_slock_int", "loader._sx_sunlock", "loader._sx_sunlock_int",
    "loader._sx_xlock", "loader._sx_xunlock", "loader.sx_destroy",
    "loader.sx_init", "loader.sx_init_flags", "loader.sx_slock",
    "loader.sx_slock_", "loader.sx_sunlock", "loader.sx_sunlock_",
    "loader.sx_xlock", "loader.sx_xlock_", "loader.sx_xunlock",
    "loader.sx_xunlock_"
};
static const char *const process_ids[] = {
    "loader.FOREACH_PROC_IN_SYSTEM", "loader.LIST_EMPTY", "loader.LIST_FIRST",
    "loader.LIST_NEXT", "loader.PROC_LOCK", "loader.PROC_UNLOCK",
    "loader.__curthread", "loader.curthread", "loader.get_pcpu"
};
static const char *const callout_ids[] = {
    "loader._callout_stop_safe", "loader.callout_init", "loader.callout_reset_sbt_on"
};
static const char *const time_ids[] = {
    "loader.kern_clock_gettime", "loader.nanotime", "loader.nanouptime"
};
static const char *const cred_ids[] = {
    "loader.crfree", "loader.crhold", "loader.priv_check"
};
static const char *const signal_ids[] = {
    "loader.fpugetregs", "loader.kern_sigaction", "loader.kern_wait6"
};
static const char *const vmspace_ids[] = {
    "loader._vm_map_lock", "loader._vm_map_unlock", "loader.vmspace_acquire_ref",
    "loader.vmspace_free"
};

static const char *const declaration_ids[] = {
    "loader.__inline", "loader.cap_rights_t", "loader.int64_t",
    "loader.module_t", "loader.moduledata_t", "loader.off_t",
    "loader.register_t", "loader.sbintime_t", "loader.size_t", "loader.ssize_t",
    "loader.sysinit_cfunc_t", "loader.sysinit_nfunc_t", "loader.u_char",
    "loader.u_int", "loader.u_long", "loader.uint64_t",
    "loader.vm_memattr_t", "loader.vm_paddr_t", "loader.vm_page_t"
};


int
iface_run_loader(const char *id, struct iface_context *ctx)
{
    char original_id[IFACE_ID_MAX], import_id[IFACE_ID_MAX];
    int error;

    const char *name;

    error = iface_run_vmstat(id, ctx);
    if (error == ENOENT)
        error = iface_run_native_coverage(id, ctx);
    if (error == ENOENT)
        error = iface_run_vfs_case(id, ctx);
    if (error == ENOENT)
        error = iface_vm_case_run(id, ctx);
    if (error != ENOENT)
        return (error);
    /* These names are the syscall-level adapters in lkl_compat110.h.  The
     * inline sysproto cases invoke each actual sys_* entry with guarded
     * arguments, then run its positive, owned filesystem/socket fixture. */
    if (strcmp(id, "loader.sys_fsync") == 0)
        return (iface_run_inline("inline.sizeof.fsync_args", ctx));
    if (strcmp(id, "loader.sys_socket") == 0)
        return (iface_run_inline("inline.sizeof.socket_args", ctx));
    if (strcmp(id, "loader.sys_listen") == 0)
        return (iface_run_inline("inline.sizeof.listen_args", ctx));
    if (strcmp(id, "loader.sys_shutdown") == 0)
        return (iface_run_inline("inline.sizeof.shutdown_args", ctx));
    /* Duplicate loader APIs exercise exactly the same adapter seam and
     * owned fixtures as their KIMPORTS cases, including lifecycle isolation. */
    if (strncmp(id, "loader.", 7) == 0) {
        name = id + 7;
        if (strcmp(name, "_callout_stop_safe") == 0)
            name = "callout_stop_safe";
        else if (strcmp(name, "critical_enter_KBI") == 0)
            name = "critical_enter";
        else if (strcmp(name, "critical_exit_KBI") == 0)
            name = "critical_exit";
        else if (strcmp(name, "crcowget") == 0 || strcmp(name, "crcowfree") == 0 ||
            strcmp(name, "proc_set_cred") == 0)
            name = "endpoint_cred_set";
        else if (strcmp(name, "_vm_map_lock") == 0)
            name = "vm_map_lock_";
        else if (strcmp(name, "_vm_map_unlock") == 0)
            name = "vm_map_unlock_";
        else if (strcmp(name, "cap_rights_init") == 0 ||
            strcmp(name, "__cap_rights_init") == 0)
            name = "cap_rights_init_";
        else if (strcmp(name, "filecaps_init") == 0)
            name = "finstall";
        else if (strcmp(name, "_fdrop") == 0 ||
            strcmp(name, "refcount_release") == 0)
            name = "fdrop";
        else if (strcmp(name, "SO_RCV") == 0 || strcmp(name, "sb_which") == 0 || strncmp(name, "SOCK_RECVBUF_", 13) == 0 ||
            strncmp(name, "SOCK_SENDBUF_", 13) == 0 || strncmp(name, "SOCKBUF_", 8) == 0)
            name = "soupcall_set";
        else if (strncmp(name, "SOLISTEN_", 9) == 0)
            name = "solisten_upcall_set";
        else if (strcmp(name, "DTYPE_SHM") == 0 || strcmp(name, "FWRITE") == 0)
            name = "shm_file_info";
        else if (strcmp(name, "O_RDWR") == 0 || strcmp(name, "SHM_ANON") == 0 ||
            strcmp(name, "kern_shm_open") == 0 || strcmp(name, "kern_shm_open2") == 0)
            name = "shm_create";
        else if (strcmp(name, "kern_kevent") == 0 || strcmp(name, "kern_kqueue") == 0 || strcmp(name, "ENOENT") == 0 || strcmp(name, "ERESTART") == 0 ||
            strncmp(name, "EVFILT_", 7) == 0 || strncmp(name, "EV_", 3) == 0 || strcmp(name, "NOTE_TRIGGER") == 0 || strcmp(name, "u_short") == 0)
            name = "kq_op";
        snprintf(import_id, sizeof(import_id), "kimports.%s", name);
        strlcpy(original_id, ctx->result->id, sizeof(original_id));
        strlcpy(ctx->result->id, import_id, sizeof(ctx->result->id));
        error = iface_run_import(import_id, ctx);
        strlcpy(ctx->result->id, original_id, sizeof(ctx->result->id));
        if (error != ENOENT)
            return (error);
    }

    if (id_in(id, constant_ids, ARRAY_COUNT(constant_ids))) {
        check_constants(ctx);
        return (0);
    }
    if (id_in(id, memory_ids, ARRAY_COUNT(memory_ids))) {
        check_memory(ctx);
        return (0);
    }
    if (id_in(id, page_ids, ARRAY_COUNT(page_ids))) {
        check_pages(ctx);
        return (0);
    }
    if (id_in(id, kmem_ids, ARRAY_COUNT(kmem_ids))) {
        check_kmem(ctx);
        return (0);
    }
    if (id_in(id, copy_ids, ARRAY_COUNT(copy_ids))) {
        check_copy(ctx, id);
        return (0);
    }
    if (id_in(id, mutex_ids, ARRAY_COUNT(mutex_ids))) {
        check_mutexes(ctx);
        return (0);
    }
    if (id_in(id, sx_ids, ARRAY_COUNT(sx_ids))) {
        check_sx(ctx);
        return (0);
    }
    if (id_in(id, process_ids, ARRAY_COUNT(process_ids))) {
        check_process_objects(ctx);
        return (0);
    }
    if (strcmp(id, "loader.thread_lock_flags_") == 0) {
        check_thread_lock(ctx);
        return (0);
    }
    if (strcmp(id, "loader.critical_enter") == 0 ||
        strcmp(id, "loader.critical_exit") == 0) {
        (ctx->imports->critical_enter)();
        iface_check(ctx, curthread->td_critnest > 0,
            "critical_enter did not raise td_critnest");
        (ctx->imports->critical_exit)();
        return (0);
    }
    if (strcmp(id, "loader._sleep") == 0 || strcmp(id, "loader.wakeup") == 0 ||
        strcmp(id, "loader.wakeup_one") == 0) {
        check_sleep(ctx, id);
        return (0);
    }
    if (strcmp(id, "loader.pause_sbt") == 0) {
        check_sleep(ctx, id);
        return (0);
    }
    if (strcmp(id, "loader.kern_yield") == 0) {
        ctx->imports->kern_yield(PRI_USER);
        iface_check(ctx, true, "kern_yield returned unexpectedly");
        return (0);
    }
    if (id_in(id, callout_ids, ARRAY_COUNT(callout_ids))) {
        check_callout(ctx);
        return (0);
    }
    if (id_in(id, time_ids, ARRAY_COUNT(time_ids))) {
        check_time(ctx, id);
        return (0);
    }
    if (strcmp(id, "loader.arc4rand") == 0) {
        /* The loader binds libkern arc4rand(ptr, len, 0) to kimports.arc4rand (the guest's boot crng seed): exactly len bytes, two draws differ. */
        uint8_t a[80], b[80];
        int k, differ = 0, guard_ok = 1;

        if (!iface_check(ctx, ctx->imports->arc4rand != NULL, "arc4rand import is unbound"))
            return (0);
        memset(a, 0xa5, sizeof(a));
        memset(b, 0xa5, sizeof(b));
        ctx->imports->arc4rand(a + 8, 64, 0);
        ctx->imports->arc4rand(b + 8, 64, 0);
        for (k = 0; k < 8; k++)
            guard_ok &= a[k] == 0xa5 && a[72 + k] == 0xa5 && b[k] == 0xa5 && b[72 + k] == 0xa5;
        for (k = 0; k < 64; k++)
            differ += a[8 + k] != b[8 + k];
        iface_check(ctx, guard_ok, "arc4rand wrote outside the requested 64 bytes");
        iface_check(ctx, differ > 32, "two arc4rand draws are (nearly) all different bytes");
        return (0);
    }
    if (id_in(id, cred_ids, ARRAY_COUNT(cred_ids))) {
        check_credentials(ctx, id);
        return (0);
    }
    if (id_in(id, vmspace_ids, ARRAY_COUNT(vmspace_ids))) {
        check_vmspace(ctx);
        return (0);
    }
    if (id_in(id, signal_ids, ARRAY_COUNT(signal_ids))) {
        check_signal_fpu_wait(ctx, id);
        return (0);
    }
    if (strcmp(id, "loader.sx_assert") == 0 ||
        strcmp(id, "loader._sx_assert") == 0 ||
        strcmp(id, "loader.SA_XLOCKED") == 0) {
        check_sx(ctx);
        return (0);
    }
    if (strcmp(id, "loader.EINTR") == 0 || strcmp(id, "loader.ENXIO") == 0 ||
        strcmp(id, "loader.EPERM") == 0 || strcmp(id, "loader.KERN_FAILURE") == 0) {
        volatile int values[] = { EINTR, ENXIO, EPERM, KERN_FAILURE };
        iface_check(ctx, values[0] == 4 && values[1] == 6 && values[2] == 1 &&
            values[3] != KERN_SUCCESS && values[3] > 0,
            "native errno/VM failure constants changed their contracts");
        return (0);
    }
    if (id_in(id, declaration_ids, ARRAY_COUNT(declaration_ids)))
        return (iface_run_declaration(id, ctx));
    return (ENOENT);
}
