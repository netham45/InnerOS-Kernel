/* Live native data-symbol checks for the inventory's symbol.* cases. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/lockstat.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/namei.h>
#include <sys/pcpu.h>
#include <sys/proc.h>
#include <sys/smp.h>
#include <sys/socketvar.h>
#include <sys/sx.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/capsicum.h>
#include <sys/sysent.h>
#include <sys/vnode.h>
#include <sys/time.h>
#include <sys/vmmeter.h>
#include <netinet/in.h>
#include <vm/vm.h>
#include <vm/vm_kern.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout.h>
#if __FreeBSD_version >= 1400000
#include <vm/vm_pagequeue.h>
#endif
#include <machine/segments.h>
#include <machine/proc.h>
#include <x86/x86_var.h>

#include "iface_internal.h"
#include "iface_shared_cases.h"

SYSCTL_DECL(_kern);

static bool
symbol_pointer(const void *p)
{
    return (p != NULL && ((uintptr_t)p & (sizeof(void *) - 1)) == 0);
}

/*
 * The page-daemon cooperation of the native page_block_alloc patience phase (kmod/lkl_loader/lkl_tables.c page_try_wait / page_try_progress): the free page count,
 * the page-daemon wakeup and the domain count.  Each case reads the native object and checks it against an INDEPENDENT view of the same VM state (the sysctl tree,
 * which reads the counters through their own handlers), never against the value it just read from the same symbol.  Where the loader's tier branch does not use a
 * symbol (vm_ndomains below 14.x, the vm_cnt free counter on 14.x) the case positively proves the alternate path the loader selects instead.
 */
static int
vmstat_sysctl(const char *name, uint64_t *out)
{
    char path[64];
    uint64_t value = 0;
    size_t len = sizeof(value);
    int error;

    strlcpy(path, name, sizeof(path));
    error = kernel_sysctlbyname(curthread, path, &value, &len, NULL, 0, NULL, 0);
    if (error != 0)
        return (error);
    if (len != sizeof(uint32_t) && len != sizeof(uint64_t))
        return (EINVAL);
    *out = value;                    /* a 4-byte answer fills the low half of a zeroed word */
    return (0);
}

/* The free page count as the loader reads it, per tier. */
static u_int
vmstat_free_pages(void)
{
#if __FreeBSD_version >= 1400000
    return (vm_free_count());
#else
    return (vm_cnt.v_free_count);
#endif
}

#define VMSTAT_TOLERANCE 8192                /* pages (32 MiB): the free list moves while a case runs, the sysctl is a separate read */

static void
vmstat_free_case(struct iface_context *ctx)
{
    uint64_t sysctl_free = 0, sysctl_total = 0;
    u_int a, b, lo, hi;
    int error;

    a = vmstat_free_pages();
    error = vmstat_sysctl("vm.stats.vm.v_free_count", &sysctl_free);
    b = vmstat_free_pages();
    iface_check(ctx, error == 0, "sysctl vm.stats.vm.v_free_count is unavailable");
    iface_check(ctx, vmstat_sysctl("vm.stats.vm.v_page_count", &sysctl_total) == 0 && sysctl_total > 0,
        "sysctl vm.stats.vm.v_page_count is unavailable");
    if (error != 0)
        return;
    lo = (a < b ? a : b);
    lo = lo > VMSTAT_TOLERANCE ? lo - VMSTAT_TOLERANCE : 0;
    hi = (a > b ? a : b) + VMSTAT_TOLERANCE;
    iface_check(ctx, sysctl_free >= lo && sysctl_free <= hi,
        "free page count read natively differs from vm.stats.vm.v_free_count beyond the live-drift tolerance");
    iface_check(ctx, a > 0 && a <= sysctl_total && b <= sysctl_total,
        "free page count is zero or above the system page count");
#if __FreeBSD_version >= 1400000
    strlcpy(ctx->result->detail, "14.x vm_free_count() vs sysctl v_free_count, tolerance 8192 pages", sizeof(ctx->result->detail));
#else
    strlcpy(ctx->result->detail, "11.x: the loader's selected path is vm_cnt.v_free_count (vm_free_count() is the 14.x function): checked vs sysctl, tolerance 8192 pages",
        sizeof(ctx->result->detail));
#endif
}

static void
vmstat_cnt_case(struct iface_context *ctx)
{
    uint64_t page_count = 0, reserved = 0;

    iface_check(ctx, symbol_pointer(&vm_cnt), "vm_cnt address is null or misaligned");
    iface_check(ctx, vmstat_sysctl("vm.stats.vm.v_page_count", &page_count) == 0 && page_count > 0 &&
        page_count == (uint64_t)vm_cnt.v_page_count,
        "vm_cnt.v_page_count differs from vm.stats.vm.v_page_count");
    iface_check(ctx, vmstat_sysctl("vm.stats.vm.v_free_reserved", &reserved) == 0 &&
        reserved == (uint64_t)vm_cnt.v_free_reserved && reserved < page_count,
        "vm_cnt.v_free_reserved differs from vm.stats.vm.v_free_reserved");
#if __FreeBSD_version >= 1400000
    /* 14.x: the free page count is no longer a vmmeter member (the counters are counter_u64_t): the loader reads vm_free_count() instead, proven by loader.vm_free_count. */
    iface_check(ctx, vm_cnt.v_swtch != NULL && vm_cnt.v_pdwakeups != NULL,
        "14.x vm_cnt counter members are not allocated");
    strlcpy(ctx->result->detail, "14.x guard: vm_cnt page/reserve scalars match sysctl; free count is vm_free_count() (loader.vm_free_count)",
        sizeof(ctx->result->detail));
#else
    {
        uint64_t free_count = 0;
        u_int a, b, lo, hi;

        a = vm_cnt.v_free_count;
        iface_check(ctx, vmstat_sysctl("vm.stats.vm.v_free_count", &free_count) == 0, "sysctl v_free_count is unavailable");
        b = vm_cnt.v_free_count;
        lo = (a < b ? a : b);
        lo = lo > VMSTAT_TOLERANCE ? lo - VMSTAT_TOLERANCE : 0;
        hi = (a > b ? a : b) + VMSTAT_TOLERANCE;
        iface_check(ctx, free_count >= lo && free_count <= hi && a <= page_count,
            "vm_cnt.v_free_count differs from vm.stats.vm.v_free_count beyond the live-drift tolerance");
        strlcpy(ctx->result->detail, "11.x: vm_cnt.v_page_count/v_free_reserved/v_free_count match sysctl (the loader's progress source)",
            sizeof(ctx->result->detail));
    }
#endif
}

static void
vmstat_ndomains_case(struct iface_context *ctx)
{
    uint64_t domains = 0;
    int error;

    error = vmstat_sysctl("vm.ndomains", &domains);
#if __FreeBSD_version >= 1400000
    iface_check(ctx, symbol_pointer(&vm_ndomains), "vm_ndomains address is null or misaligned");
    iface_check(ctx, error == 0 && domains >= 1 && domains <= MAXMEMDOM && domains == (uint64_t)vm_ndomains,
        "vm_ndomains differs from sysctl vm.ndomains or is outside 1..MAXMEMDOM");
    strlcpy(ctx->result->detail, "14.x vm_ndomains == sysctl vm.ndomains; the loader wakes every domain's page daemon", sizeof(ctx->result->detail));
#else
    /* 11.x has no domain-aware page daemon: the loader never references vm_ndomains (compile-time __FreeBSD_version >= 1400000) and wakes the single daemon with
     * pagedaemon_wakeup(void).  Prove the alternate path: a single memory domain, and that the wake call works (loader.pagedaemon_wakeup case). */
    iface_check(ctx, error == ENOENT || (error == 0 && domains == 1),
        "11.x guest reports more than one VM domain: the single pagedaemon_wakeup() path would be wrong");
    pagedaemon_wakeup();
    strlcpy(ctx->result->detail, "11.x guard: no vm_ndomains symbol use; single-domain pagedaemon_wakeup() path (sysctl vm.ndomains absent or 1)",
        sizeof(ctx->result->detail));
#endif
}

static void
vmstat_wakeup_case(struct iface_context *ctx)
{
    uint64_t before, after = 0;
    int attempt, error, woke = 0;
#if __FreeBSD_version >= 1400000
    int domain;
#endif

    for (attempt = 0; attempt < 10 && !woke; attempt++) {
        error = vmstat_sysctl("vm.stats.vm.v_pdwakeups", &before);
        if (!iface_check(ctx, error == 0, "sysctl vm.stats.vm.v_pdwakeups is unavailable"))
            return;
#if __FreeBSD_version >= 1400000
        for (domain = 0; domain < vm_ndomains; domain++)
            pagedaemon_wakeup(domain);
#else
        pagedaemon_wakeup();
#endif
        pause("ifpdw", MAX(1, hz / 10));    /* the daemon runs on another CPU and counts the wake when it leaves its timed sleep */
        error = vmstat_sysctl("vm.stats.vm.v_pdwakeups", &after);
        if (error == 0 && after > before)
            woke = 1;
    }
    iface_check(ctx, woke, "pagedaemon_wakeup() did not wake the page daemon (vm.stats.vm.v_pdwakeups never advanced in 10 attempts)");
    snprintf(ctx->result->detail, sizeof(ctx->result->detail), "%s pagedaemon_wakeup%s: v_pdwakeups %ju -> %ju in %d attempt(s)",
#if __FreeBSD_version >= 1400000
        "14.x", "(domain)",
#else
        "11.x", "()",
#endif
        (uintmax_t)before, (uintmax_t)after, attempt);
}

int
iface_run_vmstat(const char *id, struct iface_context *ctx)
{
    if (strcmp(id, "loader.vm_free_count") == 0)
        vmstat_free_case(ctx);
    else if (strcmp(id, "symbol.vm_cnt") == 0)
        vmstat_cnt_case(ctx);
    else if (strcmp(id, "symbol.vm_ndomains") == 0)
        vmstat_ndomains_case(ctx);
    else if (strcmp(id, "loader.pagedaemon_wakeup") == 0)
        vmstat_wakeup_case(ctx);
    else
        return (ENOENT);
    return (0);
}

static int iface_run_symbol_native(const char *id, struct iface_context *ctx);

int
iface_run_symbol(const char *id, struct iface_context *ctx)
{
    if (strcmp(id, "symbol.vm_cnt") == 0 || strcmp(id, "symbol.vm_ndomains") == 0)
        return (iface_run_vmstat(id, ctx));
    return (iface_run_symbol_native(id, ctx));
}

static int
iface_run_symbol_native(const char *id, struct iface_context *ctx)
{
    struct malloc_type *mt;
    struct proc *p;
    volatile int value;
    bool b;

    if (strcmp(id, "symbol.M_LKL") == 0) {
        mt = (struct malloc_type *)ctx->imports->m_lkl;
        iface_check(ctx, symbol_pointer(mt), "M_LKL address is null or misaligned");
        if (mt != NULL) {
#if __FreeBSD_version >= 1400000
            iface_check(ctx, mt->ks_version == M_VERSION,
#else
            iface_check(ctx, mt->ks_magic == M_MAGIC,
#endif
                "M_LKL has invalid native malloc-type metadata");
            iface_check(ctx, mt->ks_shortdesc != NULL && mt->ks_shortdesc[0] != '\0',
                "M_LKL has no live allocator description");
        }
        return (0);
    }
    if (strcmp(id, "symbol.M_SONAME") == 0) {
        iface_check(ctx, symbol_pointer(M_SONAME), "M_SONAME address is null or misaligned");
#if __FreeBSD_version >= 1400000
        iface_check(ctx, M_SONAME->ks_version == M_VERSION,
#else
        iface_check(ctx, M_SONAME->ks_magic == M_MAGIC,
#endif
            "M_SONAME has invalid native malloc-type metadata");
        return (0);
    }
    if (strcmp(id, "symbol.sysctl___kern") == 0) {
        iface_check(ctx, symbol_pointer(&sysctl___kern), "_kern sysctl node address is invalid");
        iface_check(ctx, (sysctl___kern.oid_kind & CTLTYPE) == CTLTYPE_NODE,
            "_kern is not a live sysctl node");
        iface_check(ctx, SYSCTL_CHILDREN(&sysctl___kern) != NULL,
            "_kern has no child list");
        return (0);
    }
    if (strcmp(id, "symbol._ucodesel") == 0) {
        IFACE_SHARED_SELECTOR(ctx, _ucodesel);
        return (0);
    }
    if (strcmp(id, "symbol._udatasel") == 0) {
        IFACE_SHARED_SELECTOR(ctx, _udatasel);
        return (0);
    }
    if (strcmp(id, "symbol._ufssel") == 0) {
        IFACE_SHARED_SELECTOR(ctx, _ufssel);
        return (0);
    }
    if (strcmp(id, "symbol._ugssel") == 0) {
        IFACE_SHARED_SELECTOR(ctx, _ugssel);
        return (0);
    }
    if (strcmp(id, "symbol.max_ldt_segment") == 0) {
        IFACE_SHARED_LDT(ctx, max_ldt_segment);
        iface_check(ctx, ctx->kabi->k_LDT_MAX == (lkl_u32)max_ldt_segment,
            "loader LDT_MAX differs from the live native LDT tunable");
        return (0);
    }
    if (strcmp(id, "symbol.allproc") == 0) {
        iface_check(ctx, symbol_pointer(&allproc), "allproc address is invalid");
        sx_slock(&allproc_lock);
        p = LIST_FIRST(&allproc);
        iface_check(ctx, p != NULL, "live allproc list is empty");
        if (p != NULL)
            IFACE_SHARED_ALLPROC_PID(ctx, p->p_pid);
        sx_sunlock(&allproc_lock);
        return (0);
    }
    if (strcmp(id, "symbol.allproc_lock") == 0) {
        iface_check(ctx, symbol_pointer(&allproc_lock), "allproc_lock address is invalid");
        iface_check(ctx, (allproc_lock.lock_object.lo_flags & LO_INITIALIZED) != 0,
            "allproc_lock is not initialized");
        return (0);
    }
    if (strcmp(id, "symbol.cap_no_rights") == 0) {
#if __FreeBSD_version >= 1400000
        const cap_rights_t expected = CAP_RIGHTS_INITIALIZER(0ULL);
        cap_rights_t normalized;
        void *sentinel_file = NULL, *normal_file = NULL;
        int error;

        iface_check(ctx, symbol_pointer(&cap_no_rights), "cap_no_rights address is invalid");
        iface_check(ctx, memcmp(&cap_no_rights, &expected, sizeof(expected)) == 0,
            "cap_no_rights differs from the native no-required-rights sentinel");
        iface_check(ctx, cap_rights_is_empty(&cap_no_rights),
            "cap_no_rights unexpectedly grants rights");
        /* The compile-time sentinel is consumed by containment checks, not
         * cap_rights_is_valid(). Generic sets need cap_rights_init metadata. */
        (void)ctx->imports->cap_rights_init_(0, &normalized, 0ULL);
        iface_check(ctx, cap_rights_is_valid(&normalized),
            "dynamic empty rights initialization produced an invalid set");
        /* The CLI retains stderr. Compare both no-required-rights paths on
         * that owned descriptor without allocating or changing an fd slot. */
        error = ctx->imports->fget(ctx->td, 2, &cap_no_rights, &sentinel_file);
        iface_check(ctx, error == 0 && sentinel_file != NULL,
            "fget rejected native no-required-rights sentinel for CLI stderr");
        error = ctx->imports->fget(ctx->td, 2, NULL, &normal_file);
        iface_check(ctx, error == 0 && normal_file == sentinel_file,
            "fget NULL-rights adapter differs from native sentinel behavior");
        if (normal_file != NULL)
            iface_check(ctx, (ctx->imports->fdrop)(normal_file, ctx->td) == 0,
                "NULL-rights descriptor hold did not release");
        if (sentinel_file != NULL)
            iface_check(ctx, (ctx->imports->fdrop)(sentinel_file, ctx->td) == 0,
                "sentinel descriptor hold did not release");
#else
        cap_rights_t rights;
        void *file = NULL;
        int error;

        (void)ctx->imports->cap_rights_init_(0, &rights, 0ULL);
        iface_check(ctx, cap_rights_is_valid(&rights),
            "native 11.4 no-required-rights initialization is invalid");
        error = ctx->imports->fget(ctx->td, 2, NULL, &file);
        iface_check(ctx, error == 0 && file != NULL,
            "native 11.4 no-required-rights adapter rejected CLI stderr");
        if (file != NULL)
            iface_check(ctx, (ctx->imports->fdrop)(file, ctx->td) == 0,
                "native 11.4 descriptor hold did not release");
        strlcpy(ctx->result->detail,
            "native 11.4 initialized no-required-rights adapter; cap_no_rights symbol is a 14.4 declaration",
            sizeof(ctx->result->detail));
#endif
        return (0);
    }
    if (strcmp(id, "symbol.hz") == 0) {
        value = hz;
        IFACE_SHARED_SCALAR(ctx, &hz, __alignof__(hz),
            value > 0 && value <= 1000000,
            "hz address violates native integer alignment",
            "hz is outside the kernel clock domain");
        return (0);
    }
    if (strcmp(id, "symbol.kernel_arena") == 0) {
        iface_check(ctx, symbol_pointer(&kernel_arena), "kernel_arena symbol address is invalid");
        iface_check(ctx, kernel_arena != NULL, "kernel_arena is null");
        iface_check(ctx, ctx->imports->kernel_arena == (void *)&kernel_arena,
            "import table does not address live kernel_arena");
        return (0);
    }
    if (strcmp(id, "symbol.lockstat_enabled") == 0) {
        b = lockstat_enabled;
        iface_check(ctx, ((uintptr_t)&lockstat_enabled %
            __alignof__(lockstat_enabled)) == 0,
            "lockstat_enabled address violates its native scalar alignment");
        iface_check(ctx, b == false || b == true,
            "lockstat_enabled is outside the bool domain");
        return (0);
    }
    if (strcmp(id, "symbol.mp_ncpus") == 0) {
        value = mp_ncpus;
        IFACE_SHARED_SCALAR(ctx, &mp_ncpus, __alignof__(mp_ncpus),
            value > 0 && value <= MAXCPU,
            "mp_ncpus address violates native integer alignment",
            "mp_ncpus is outside 1..MAXCPU");
        return (0);
    }
    if (strcmp(id, "symbol.namei_zone") == 0) {
        iface_check(ctx, symbol_pointer(&namei_zone), "namei_zone symbol address is invalid");
        iface_check(ctx, namei_zone != NULL, "namei_zone is null");
        return (0);
    }
    if (strcmp(id, "symbol.pa_lock") == 0) {
        iface_check(ctx, symbol_pointer(pa_lock), "pa_lock array address is invalid");
        iface_check(ctx, mtx_initialized((struct mtx *)&pa_lock[0]),
            "first physical-address lock is not initialized");
        return (0);
    }
    if (strcmp(id, "symbol.proc0") == 0) {
        iface_check(ctx, symbol_pointer(&proc0), "proc0 address is invalid");
        iface_check(ctx, proc0.p_pid == 0, "proc0 does not have pid zero");
        iface_check(ctx, proc0.p_sysent != NULL, "proc0 has no syscall vector");
        return (0);
    }
    if (strcmp(id, "symbol.proctree_lock") == 0) {
        iface_check(ctx, symbol_pointer(&proctree_lock), "proctree_lock address is invalid");
        iface_check(ctx, (proctree_lock.lock_object.lo_flags & LO_INITIALIZED) != 0,
            "proctree_lock is not initialized");
        return (0);
    }
    if (strcmp(id, "symbol.sysent") == 0) {
        register_t saved0, saved1;
        int error;

        iface_check(ctx, symbol_pointer(&sysent[SYS_getpid]) &&
            sysent[SYS_getpid].sy_call != NULL &&
            sysent[SYS_getpid].sy_narg == 0,
            "live sysent[getpid] entry has no zero-argument syscall");
        if (sysent[SYS_getpid].sy_call == NULL)
            return (0);
        saved0 = ctx->td->td_retval[0];
        saved1 = ctx->td->td_retval[1];
        error = sysent[SYS_getpid].sy_call(ctx->td, NULL);
        iface_check(ctx, error == 0 &&
            ctx->td->td_retval[0] == ctx->td->td_proc->p_pid,
            "live sysent[getpid] disagrees with the caller's proc pid");
        ctx->td->td_retval[0] = saved0;
        ctx->td->td_retval[1] = saved1;
        return (0);
    }
    if (strcmp(id, "symbol.stathz") == 0) {
        value = stathz;
        IFACE_SHARED_SCALAR(ctx, &stathz, __alignof__(stathz),
            value >= 0 && value <= 1000000,
            "stathz address violates native integer alignment",
            "stathz is outside the native clock domain");
        return (0);
    }
    if (strcmp(id, "symbol.tick_sbt") == 0) {
        IFACE_SHARED_SCALAR(ctx, &tick_sbt, sizeof(void *),
            hz > 0 && tick_sbt > 0 && tick_sbt <= SBT_1S,
            "tick_sbt address is null or misaligned",
            "tick_sbt is outside the native clock domain");
        return (0);
    }
    if (strcmp(id, "symbol.ticks") == 0) {
        value = ticks;
        iface_check(ctx, symbol_pointer(__DEVOLATILE(void *, &ticks)), "ticks address is invalid");
        iface_check(ctx, ctx->imports->ticks == &ticks, "import table does not address live ticks");
        iface_check(ctx, value == ticks || (u_int)(ticks - value) < (u_int)hz + 1,
            "ticks changed outside a bounded live-read interval");
        return (0);
    }
    return (ENOENT);
}
