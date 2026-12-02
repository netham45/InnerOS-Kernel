/*
 * Native KIMPORTS contracts, PHYS_TO_VM_PAGE through kproc_kthread_add.
 *
 * Contexts follow core/host/{host_wait,host_timer,host_mem}.c,
 * core/dev/dev_blk_file.c, core/net/net_sock.c and core/proc/proc_xstate.c.
 * File/socket KPIs run in owned, reaped native children: NONBLOCK does not
 * bound their internal WAITOK allocations. Cancellation bounds the caller's
 * wait; isolation retains the module and cleanup until actual child reap.
 * Uaccess and user-FPU fixtures retain the original invoking address space.
 * Network receives use a private child user page, never caller scratch.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/linker.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/callout.h>
#include <sys/capsicum.h>
#include <sys/cpuset.h>
#include <sys/errno.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/limits.h>
#include <sys/priority.h>
#include <sys/rwlock.h>
#include <sys/sched.h>
#include <sys/smp.h>
#include <sys/signalvar.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/syscallsubr.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <sys/ucred.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <machine/frame.h>
#include <netinet/in.h>
#include <net/vnet.h>
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/uma.h>
#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/fpu.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/psl.h>
#include <machine/pcpu.h>
#include <machine/segments.h>
#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "../lkl_loader/lkl_compat110.h"	/* stock 11.0: C_CATCH */
#include "iface_isolation.h"
#include "iface_native_coverage.h"
#include "iface_control.h"

#define IA_SCRATCH 64
#define IA_IS(n) (strcmp(id, "kimports." #n) == 0)

static bool
ia_errno(struct iface_context *ctx, int error, int expected, const char *why)
{
    ctx->result->observed_errno = error;
    return (iface_check(ctx, error == expected, why));
}


static uint64_t
ia_now(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

/* Checkpoints sleep only outside native locks; cleanup never uses a gate. */
static int
ia_checkpoint(struct iface_context *ctx, unsigned int stage)
{
    int error;

    error = iface_case_checkpoint(ctx, stage);
    if (error == 0 && iface_isolation_cancelled(ctx))
        error = ia_now() >= ctx->deadline_ns ? ETIMEDOUT : ECANCELED;
    if (error != 0)
        ia_errno(ctx, error, 0, "native fixture cancelled or interrupted");
    return (error);
}

/* Relative, interruptible waits; never turn a zero remainder into infinity. */
static bool
ia_pause(struct iface_context *ctx)
{
    uint64_t now, left;
    sbintime_t delay;
    int error;

    if (iface_isolation_cancelled(ctx)) {
        ia_errno(ctx, ia_now() >= ctx->deadline_ns ? ETIMEDOUT : ECANCELED,
            0, "native wait cancelled");
        return (false);
    }
    now = ia_now();
    if (now >= ctx->deadline_ns) {
        ia_errno(ctx, ETIMEDOUT, 0, "native operation exceeded deadline");
        return (false);
    }
    left = MIN(ctx->deadline_ns - now, 10000000ULL);
    delay = (sbintime_t)((left * (uint64_t)SBT_1S) / 1000000000ULL);
    if (delay == 0)
        delay = 1;
    error = pause_sbt("ifacetest", delay, 0, C_CATCH);
    if (error == EINTR || error == ERESTART) {
        ia_errno(ctx, error, 0, "native wait interrupted");
        return (false);
    }
    return (true);
}

static bool
ia_scratch(struct iface_context *ctx, unsigned char saved[IA_SCRATCH])
{
    if (!iface_check(ctx, ctx->result->user_length >= IA_SCRATCH,
        "requires 64 bytes of writable caller scratch"))
        return (false);
    return (ia_errno(ctx, copyin((void *)(uintptr_t)ctx->result->user_pointer,
        saved, IA_SCRATCH), 0, "cannot preserve caller scratch"));
}

static void
ia_restore(struct iface_context *ctx, const unsigned char saved[IA_SCRATCH])
{
    int error;

    error = copyout(saved, (void *)(uintptr_t)ctx->result->user_pointer,
        IA_SCRATCH);
    if (!iface_check(ctx, error == 0, "cannot restore caller scratch"))
        ctx->result->observed_errno = error;
}

/* Isolation owns callback storage, scheduling, final reap, and module pin. */
static int
ia_child_context(struct iface_context *ctx)
{
    iface_check(ctx, ctx->td == curthread &&
        ctx->td->td_proc->p_numthreads == 1 &&
        ctx->td->td_proc->p_pid > 0 &&
        ctx->td->td_proc->p_pptr != ctx->td->td_proc,
        "native fork trampoline runs in isolated single-thread child");
    return (0);
}

static int
ia_child_exit(struct iface_context *ctx)
{
    if (!iface_check(ctx, ctx->td == curthread &&
        ctx->td->td_proc->p_numthreads == 1,
        "exit1 runs only in the isolated single-thread child"))
        return (0);
    ctx->imports->exit1(ctx->td, 0, 0);
    iface_check(ctx, false, "exit1 unexpectedly returned");
    return (0);
}

static int
ia_child_thr_exit(struct iface_context *ctx)
{
    int error;

    if (!iface_check(ctx, ctx->td == curthread &&
        ctx->td->td_proc->p_numthreads == 1,
        "kern_thr_exit fixture is the isolated last thread"))
        return (0);
    error = ctx->imports->kern_thr_exit(ctx->td);
    ia_errno(ctx, error, 0, "last-thread kern_thr_exit returns for exit1 fallback");
    iface_check(ctx, curthread == ctx->td,
        "last-thread kern_thr_exit preserves execution for process exit");
    return (0);
}

static int
ia_prepare_credential(struct iface_context *ctx)
{
    struct thread *td = ctx->td;
    struct ucred *replacement;
    int error;

    if (!iface_check(ctx, td != curthread && td->td_proc->p_numthreads == 1,
        "credential replacement targets stopped isolated child"))
        return (0);
    replacement = crdup(td->td_ucred);
    if (!iface_check(ctx, replacement != NULL,
        "duplicate real native credential for stopped child")) {
        ctx->result->observed_errno = ENOMEM;
        return (0);
    }
    iface_check(ctx, replacement != td->td_ucred,
        "credential fixture owns a distinct native object");
    error = ctx->imports->endpoint_cred_set(td->td_proc, td, replacement);
    if (ia_errno(ctx, error, 0, "replace stopped child process and thread credentials")) {
        PROC_LOCK(td->td_proc);
        iface_check(ctx, td->td_proc->p_ucred == replacement &&
            td->td_ucred == replacement,
            "endpoint credential replacement updates both live owners");
        PROC_UNLOCK(td->td_proc);
    }
    crfree(replacement);
    return (0);
}

static int
ia_child_credential(struct iface_context *ctx)
{
    PROC_LOCK(ctx->td->td_proc);
    iface_check(ctx, curthread == ctx->td &&
        ctx->td->td_ucred == ctx->td->td_proc->p_ucred,
        "replacement credential survives child scheduling");
    PROC_UNLOCK(ctx->td->td_proc);
    return (0);
}

static int
ia_child_sigaction(struct iface_context *ctx)
{
    struct sigaction action, old, observed;
    int error;

    bzero(&action, sizeof(action));
    bzero(&old, sizeof(old));
    bzero(&observed, sizeof(observed));
    action.sa_handler = SIG_IGN;
    SIGEMPTYSET(action.sa_mask);
    SIGADDSET(action.sa_mask, SIGUSR2);
    error = ctx->imports->kern_sigaction(ctx->td, SIGUSR1, &action, &old, 0);
    if (!ia_errno(ctx, error, 0, "install isolated child signal disposition"))
        return (0);
    error = ctx->imports->kern_sigaction(ctx->td, SIGUSR1, NULL, &observed, 0);
    if (ia_errno(ctx, error, 0, "query installed child disposition"))
        iface_check(ctx, observed.sa_handler == SIG_IGN &&
            SIGISMEMBER(observed.sa_mask, SIGUSR2),
            "signal setter changes native handler and mask");
    ia_errno(ctx, ctx->imports->kern_sigaction(ctx->td, SIGKILL, &action,
        NULL, 0), EINVAL, "SIGKILL cannot be ignored");
    error = ctx->imports->kern_sigaction(ctx->td, SIGUSR1, &old, NULL, 0);
    if (!iface_check(ctx, error == 0, "restore isolated child signal disposition"))
        ctx->result->observed_errno = error;
    return (0);
}

static int
ia_isolated(struct iface_context *ctx, iface_isolation_child_fn prepare,
    iface_isolation_child_fn child)
{
    int error;

    error = prepare == NULL ? iface_isolation_run_child(ctx, child) :
        iface_isolation_run_stopped(ctx, prepare, child);
    if (!iface_check(ctx, error == 0, "isolated native child completes and is reaped"))
        ctx->result->observed_errno = error;
    return (0);
}

static int
ia_copy(const char *id, struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    unsigned char saved[IA_SCRATCH], got[IA_SCRATCH];
    static const char text[] = "native interface copy contract";
    void *u = (void *)(uintptr_t)ctx->result->user_pointer;
    const void *bad = (const void *)(uintptr_t)~(uintptr_t)0;
    lki_ulong done;
    int error;

    if (!ia_scratch(ctx, saved))
        return (0);
    if (IA_IS(copyout)) {
        error = i->copyout(text, u, sizeof(text));
        if (ia_errno(ctx, error, 0, "copyout valid user range")) {
            error = copyin(u, got, sizeof(text));
            if (ia_errno(ctx, error, 0, "native readback of copyout"))
                iface_check(ctx, memcmp(got, text, sizeof(text)) == 0,
                    "copyout changed bytes");
        }
        ia_errno(ctx, i->copyout(text, __DECONST(void *, bad), 1),
            EFAULT, "copyout must reject non-user destination");
    } else {
        error = copyout(text, u, sizeof(text));
        if (!ia_errno(ctx, error, 0, "prepare user copy source"))
            goto out;
        bzero(got, sizeof(got));
        if (IA_IS(copyin)) {
            error = i->copyin(u, got, sizeof(text));
            if (ia_errno(ctx, error, 0, "copyin valid user range"))
                iface_check(ctx, memcmp(got, text, sizeof(text)) == 0,
                    "copyin changed bytes");
            ia_errno(ctx, i->copyin(bad, got, 1), EFAULT,
                "copyin must reject non-user source");
        } else {
            done = 0;
            error = i->copyinstr(u, got, sizeof(got), &done);
            if (ia_errno(ctx, error, 0, "copyinstr valid user string")) {
                iface_check(ctx, done == sizeof(text),
                    "copyinstr count includes terminator");
                iface_check(ctx, memcmp(got, text, sizeof(text)) == 0,
                    "copyinstr changed string");
            }
            done = 0;
            error = i->copyinstr(u, got, sizeof(text) - 1, &done);
            ia_errno(ctx, error, ENAMETOOLONG,
                "copyinstr truncated range must fail");
            iface_check(ctx, done == sizeof(text) - 1,
                "copyinstr truncated byte count");
            ia_errno(ctx, i->copyinstr(bad, got, sizeof(got), &done),
                EFAULT, "copyinstr must reject non-user source");
        }
    }
out:
    ia_restore(ctx, saved);
    return (0);
}

/* Callback has no locks, allocation, references to ctx, or rearm path. */
static void
ia_callout_fire(void *arg)
{
    atomic_add_int((volatile u_int *)arg, 1);
}

static int
ia_callout(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct callout c;
    volatile u_int fired = 0;
    int error, stop;

    i->callout_init(&c, 1);
    iface_check(ctx, !callout_pending(&c) && !callout_active(&c),
        "new MPSAFE callout is idle");
    error = i->callout_reset_sbt_on(&c, SBT_1MS, 0,
        ia_callout_fire, __DEVOLATILE(void *, &fired), -1, 0);
    iface_check(ctx, error == 0, "first callout reset has no pending timer");
    stop = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (stop != 0)
        goto out;
    while (atomic_load_acq_int(&fired) == 0 && ia_pause(ctx))
        ;
    /* Drain only our constant-time callback before its stack arg disappears. */
    (void)i->callout_stop_safe(&c, CS_DRAIN, NULL);
    iface_check(ctx, atomic_load_acq_int(&fired) == 1,
        "one-shot callout executes exactly once");
    i->callout_reset_sbt_on(&c, SBT_1S, 0, ia_callout_fire,
        __DEVOLATILE(void *, &fired), -1, 0);
    error = i->callout_stop_safe(&c, 0, NULL);
    iface_check(ctx, error == 1, "stop removes a pending callout");
    (void)i->callout_stop_safe(&c, CS_DRAIN, NULL);
    iface_check(ctx, !callout_pending(&c), "stopped callout not queued");
    iface_check(ctx, atomic_load_acq_int(&fired) == 1,
        "cancelled callout did not execute");
out:
    /* Cancellation must drain even an already-fired or still-pending timer. */
    (void)i->callout_stop_safe(&c, CS_DRAIN, NULL);
    if (stop != 0)
        return (stop);
    return (0);
}

static void
ia_sleep_wake(void *arg)
{
    bool *ready = arg;

    /* callout_init_mtx holds the same interlock as the sleeping thread. */
    *ready = true;
    wakeup(arg);
}

static int
ia_sleep(struct iface_context *ctx)
{
    struct mtx lock;
    struct callout c;
    bool ready = false;
    int channel, error;
    sbintime_t duration;
    uint64_t now, left;

    now = ia_now();
    if (now >= ctx->deadline_ns) {
        ia_errno(ctx, ETIMEDOUT, 0, "sleep deadline already expired");
        return (0);
    }
    duration = (sbintime_t)(MIN(ctx->deadline_ns - now, 1000000ULL) *
        (uint64_t)SBT_1S / 1000000000ULL);
    if (duration == 0)
        duration = 1;
    mtx_init(&lock, "iface sleep", NULL, MTX_DEF);
    error = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error == 0)
        error = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0) {
        mtx_destroy(&lock);
        return (error);
    }
    mtx_lock(&lock);
    error = ctx->imports->_sleep(&channel, &lock.lock_object,
        PWAIT | PCATCH, "ifacewait", duration, 0, 0);
    iface_check(ctx, mtx_owned(&lock), "_sleep reacquires caller mutex");
    ia_errno(ctx, error, EWOULDBLOCK, "_sleep finite timeout errno");
    now = ia_now();
    if (now >= ctx->deadline_ns) {
        mtx_unlock(&lock);
        mtx_destroy(&lock);
        ia_errno(ctx, ETIMEDOUT, 0, "no deadline remains for wakeup contract");
        return (0);
    }
    left = ctx->deadline_ns - now;
    duration = (sbintime_t)((left / 1000000000ULL) * SBT_1S +
        (left % 1000000000ULL) * SBT_1S / 1000000000ULL);
    if (duration == 0)
        duration = 1;
    callout_init_mtx(&c, &lock, 0);
    callout_reset_sbt(&c, SBT_1MS, 0, ia_sleep_wake, &ready, 0);
    error = ctx->imports->_sleep(&ready, &lock.lock_object,
        PWAIT | PCATCH, "ifacewake", duration, 0, 0);
    iface_check(ctx, mtx_owned(&lock), "woken _sleep reacquires mutex");
    ia_errno(ctx, error, 0, "_sleep returns success after interlocked wakeup");
    iface_check(ctx, ready, "_sleep observed native callback wakeup");
    mtx_unlock(&lock);
    callout_drain(&c);
    mtx_destroy(&lock);
    return (0);
}

static int
ia_memory(const char *id, struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    unsigned char *p;
    vm_paddr_t pa;
    vm_page_t m, native;
    lkl_u64 addr;
    size_t n;
    int error;

    if (IA_IS(PHYS_TO_VM_PAGE) || IA_IS(free)) {
        p = (i->malloc)(PAGE_SIZE, i->m_lkl, M_NOWAIT | M_ZERO);
        if (!iface_check(ctx, p != NULL, "NOWAIT malloc fixture unavailable")) {
            ctx->result->observed_errno = ENOMEM;
            return (0);
        }
        error = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
        if (error == 0)
            error = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
        if (error != 0) {
            i->free(p, i->m_lkl);
            return (error);
        }
        for (n = 0; n < PAGE_SIZE; n++) {
            if (!iface_check(ctx, p[n] == 0, "zeroed malloc byte"))
                break;
        }
        if (IA_IS(PHYS_TO_VM_PAGE)) {
            pa = pmap_kextract((vm_offset_t)p);
            native = PHYS_TO_VM_PAGE(pa);
            m = i->PHYS_TO_VM_PAGE(pa);
            if (iface_check(ctx, m == native,
                "physical translation identifies live allocated page"))
                iface_check(ctx, VM_PAGE_TO_PHYS(m) == trunc_page(pa),
                    "physical translation round trip");
        }
        memset(p, 0x5a, PAGE_SIZE);
        i->free(p, i->m_lkl);
        iface_check(ctx, curthread == ctx->td, "free returns in caller context");
        return (0);
    }
    if (!iface_check(ctx, i->kernel_arena != NULL &&
        *i->kernel_arena == kernel_arena && kernel_arena != NULL,
        "kernel_arena names live native arena"))
        return (0);
    addr = i->kmem_malloc(*i->kernel_arena, PAGE_SIZE, M_NOWAIT | M_ZERO);
    if (!iface_check(ctx, addr != 0, "NOWAIT kmem allocation unavailable")) {
        ctx->result->observed_errno = ENOMEM;
        return (0);
    }
    p = (void *)(uintptr_t)addr;
    error = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error == 0)
        error = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0) {
        i->kmem_free(*i->kernel_arena, addr, PAGE_SIZE);
        return (error);
    }
    iface_check(ctx, (addr & PAGE_MASK) == 0, "kmem page alignment");
    for (n = 0; n < PAGE_SIZE; n++) {
        if (!iface_check(ctx, p[n] == 0, "kmem M_ZERO byte"))
            break;
    }
    p[0] = 0x35;
    p[PAGE_SIZE - 1] = 0xa7;
    iface_check(ctx, p[0] == 0x35 && p[PAGE_SIZE - 1] == 0xa7,
        "kmem allocation is writable across page");
    i->kmem_free(*i->kernel_arena, addr, PAGE_SIZE);
    iface_check(ctx, curthread == ctx->td, "kmem_free returns to owner");
    return (0);
}

static int
ia_credential(struct iface_context *ctx)
{
    struct ucred *cred = ctx->td->td_ucred;
    void *held;
#if __FreeBSD_version >= 1400000
    long refs = ctx->td->td_ucredref;
#endif

    held = ctx->imports->crhold(cred);
    IFACE_SHARED_CRHOLD_IDENTITY(ctx, held, cred);
#if __FreeBSD_version >= 1400000
    if (ctx->td->td_realucred == cred)
        iface_check(ctx, ctx->td->td_ucredref == refs + 1,
            "crhold acquires calling-thread credential reference");
#else
    IFACE_SHARED_CRHOLD_REFS(ctx, cred->cr_ref);
#endif
    /* Drop the reference we requested, not a potentially incorrect return. */
    ctx->imports->crfree(cred);
#if __FreeBSD_version >= 1400000
    if (ctx->td->td_realucred == cred)
        iface_check(ctx, ctx->td->td_ucredref == refs,
            "crfree restores calling-thread credential references");
#else
    IFACE_SHARED_CRFREE_REFS(ctx, cred->cr_ref);
#endif
    IFACE_SHARED_CREDENTIAL_IDENTITY(ctx, ctx->td->td_ucred, cred);
    return (0);
}

static int
ia_fpu(const char *id, struct iface_context *ctx)
{
    struct savefpu saved;
    struct savefpu *area;
    char invalid_extension = 0;
    int owned, error;

    if (!iface_check(ctx, (ctx->td->td_pcb->pcb_flags & PCB_KERNFPU) == 0,
        "FPU contract requires ordinary user calling thread"))
        return (0);
    owned = ctx->imports->fpugetregs(ctx->td);
    iface_check(ctx, owned == _MC_FPOWNED_PCB || owned == _MC_FPOWNED_FPU,
        "fpugetregs reports saved PCB or hardware ownership");
#if __FreeBSD_version >= 1400000
    area = get_pcb_user_save_td(ctx->td);
#else
    area = ctx->td->td_pcb->pcb_save;
#endif
    if (!iface_check(ctx, area != NULL &&
        ((uintptr_t)area & (XSAVE_AREA_ALIGN - 1)) == 0,
        "live user FPU save area alignment"))
        return (0);
    iface_check(ctx, (ctx->td->td_pcb->pcb_flags & PCB_USERFPUINITDONE) != 0,
        "fpugetregs materializes user save state");
    if (!IA_IS(fpusetregs))
        return (0);
    memcpy(&saved, area, sizeof(saved));
    error = ctx->imports->fpusetregs(ctx->td, &saved, NULL, 0);
    if (ia_errno(ctx, error, 0, "fpusetregs restores unchanged native image")) {
        (void)ctx->imports->fpugetregs(ctx->td);
        iface_check(ctx, memcmp(area, &saved, sizeof(saved)) == 0,
            "FPU legacy state round trip");
    }
    error = ctx->imports->fpusetregs(ctx->td, &saved, &invalid_extension, 1);
    ia_errno(ctx, error, use_xsave ? EINVAL : EOPNOTSUPP,
        "fpusetregs rejects undersized extended state");
    /* Invalid extended state must not alter the saved user register image. */
    iface_check(ctx, memcmp(area, &saved, sizeof(saved)) == 0,
        "rejected FPU image leaves native state intact");
    return (0);
}

static bool
ia_socket(struct iface_context *ctx, int type, int *fd)
{
    int error;

    error = ctx->imports->kern_socket(ctx->td, AF_INET,
        type | SOCK_NONBLOCK, 0);
    if (!ia_errno(ctx, error, 0, "create private nonblocking IPv4 socket"))
        return (false);
    *fd = (int)ctx->td->td_retval[0];
    return (true);
}

static void
ia_close(struct iface_context *ctx, int fd)
{
    int error;

    if (fd < 0)
        return;
    error = ctx->imports->kern_close(ctx->td, fd);
    if (!iface_check(ctx, error == 0, "close owned native descriptor"))
        ctx->result->observed_errno = error;
}

static bool
ia_bound(struct iface_context *ctx, int fd, struct sockaddr_in *sin)
{
    void *sa = NULL;
    unsigned int len = sizeof(*sin);
    int error;
    bool ok;

    bzero(sin, sizeof(*sin));
    sin->sin_len = sizeof(*sin);
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    error = ctx->imports->kern_bindat(ctx->td, AT_FDCWD, fd, sin);
    if (!ia_errno(ctx, error, 0, "bind private loopback ephemeral address"))
        return (false);
    error = ctx->imports->kern_getsockname(ctx->td, fd, &sa, &len);
    ok = ia_errno(ctx, error, 0, "read back bound native socket address");
    if (ok) {
        ok = iface_check(ctx, sa != NULL && len == sizeof(*sin),
            "getsockname returns complete allocated IPv4 address");
        if (ok) {
            memcpy(sin, sa, sizeof(*sin));
            ok = IFACE_SHARED_BOUND_ADDR(ctx, sin, AF_INET,
                htonl(INADDR_LOOPBACK));
        }
    }
    if (sa != NULL)
        ctx->imports->free_soname(sa);
    return (ok);
}

/* File ownership matches dev_blk_file.c: fget hold, finstall hold, drop both. */
static int
ia_file(const char *id, struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    void *fp = NULL, *again = NULL;
    struct iovec iov;
    struct uio uio;
    unsigned char byte = 0x73;
    int fd = -1, duplicate = -1, error, stop;

    error = i->kern_openat(ctx->td, AT_FDCWD, "/dev/null", UIO_SYSSPACE,
        O_RDWR | O_NONBLOCK | O_CLOEXEC, 0);
    if (!ia_errno(ctx, error, 0, "open native null device without creating a file"))
        return (0);
    fd = (int)ctx->td->td_retval[0];
    stop = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (stop != 0)
        goto out;
    if (IA_IS(kern_openat)) {
        /* Empty path cannot refer to a mutable external filesystem target. */
        error = i->kern_openat(ctx->td, AT_FDCWD, "", UIO_SYSSPACE,
            O_RDONLY | O_NONBLOCK, 0);
        ia_errno(ctx, error, ENOENT, "openat empty pathname must fail");
        if (error == 0)
            ia_close(ctx, (int)ctx->td->td_retval[0]);
    } else if (IA_IS(kern_preadv) || IA_IS(kern_pwritev)) {
        bzero(&uio, sizeof(uio));
        iov.iov_base = &byte;
        iov.iov_len = 1;
        uio.uio_iov = &iov;
        uio.uio_iovcnt = 1;
        uio.uio_resid = 1;
        uio.uio_segflg = UIO_SYSSPACE;
        uio.uio_rw = IA_IS(kern_preadv) ? UIO_READ : UIO_WRITE;
        uio.uio_td = ctx->td;
        if (IA_IS(kern_preadv)) {
            error = i->kern_preadv(ctx->td, fd, &uio, 0);
            if (ia_errno(ctx, error, 0, "preadv null device EOF"))
                IFACE_SHARED_PREAD_EOF(ctx, uio.uio_resid,
                    ctx->td->td_retval[0], byte == 0x73);
            ia_errno(ctx, i->kern_preadv(ctx->td, -1, &uio, 0), EBADF,
                "preadv rejects invalid descriptor");
        } else {
            error = i->kern_pwritev(ctx->td, fd, &uio, 0);
            if (ia_errno(ctx, error, 0, "pwritev null device sink"))
                IFACE_SHARED_PWRITE_TRANSFER(ctx, uio.uio_resid,
                    ctx->td->td_retval[0]);
            ia_errno(ctx, i->kern_pwritev(ctx->td, -1, &uio, 0), EBADF,
                "pwritev rejects invalid descriptor");
        }
    } else if (IA_IS(kern_close)) {
        ia_close(ctx, fd);
        fd = -1;
        ia_errno(ctx, i->kern_close(ctx->td, -1), EBADF,
            "close rejects invalid descriptor");
    } else {
        error = i->fget(ctx->td, fd, NULL, &fp);
        if (!ia_errno(ctx, error, 0, "fget holds live descriptor"))
            goto out;
        IFACE_SHARED_FILE_HOLD(ctx, ((struct file *)fp)->f_count,
            ((struct file *)fp)->f_flag, FREAD | FWRITE);
        if (IA_IS(finstall)) {
            error = i->finstall(ctx->td, fp, &duplicate, O_CLOEXEC, NULL);
            if (!ia_errno(ctx, error, 0, "finstall duplicates held file"))
                goto out;
            error = i->fget(ctx->td, duplicate, NULL, &again);
            if (ia_errno(ctx, error, 0, "resolve installed descriptor"))
                IFACE_SHARED_FINSTALL_IDENTITY(ctx, again, fp);
            if (again != NULL) {
                ia_errno(ctx, (i->fdrop)(again, ctx->td), 0,
                    "drop installed-descriptor lookup hold");
                again = NULL;
            }
        }
        if (IA_IS(fget))
            ia_errno(ctx, i->fget(ctx->td, -1, NULL, &again), EBADF,
                "fget rejects invalid descriptor");
    }
out:
    if (again != NULL)
        (void)(i->fdrop)(again, ctx->td);
    ia_close(ctx, duplicate);
    ia_close(ctx, fd);
    /* For fdrop this is the final reference: exercise native close/free path. */
    if (fp != NULL) {
        error = (i->fdrop)(fp, ctx->td);
        if (IA_IS(fdrop))
            ia_errno(ctx, error, 0, "fdrop releases final native file hold");
        else if (!iface_check(ctx, error == 0, "release final native file hold"))
            ctx->result->observed_errno = error;
    }
    return (stop);
}

static int
ia_network(const char *id, struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct sockaddr_in address, peer;
    struct msghdr msg;
    struct iovec iov;
    struct socket *receive_so;
    struct linger linger;
    unsigned char got[IA_SCRATCH];
    static const char payload[] = "iface datagram";
    void *name = NULL, *accepted_file = NULL;
    unsigned int len;
    vm_map_t map = NULL;
    vm_offset_t user_address = 0;
    void *user_buffer = NULL;
    int fd = -1, other = -1, accepted = -1, error, value, native_queued;
    int stop;

    if (!ia_socket(ctx, IA_IS(kern_accept) || IA_IS(kern_listen) ?
        SOCK_STREAM : SOCK_DGRAM, &fd))
        return (0);
    stop = ia_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (stop == 0)
        stop = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (stop != 0)
        goto out;
    if (IA_IS(kern_socket)) {
        error = i->fget(ctx->td, fd, NULL, &name);
        if (ia_errno(ctx, error, 0, "resolve created socket")) {
            IFACE_SHARED_SOCKET_FILE(ctx, ((struct file *)name)->f_type,
                ((struct file *)name)->f_flag, DTYPE_SOCKET, FNONBLOCK);
            (void)(i->fdrop)(name, ctx->td);
            name = NULL;
        }
        error = i->kern_socket(ctx->td, AF_UNSPEC, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        ia_errno(ctx, error, EAFNOSUPPORT, "socket rejects an invalid address family");
        if (error == 0)
            ia_close(ctx, (int)ctx->td->td_retval[0]);
        goto out;
    }
    if (!ia_bound(ctx, fd, &address))
        goto out;
    if (IA_IS(kern_bindat)) {
        ia_errno(ctx, i->kern_bindat(ctx->td, AT_FDCWD, -1, &address),
            EBADF, "bindat rejects invalid descriptor");
        goto out;
    }
    if (IA_IS(kern_getsockname) || IA_IS(free_soname)) {
        len = sizeof(address);
        error = i->kern_getsockname(ctx->td, -1, &name, &len);
        ia_errno(ctx, error, EBADF, "getsockname rejects invalid descriptor");
        goto out;
    }
    if (IA_IS(kern_getsockopt) || IA_IS(kern_setsockopt)) {
        value = 1;
        error = i->kern_setsockopt(ctx->td, fd, SOL_SOCKET, SO_REUSEADDR,
            &value, UIO_SYSSPACE, sizeof(value));
        if (!ia_errno(ctx, error, 0, "setsockopt SO_REUSEADDR"))
            goto out;
        value = 0;
        len = sizeof(value);
        error = i->kern_getsockopt(ctx->td, fd, SOL_SOCKET, SO_REUSEADDR,
            &value, UIO_SYSSPACE, &len);
        if (ia_errno(ctx, error, 0, "getsockopt reads changed native option"))
            iface_check(ctx, len == sizeof(value) && value != 0,
                "socket option update is observable");
        if (IA_IS(kern_setsockopt))
            error = i->kern_setsockopt(ctx->td, -1, SOL_SOCKET, SO_REUSEADDR,
                &value, UIO_SYSSPACE, sizeof(value));
        else
            error = i->kern_getsockopt(ctx->td, -1, SOL_SOCKET, SO_REUSEADDR,
                &value, UIO_SYSSPACE, &len);
        ia_errno(ctx, error, EBADF, "socket option rejects invalid descriptor");
        goto out;
    }
    if (IA_IS(kern_listen) || IA_IS(kern_accept)) {
        error = i->kern_listen(ctx->td, fd, 1);
        if (!ia_errno(ctx, error, 0, "listen on private nonblocking socket"))
            goto out;
        if (IA_IS(kern_listen)) {
            ia_errno(ctx, i->kern_listen(ctx->td, -1, 1), EBADF,
                "listen rejects invalid descriptor");
            goto out;
        }
        error = i->kern_accept(ctx->td, fd, NULL, NULL, &accepted_file);
        ia_errno(ctx, error, EWOULDBLOCK, "empty nonblocking accept does not sleep");
        if (error == 0) {
            accepted = (int)ctx->td->td_retval[0];
            goto out;
        }
        if (!ia_socket(ctx, SOCK_STREAM, &other))
            goto out;
        /* Abortive close avoids a test-owned TCP TIME_WAIT after cleanup. */
        linger.l_onoff = 1;
        linger.l_linger = 0;
        error = i->kern_setsockopt(ctx->td, other, SOL_SOCKET, SO_LINGER,
            &linger, UIO_SYSSPACE, sizeof(linger));
        if (!ia_errno(ctx, error, 0, "set abortive cleanup before TCP connect"))
            goto out;
        error = i->kern_connectat(ctx->td, AT_FDCWD, other, &address);
        ctx->result->observed_errno = error;
        if (!iface_check(ctx, error == 0 || error == EINPROGRESS,
            "nonblocking loopback TCP connect"))
            goto out;
        do {
            error = i->kern_accept(ctx->td, fd, NULL, NULL, &accepted_file);
            if (error != EWOULDBLOCK)
                break;
        } while (ia_pause(ctx));
        if (!ia_errno(ctx, error, 0, "accept bounded loopback connection"))
            goto out;
        accepted = (int)ctx->td->td_retval[0];
        iface_check(ctx, accepted_file != NULL &&
            ((struct file *)accepted_file)->f_type == DTYPE_SOCKET,
            "accept returns caller-owned native file hold");
        goto out;
    }
    if (!ia_socket(ctx, SOCK_DGRAM, &other) || !ia_bound(ctx, other, &peer))
        goto out;
    error = i->kern_connectat(ctx->td, AT_FDCWD, fd, &peer);
    if (!ia_errno(ctx, error, 0, "connect UDP socket to owned loopback peer"))
        goto out;
    if (IA_IS(kern_connectat)) {
        ia_errno(ctx, i->kern_connectat(ctx->td, AT_FDCWD, -1, &peer),
            EBADF, "connectat rejects invalid descriptor");
        goto out;
    }
    if (IA_IS(kern_getpeername)) {
        len = sizeof(peer);
        error = i->kern_getpeername(ctx->td, fd, &name, &len);
        if (ia_errno(ctx, error, 0, "getpeername connected UDP peer") &&
            iface_check(ctx, name != NULL && len == sizeof(peer),
                "getpeername allocated address length")) {
            struct sockaddr_in *sin = name;
            IFACE_SHARED_PEER_ENDPOINT(ctx, sin->sin_family == peer.sin_family &&
                sin->sin_port == peer.sin_port &&
                sin->sin_addr.s_addr == peer.sin_addr.s_addr);
        }
        if (name != NULL) {
            i->free_soname(name);
            name = NULL;
        }
        len = sizeof(peer);
        ia_errno(ctx, i->kern_getpeername(ctx->td, other, &name, &len),
            ENOTCONN, "getpeername rejects unconnected UDP endpoint");
        goto out;
    }
    if (IA_IS(kern_shutdown)) {
        error = i->kern_shutdown(ctx->td, fd, SHUT_RDWR);
        if (ia_errno(ctx, error, 0, "shutdown connected native socket")) {
            error = i->fget(ctx->td, fd, NULL, &name);
            if (ia_errno(ctx, error, 0, "inspect shut-down socket")) {
                struct socket *so = ((struct file *)name)->f_data;
                SOCKBUF_LOCK(&so->so_snd);
                iface_check(ctx, (so->so_snd.sb_state & SBS_CANTSENDMORE) != 0,
                    "shutdown disables native send buffer");
                SOCKBUF_UNLOCK(&so->so_snd);
                SOCKBUF_LOCK(&so->so_rcv);
                iface_check(ctx, (so->so_rcv.sb_state & SBS_CANTRCVMORE) != 0,
                    "shutdown disables native receive buffer");
                SOCKBUF_UNLOCK(&so->so_rcv);
                (void)(i->fdrop)(name, ctx->td);
                name = NULL;
            }
        }
        ia_errno(ctx, i->kern_shutdown(ctx->td, -1, SHUT_RDWR), EBADF,
            "shutdown rejects invalid descriptor");
        goto out;
    }
    /* kern_recvit uses user iovecs even with its msghdr in SYSSPACE.
     * Own a user mapping in the empty child; the ioctl's scratch belongs to
     * a different address space and must never be copied or overwritten. */
    if (!iface_check(ctx, curthread == ctx->td &&
        curproc->p_vmspace != NULL && curproc->p_vmspace != proc0.p_vmspace &&
        curproc->p_vmspace->vm_refcnt == 1 &&
        !curproc->p_vmspace->vm_map.system_map,
        "UDP readback requires the child's private user address space"))
        goto out;
    map = &curproc->p_vmspace->vm_map;
    user_address = round_page(vm_map_min(map)) + PAGE_SIZE;
    error = vm_map_find(map, NULL, 0, &user_address, PAGE_SIZE, 0,
        VMFS_ANY_SPACE, VM_PROT_READ | VM_PROT_WRITE,
        VM_PROT_READ | VM_PROT_WRITE, 0);
    if (!iface_check(ctx, error == KERN_SUCCESS,
        "allocate private child user receive page")) {
        ctx->result->observed_errno = ENOMEM;
        map = NULL;
        goto out;
    }
    user_buffer = (void *)(uintptr_t)user_address;
    memset(got, 0x73, sizeof(got));
    if (!ia_errno(ctx, copyout(got, user_buffer, sizeof(got)), 0,
        "prefault private child user receive page"))
        goto out;
    stop = ia_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (stop != 0)
        goto out;
    bzero(&msg, sizeof(msg));
    iov.iov_base = user_buffer;
    iov.iov_len = sizeof(payload);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_flags = MSG_DONTWAIT;
    ia_errno(ctx, i->kern_recvit(ctx->td, other, &msg, UIO_SYSSPACE, NULL),
        EWOULDBLOCK, "empty nonblocking UDP receive");
    iov.iov_base = __DECONST(char *, payload);
    error = i->kern_sendit(ctx->td, fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL,
        NULL, UIO_SYSSPACE);
    if (!ia_errno(ctx, error, 0, "send real UDP payload to private peer"))
        goto out;
    iface_check(ctx, ctx->td->td_retval[0] == sizeof(payload),
        "sendit reports exact payload length");
    do {
        value = 0;
        error = i->kern_ioctl(ctx->td, other, FIONREAD, &value);
        if (error != 0 || value != 0)
            break;
    } while (ia_pause(ctx));
    if (!ia_errno(ctx, error, 0, "FIONREAD reads native receive queue"))
        goto out;
    error = i->fget(ctx->td, other, NULL, &name);
    if (!ia_errno(ctx, error, 0, "hold private receive socket for queue oracle"))
        goto out;
    receive_so = ((struct file *)name)->f_data;
    SOCKBUF_LOCK(&receive_so->so_rcv);
    native_queued = sbavail(&receive_so->so_rcv);
#if __FreeBSD_version >= 1400000
    native_queued -= receive_so->so_rcv.sb_ctl;
#endif
    SOCKBUF_UNLOCK(&receive_so->so_rcv);
    (void)(i->fdrop)(name, ctx->td);
    name = NULL;
    /* 11.4 soo_ioctl includes the queued sockaddr; 14.4 subtracts sb_ctl.
     * Compare against that tier's live queue rather than payload length. */
    if (!iface_check(ctx, value == native_queued &&
        value >= (int)sizeof(payload), "FIONREAD disagrees with native receive accounting"))
        goto out;
    iov.iov_base = user_buffer;
    iov.iov_len = sizeof(payload);
    msg.msg_flags = MSG_DONTWAIT;
    error = i->kern_recvit(ctx->td, other, &msg, UIO_SYSSPACE, NULL);
    if (ia_errno(ctx, error, 0, "receive native UDP payload in user memory")) {
        iface_check(ctx, ctx->td->td_retval[0] == sizeof(payload),
            "recvit reports exact payload length");
        error = copyin(user_buffer, got, sizeof(payload));
        if (ia_errno(ctx, error, 0, "read back received user payload"))
            iface_check(ctx, memcmp(got, payload, sizeof(payload)) == 0,
                "native UDP payload round trip");
    }
    if (IA_IS(kern_ioctl))
        error = i->kern_ioctl(ctx->td, -1, FIONREAD, &value);
    else if (IA_IS(kern_sendit))
        error = i->kern_sendit(ctx->td, -1, &msg,
            MSG_DONTWAIT | MSG_NOSIGNAL, NULL, UIO_SYSSPACE);
    else
        error = i->kern_recvit(ctx->td, -1, &msg, UIO_SYSSPACE, NULL);
    ia_errno(ctx, error, EBADF, "socket I/O rejects invalid descriptor");
out:
    if (name != NULL)
        i->free_soname(name);
    /* Reset the active TCP peer before closing the accepted side. */
    ia_close(ctx, other);
    ia_close(ctx, accepted);
    if (accepted_file != NULL)
        (void)(i->fdrop)(accepted_file, ctx->td);
    ia_close(ctx, fd);
    if (map != NULL)
        iface_check(ctx, vm_map_remove(map, user_address,
            user_address + PAGE_SIZE) == KERN_SUCCESS,
            "remove private child user receive page");
    return (stop);
}

/* run_retired suppresses isolation's pre-acquisition gates. All resource
 * stages above are published with real resources live, and FINISH is only
 * published here once the native supervisor has actually reaped the child. */
static int
ia_native_retire(struct iface_context *ctx)
{
    return (ia_checkpoint(ctx, IFACE_CASE_FINISH));
}

static void ia_shm_info(struct iface_context *);
static void ia_shm_map_case(struct iface_context *);
static void ia_shm_unmap_case(struct iface_context *);
static void ia_shm_kextract_case(struct iface_context *);
static void ia_m_get2_case(struct iface_context *);
static void ia_smp_case(struct iface_context *);
static void ia_shm_create_case(struct iface_context *);
struct ia_shm;
static bool ia_b4_create(struct iface_context *, struct ia_shm *);
static bool ia_b4_bytes(struct iface_context *, struct ia_shm *, size_t, size_t, int);
static void ia_kern_ftruncate_case(struct iface_context *);
static void ia_kq_case(struct iface_context *);
static void ia_relay_socketpair_case(struct iface_context *);
static void ia_relay_writev_case(struct iface_context *);
static void ia_relay_readv_case(struct iface_context *);

static int
ia_native_child(struct iface_context *ctx)
{
    const char *id = ctx->result->id;
    u_int critical = curthread->td_critnest;
    int error;
#ifdef VIMAGE
    struct vnet *target = curvnet != NULL ? curvnet : vnet0;

    if (!iface_check(ctx, target != NULL &&
        target->vnet_magic_n == VNET_MAGIC_N,
        "owned native worker VNET context is invalid"))
        return (ENXIO);
    CURVNET_SET_QUIET(target);
#endif
    error = ia_checkpoint(ctx, IFACE_CASE_SETUP);
    if (error == 0) {
        if (IA_IS(kern_openat) || IA_IS(kern_close) || IA_IS(kern_preadv) ||
            IA_IS(kern_pwritev) || IA_IS(fget) || IA_IS(fdrop) || IA_IS(finstall))
            error = ia_file(id, ctx);
        else if (IA_IS(shm_file_info))
            ia_shm_info(ctx);
        else if (IA_IS(shm_map))
            ia_shm_map_case(ctx);
        else if (IA_IS(shm_unmap))
            ia_shm_unmap_case(ctx);
        else if (IA_IS(pmap_kextract))
            ia_shm_kextract_case(ctx);
        else if (IA_IS(m_get2))
            ia_m_get2_case(ctx);
        else if (IA_IS(smp_rendezvous))
            ia_smp_case(ctx);
        else if (IA_IS(shm_create))
            ia_shm_create_case(ctx);
        else if (IA_IS(kern_ftruncate))
            ia_kern_ftruncate_case(ctx);
        else if (IA_IS(kq_op))
            ia_kq_case(ctx);
        else if (IA_IS(kern_socketpair))
            ia_relay_socketpair_case(ctx);
        else if (IA_IS(kern_writev))
            ia_relay_writev_case(ctx);
        else if (IA_IS(kern_readv))
            ia_relay_readv_case(ctx);
        else
            error = ia_network(id, ctx);
    }
    iface_check(ctx, ctx->td == curthread &&
        curthread->td_critnest == critical,
        "owned native callback restores worker critical nesting");
#ifdef VIMAGE
    if (!iface_check(ctx, curvnet == target,
        "owned native callback restores worker VNET scope"))
        curvnet = target;
    CURVNET_RESTORE();
#endif
    return (error);
}

/*
 * Exercise the optional native affinity import on the test module's own
 * persistent supervisor, not a caller thread or an LKL endpoint.  The kernel
 * swaps td_cpuset under the thread lock; this thread reads back its own set
 * after each call and restores its original mask before the job completes.
 */
static int
ia_cpuset_owned(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = curthread;
    cpuset_t original, one, empty;
    int cpu, error, restore;

    if (!iface_check(ctx, td == ctx->td && td->td_cpuset != NULL,
        "affinity case did not run in its owned native thread"))
        return (0);
    if (!iface_check(ctx, i->cpuset_setthread != NULL &&
        (void *)i->cpuset_setthread == (void *)cpuset_setthread &&
        sizeof(cpuset_t) <= 256,
        "affinity import is not the native cpuset_setthread or its mask exceeds the core buffer"))
        return (0);

    CPU_COPY(&td->td_cpuset->cs_mask, &original);
    cpu = CPU_FFS(&original) - 1;
    if (!iface_check(ctx, cpu >= 0 && cpu < CPU_SETSIZE,
        "owned thread has no valid original CPU affinity"))
        return (0);
    CPU_ZERO(&one);
    CPU_SET(cpu, &one);
    CPU_ZERO(&empty);
    if (ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return (0);
    error = i->cpuset_setthread(td->td_tid, &empty);
    ia_errno(ctx, error, EDEADLK, "empty affinity mask must be refused");
    iface_check(ctx, CPU_CMP(&td->td_cpuset->cs_mask, &original) == 0,
        "refused affinity update changed the owned thread's mask");

    error = i->cpuset_setthread(td->td_tid, &one);
    ia_errno(ctx, error, 0, "one-bit affinity update on the owned native thread");
    if (error == 0)
        iface_check(ctx, CPU_COUNT(&td->td_cpuset->cs_mask) == 1 &&
            CPU_CMP(&td->td_cpuset->cs_mask, &one) == 0,
            "native thread mask did not become exactly the requested CPU");
    restore = i->cpuset_setthread(td->td_tid, &original);
    ia_errno(ctx, restore, 0, "restore the owned native thread's affinity");
    if (restore == 0)
        iface_check(ctx, CPU_CMP(&td->td_cpuset->cs_mask, &original) == 0,
            "owned thread affinity did not return to its original mask");
    return (0);
}

/*
 * The optional i386 TLS-base imports (lkl_kimports.h update_gdt_fsbase / update_gdt_gsbase): the native sys_machdep.c functions, global text on 14.4, 11.4 and 11.0.
 * On the test module's own persistent supervisor (pinned to its CPU for the duration): the import writes the 32-bit base of this CPU's GUFS32 / GUGS32 descriptor
 * when asked for the running thread, does nothing for any other thread, and the original base is restored afterwards.
 */
extern void update_gdt_fsbase(struct thread *td, uint32_t base);
extern void update_gdt_gsbase(struct thread *td, uint32_t base);

static uint32_t
ia_sd_base(const struct user_segment_descriptor *sd)
{
    return ((uint32_t)sd->sd_lobase | ((uint32_t)sd->sd_hibase << 24));
}

static int
ia_gdt_owned(struct iface_context *ctx, int gs)
{
    const struct lkl_kimports *i = ctx->imports;
    void (*fn)(void *, lkl_u32) = gs ? i->update_gdt_gsbase : i->update_gdt_fsbase;
    struct thread *td = curthread;
    struct user_segment_descriptor *sd;
    uint32_t original, other;

    if (!iface_check(ctx, td == ctx->td, "TLS-base case did not run in its owned native thread"))
        return (0);
    if (!iface_check(ctx, fn != NULL &&
        (void *)fn == (void *)(gs ? update_gdt_gsbase : update_gdt_fsbase),
        "TLS-base import is not the native update_gdt_{fs,gs}base"))
        return (0);
    if (ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return (0);
    sched_pin();
    sd = gs ? PCPU_GET(gs32p) : PCPU_GET(fs32p);
    if (!iface_check(ctx, sd != NULL, "this CPU has no per-CPU 32-bit TLS descriptor")) {
        sched_unpin();
        return (0);
    }
    original = ia_sd_base(sd);
    fn(td, 0x12345678u);
    iface_check(ctx, ia_sd_base(sd) == 0x12345678u,
        "update_gdt_base(curthread) did not write the requested base into this CPU's descriptor");
    fn(td, 0xa0b0c0d0u);
    iface_check(ctx, ia_sd_base(sd) == 0xa0b0c0d0u,
        "update_gdt_base(curthread) second update (high base byte) is wrong");
    other = ia_sd_base(sd);
    iface_check(ctx, (td->td_pcb->pcb_flags & PCB_FULL_IRET) != 0,
        "update_gdt_base(curthread) must leave PCB_FULL_IRET set (the next return to user mode reloads the segment registers)");
    fn(&thread0, 0x01020304u);
    iface_check(ctx, ia_sd_base(sd) == other,
        "update_gdt_base for a thread that is not running must leave the descriptor alone");
    fn(td, original);
    iface_check(ctx, ia_sd_base(sd) == original, "could not restore the original TLS descriptor base");
    sched_unpin();
    return (0);
}

static int
ia_gdt_fs_owned(struct iface_context *ctx)
{
    return (ia_gdt_owned(ctx, 0));
}

static int
ia_gdt_gs_owned(struct iface_context *ctx)
{
    return (ia_gdt_owned(ctx, 1));
}

/*
 * The optional shared-memory window imports (lkl_kimports.h shm_map / shm_unmap / pmap_kextract / m_get2 / shm_file_info), exercised on the real FreeBSD
 * objects of the test module's own empty native child (run_retired): an anonymous DTYPE_SHM object made with kern_shm_open(SHM_ANON) + kern_ftruncate, and its
 * file reached through fget.  Every observation is checked against an INDEPENDENT view: fstat / F_GETFL for the file facts, vm_page_lookup on the object and a
 * pmap_quick_enter_page window for the physical aliasing, the object's reference count and shm_kmappings for the mapping accounting, vm_map_lookup_entry
 * on kernel_map for the mapping itself, and the UMA zone counters for the mbuf lifetime.  Nothing here compares a result with itself.
 */
#define IA_SHM_SIZE	((off_t)(2 * PAGE_SIZE + 512))	/* the file size; the object spans round_page() = 3 pages */
#define IA_SHM_SPAN	((size_t)(3 * PAGE_SIZE))
#define IA_SHM_MAPS	4

struct ia_shm {
    int fd;
    struct file *fp;
    struct shmfd *shmfd;
    vm_object_t obj;
    void *mem[IA_SHM_MAPS];
    size_t len[IA_SHM_MAPS];
};

static unsigned char
ia_shm_byte(size_t i)
{
    return ((unsigned char)((i * 131 + 7) ^ (i >> 8)));
}

static void
ia_shm_fill(volatile unsigned char *p, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        p[i] = ia_shm_byte(i);
}

static bool
ia_shm_expect(const volatile unsigned char *p, size_t base, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (p[i] != ia_shm_byte(base + i))
            return (false);
    return (true);
}

/* Anonymous shared-memory object of `size` bytes and its held struct file. */
static bool
ia_shm_create(struct iface_context *ctx, struct ia_shm *s, off_t size)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    int error;

    memset(s, 0, sizeof(*s));
    s->fd = -1;
    error = kern_shm_open(td, SHM_ANON, O_RDWR | O_CREAT, 0600, NULL);
    if (!ia_errno(ctx, error, 0, "create an anonymous FreeBSD shared-memory object"))
        return (false);
    s->fd = (int)td->td_retval[0];
    error = kern_ftruncate(td, s->fd, size);
    if (!ia_errno(ctx, error, 0, "size the shared-memory object"))
        return (false);
    error = i->fget(td, s->fd, NULL, (void **)&s->fp);
    if (!ia_errno(ctx, error, 0, "fget the shared-memory file"))
        return (false);
    if (!iface_check(ctx, s->fp->f_type == DTYPE_SHM && s->fp->f_data != NULL,
        "the descriptor is not a DTYPE_SHM file"))
        return (false);
    s->shmfd = s->fp->f_data;
    s->obj = s->shmfd->shm_object;
    return (true);
}

static u_int
ia_shm_refs(struct ia_shm *s)
{
    u_int refs;

    VM_OBJECT_RLOCK(s->obj);
    refs = (u_int)s->obj->ref_count;
    VM_OBJECT_RUNLOCK(s->obj);
    return (refs);
}

/* kmappings is only changed under the object lock, which is also what we read it under. */
static int
ia_shm_kmappings(struct ia_shm *s)
{
    int n;

    VM_OBJECT_RLOCK(s->obj);
    n = s->shmfd->shm_kmappings;
    VM_OBJECT_RUNLOCK(s->obj);
    return (n);
}

static vm_page_t
ia_shm_page(struct ia_shm *s, vm_pindex_t pindex)
{
    vm_page_t m;

    VM_OBJECT_RLOCK(s->obj);
    m = vm_page_lookup(s->obj, pindex);
    VM_OBJECT_RUNLOCK(s->obj);
    return (m);
}

/* Is `kva` inside a kernel_map entry, and which object backs that entry? */
static bool
ia_kva_entry(vm_offset_t kva, vm_object_t *objp)
{
    vm_map_entry_t entry;
    bool found;

    vm_map_lock_read(kernel_map);
    found = vm_map_lookup_entry(kernel_map, kva, &entry) != 0;
    if (objp != NULL)
        *objp = found && (entry->eflags & MAP_ENTRY_IS_SUB_MAP) == 0 ? entry->object.vm_object : NULL;
    vm_map_unlock_read(kernel_map);
    return (found);
}

static void
ia_shm_forget(struct ia_shm *s, void *mem)
{
    int n;

    for (n = 0; n < IA_SHM_MAPS; n++)
        if (s->mem[n] == mem)
            s->mem[n] = NULL;
}

static int
ia_shm_map(struct iface_context *ctx, struct ia_shm *s, size_t size, off_t offset, void **memp)
{
    int error, n;

    *memp = NULL;
    error = ctx->imports->shm_map(s->fp, size, offset, memp);
    if (error == 0)
        for (n = 0; n < IA_SHM_MAPS; n++)
            if (s->mem[n] == NULL) {
                s->mem[n] = *memp;
                s->len[n] = size;
                break;
            }
    return (error);
}

static int
ia_shm_unmap(struct iface_context *ctx, struct ia_shm *s, void *mem, size_t size)
{
    int error;

    error = ctx->imports->shm_unmap(s->fp, mem, size);
    if (error == 0)
        ia_shm_forget(s, mem);
    return (error);
}

static void
ia_shm_destroy(struct iface_context *ctx, struct ia_shm *s)
{
    int n;

    for (n = 0; n < IA_SHM_MAPS; n++)
        if (s->mem[n] != NULL)
            (void)ctx->imports->shm_unmap(s->fp, s->mem[n], s->len[n]);
    if (s->fp != NULL)
        (void)(ctx->imports->fdrop)(s->fp, ctx->td);
    ia_close(ctx, s->fd);
}

/* A held struct file for an arbitrary descriptor. */
static bool
ia_shm_hold(struct iface_context *ctx, int fd, struct file **fpp)
{
    return (ia_errno(ctx, ctx->imports->fget(ctx->td, fd, NULL, (void **)fpp), 0, "fget a native descriptor"));
}

/* The size and open mode of the descriptor, from fstat and F_GETFL, which share no code with the import. */
static bool
ia_shm_stat(struct iface_context *ctx, int fd, off_t *size, int *accmode)
{
    struct stat sb;
    int error;

    error = kern_fstat(ctx->td, fd, &sb);
    if (!ia_errno(ctx, error, 0, "fstat the shared-memory descriptor"))
        return (false);
    *size = sb.st_size;
    error = kern_fcntl(ctx->td, fd, F_GETFL, 0);
    if (!ia_errno(ctx, error, 0, "F_GETFL the shared-memory descriptor"))
        return (false);
    *accmode = (int)ctx->td->td_retval[0] & O_ACCMODE;
    return (true);
}

static void
ia_shm_info(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct ia_shm s;
    struct file *nfp = NULL, *other = NULL;
    lkl_u64 size;
    lkl_u32 flags;
    off_t fsize;
    int accmode, error, nfd = -1, vfd = -1, sfd = -1;

    if (!ia_shm_create(ctx, &s, IA_SHM_SIZE))
        goto out;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;

    size = ~0ULL;
    flags = 0xff00u;
    error = i->shm_file_info(s.fp, &size, &flags);
    ia_errno(ctx, error, 0, "shm_file_info of a writable shared-memory file");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode)) {
        iface_check(ctx, size == (lkl_u64)fsize && size == (lkl_u64)IA_SHM_SIZE,
            "shm_file_info size is not the object's fstat size");
        iface_check(ctx, accmode == O_RDWR && flags == 1u,
            "writable shared-memory file must report exactly bit 0 (F_GETFL says O_RDWR)");
    }

    iface_check(ctx, FFLAGS(O_RDWR) == (FREAD | FWRITE) && FFLAGS(O_RDONLY) == FREAD &&
        (s.fp->f_flag & (FREAD | FWRITE)) == (FREAD | FWRITE) && s.fp->f_type == DTYPE_SHM,
        "FWRITE / FREAD / DTYPE_SHM are not the native file flags and type of an O_RDWR shared-memory descriptor");

    /* The size is read live: a grown object reports its new size. */
    error = kern_ftruncate(td, s.fd, (off_t)(5 * PAGE_SIZE + 17));
    ia_errno(ctx, error, 0, "grow the shared-memory object");
    size = 0;
    flags = 0;
    error = i->shm_file_info(s.fp, &size, &flags);
    ia_errno(ctx, error, 0, "shm_file_info after growing");
    iface_check(ctx, size == (lkl_u64)(5 * PAGE_SIZE + 17) && flags == 1u,
        "shm_file_info did not follow the object's new size");

    /* A second file over the same object, opened read-only: bit 0 clear, same size. */
    error = falloc(td, &nfp, &nfd, 0);
    if (ia_errno(ctx, error, 0, "allocate a read-only view file")) {
        shm_hold(s.shmfd);
        finit(nfp, FREAD, DTYPE_SHM, s.shmfd, s.fp->f_ops);
        (void)(i->fdrop)(nfp, td);
        nfp = NULL;
        if (ia_shm_hold(ctx, nfd, &nfp)) {
            size = 0;
            flags = 0xffu;
            error = i->shm_file_info(nfp, &size, &flags);
            ia_errno(ctx, error, 0, "shm_file_info of a read-only shared-memory file");
            iface_check(ctx, size == (lkl_u64)(5 * PAGE_SIZE + 17) && flags == 0u,
                "read-only shared-memory file must report the size and bit 0 clear");
            if (ia_shm_stat(ctx, nfd, &fsize, &accmode))
                iface_check(ctx, accmode == O_RDONLY && (lkl_u64)fsize == size,
                    "the read-only view is not O_RDONLY over the same object");
        }
    }

    /* Files that are not shared memory: EINVAL, and the outputs are not written. */
    error = i->kern_openat(td, AT_FDCWD, "/dev/null", UIO_SYSSPACE, O_RDWR, 0);
    if (ia_errno(ctx, error, 0, "open /dev/null (a vnode file)")) {
        vfd = (int)td->td_retval[0];
        if (ia_shm_hold(ctx, vfd, &other)) {
            size = 0x1234;
            flags = 0x5678u;
            iface_check(ctx, other->f_type == DTYPE_VNODE && (other->f_flag & FWRITE) != 0, "the /dev/null file is not a writable vnode file");
            ia_errno(ctx, i->shm_file_info(other, &size, &flags), EINVAL, "shm_file_info of a vnode file");
            iface_check(ctx, size == 0x1234 && flags == 0x5678u, "a refused shm_file_info wrote its outputs");
            (void)(i->fdrop)(other, td);
            other = NULL;
        }
    }
    error = i->kern_socket(td, AF_INET, SOCK_DGRAM, 0);
    if (ia_errno(ctx, error, 0, "create a datagram socket")) {
        sfd = (int)td->td_retval[0];
        if (ia_shm_hold(ctx, sfd, &other)) {
            size = 0x1234;
            flags = 0x5678u;
            iface_check(ctx, other->f_type == DTYPE_SOCKET, "the datagram socket is not a socket file");
            ia_errno(ctx, i->shm_file_info(other, &size, &flags), EINVAL, "shm_file_info of a socket file");
            iface_check(ctx, size == 0x1234 && flags == 0x5678u, "a refused shm_file_info wrote its outputs");
            (void)(i->fdrop)(other, td);
            other = NULL;
        }
    }
out:
    if (nfp != NULL)
        (void)(i->fdrop)(nfp, td);
    ia_close(ctx, nfd);
    ia_close(ctx, vfd);
    ia_close(ctx, sfd);
    ia_shm_destroy(ctx, &s);
}

static void
ia_shm_map_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct ia_shm s;
    struct file *vfile = NULL;
    vm_object_t backing;
    vm_page_t m;
    void *a, *b, *c, *d;
    volatile unsigned char *window;
    unsigned int before;
    off_t fsize;
    int accmode, error, vfd = -1;

    if (!ia_shm_create(ctx, &s, IA_SHM_SIZE))
        goto out;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;
    before = ia_shm_refs(&s);
    iface_check(ctx, ia_shm_kmappings(&s) == 0, "a fresh object has no kernel mappings");

    error = ia_shm_map(ctx, &s, IA_SHM_SPAN, 0, &a);
    if (!ia_errno(ctx, error, 0, "shm_map the whole object"))
        goto out;
    iface_check(ctx, ((uintptr_t)a & PAGE_MASK) == 0 && (vm_offset_t)a >= VM_MIN_KERNEL_ADDRESS,
        "offset 0 must map at a page-aligned kernel address");
    iface_check(ctx, ia_kva_entry((vm_offset_t)a, &backing) && backing == s.obj,
        "the returned address is not a kernel_map entry backed by the object");
    iface_check(ctx, ia_shm_kmappings(&s) == 1 && ia_shm_refs(&s) == before + 1,
        "shm_map must take exactly one kernel mapping and one object reference");
    m = ia_shm_page(&s, 0);
    iface_check(ctx, m != NULL, "the object's first page is resident (wired) after shm_map");

    /* The window is the object: bytes written through the kernel address are the object's bytes. */
    ia_shm_fill(a, (size_t)IA_SHM_SIZE);
    error = ia_shm_map(ctx, &s, IA_SHM_SPAN, 0, &b);
    if (ia_errno(ctx, error, 0, "a second shm_map of the same object")) {
        iface_check(ctx, b != a && ia_shm_kmappings(&s) == 2 && ia_shm_refs(&s) == before + 2,
            "a second mapping is a distinct address with its own reference");
        iface_check(ctx, ia_shm_expect(b, 0, (size_t)IA_SHM_SIZE),
            "bytes written through the first mapping are not visible through the second");
        ((volatile unsigned char *)b)[PAGE_SIZE + 5] ^= 0xff;
        iface_check(ctx, ((volatile unsigned char *)a)[PAGE_SIZE + 5] != ia_shm_byte(PAGE_SIZE + 5),
            "a store through the second mapping is not visible through the first");
        ((volatile unsigned char *)b)[PAGE_SIZE + 5] ^= 0xff;
    }
    /* ...and the physical page behind it, reached with no kernel_map address at all. */
    m = ia_shm_page(&s, 1);
    if (iface_check(ctx, m != NULL && VM_PAGE_TO_PHYS(m) == pmap_kextract((vm_offset_t)a + PAGE_SIZE),
        "the physical page behind the second window page is not the object's page 1")) {
        window = (volatile unsigned char *)pmap_quick_enter_page(m);
        iface_check(ctx, ia_shm_expect(window, PAGE_SIZE, PAGE_SIZE),
            "the object's page 1 does not hold the bytes written through the kernel mapping");
        pmap_quick_remove_page((vm_offset_t)window);
    }

    /* A byte offset inside the object: the address keeps the sub-page offset, the bytes are the object's. */
    error = ia_shm_map(ctx, &s, 0x100, (off_t)(PAGE_SIZE + 0x40), &c);
    if (ia_errno(ctx, error, 0, "shm_map at a non-page offset")) {
        iface_check(ctx, ((uintptr_t)c & PAGE_MASK) == 0x40 &&
            ia_shm_expect((volatile unsigned char *)c, PAGE_SIZE + 0x40, 0x100),
            "an offset mapping keeps the sub-page offset and the object's bytes");
        ia_errno(ctx, ia_shm_unmap(ctx, &s, c, 0x100), 0, "unmap the offset mapping with its own (address, size)");
    }

    /* The object's limits (uipc_shm.c: offset >= size, or offset + size beyond round_page(size)). */
    d = (void *)0x1234;
    ia_errno(ctx, ia_shm_map(ctx, &s, IA_SHM_SPAN + 1, 0, &d), EINVAL, "shm_map beyond the rounded object size");
    iface_check(ctx, d == NULL || d == (void *)0x1234, "a refused shm_map must not return an address");
    ia_errno(ctx, ia_shm_map(ctx, &s, 1, IA_SHM_SIZE, &d), EINVAL, "shm_map at an offset at or beyond the file size");
    ia_errno(ctx, ia_shm_map(ctx, &s, IA_SHM_SPAN, (off_t)(2 * PAGE_SIZE), &d), EINVAL,
        "shm_map whose offset + size ends beyond the object");
    iface_check(ctx, ia_shm_kmappings(&s) == 2 && ia_shm_refs(&s) == before + 2,
        "refused shm_map calls must leave the mapping accounting unchanged");
    error = i->kern_openat(td, AT_FDCWD, "/dev/null", UIO_SYSSPACE, O_RDWR, 0);
    if (ia_errno(ctx, error, 0, "open /dev/null (a vnode file)")) {
        vfd = (int)td->td_retval[0];
        if (ia_shm_hold(ctx, vfd, &vfile)) {
            d = NULL;
            ia_errno(ctx, i->shm_map(vfile, PAGE_SIZE, 0, &d), EINVAL, "shm_map of a file that is not shared memory");
            (void)(i->fdrop)(vfile, td);
        }
    }

    /* While mapped the object cannot shrink; after the last shm_unmap it can. */
    error = kern_ftruncate(td, s.fd, (off_t)PAGE_SIZE);
    ia_errno(ctx, error, EBUSY, "shrinking a kernel-mapped object must be refused");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
        iface_check(ctx, fsize == IA_SHM_SIZE, "the refused shrink changed the object size");
    ia_errno(ctx, ia_shm_unmap(ctx, &s, b, IA_SHM_SPAN), 0, "shm_unmap the second mapping");
    error = kern_ftruncate(td, s.fd, (off_t)PAGE_SIZE);
    ia_errno(ctx, error, EBUSY, "one mapping is still enough to refuse the shrink");
    ia_errno(ctx, ia_shm_unmap(ctx, &s, a, IA_SHM_SPAN), 0, "shm_unmap the first mapping");
    iface_check(ctx, ia_shm_kmappings(&s) == 0 && ia_shm_refs(&s) == before,
        "all mappings gone: kmappings 0 and the object reference count back to its original value");
    error = kern_ftruncate(td, s.fd, (off_t)PAGE_SIZE);
    ia_errno(ctx, error, 0, "shrink after the last shm_unmap");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
        iface_check(ctx, fsize == PAGE_SIZE, "the shrink did not take effect");
    ia_errno(ctx, ia_shm_map(ctx, &s, 2 * PAGE_SIZE, 0, &d), EINVAL, "the shrunk object no longer maps two pages");
    if (ia_errno(ctx, ia_shm_map(ctx, &s, PAGE_SIZE, 0, &d), 0, "the shrunk object still maps its page"))
        ia_errno(ctx, ia_shm_unmap(ctx, &s, d, PAGE_SIZE), 0, "unmap the shrunk object's mapping");
    /* A mapping at an OFFSET inside a large memfd object (the bridge's memfd chunking): a 64 KiB window at 64 KiB of a 1 MiB shm_create object. */
    {
        struct ia_shm big;
        void *w, *whole;
        size_t k;
        bool same = true;

        memset(&big, 0, sizeof(big));
        big.fd = -1;
        if (ia_b4_create(ctx, &big)) {
            if (ia_errno(ctx, i->kern_ftruncate(td, big.fd, 1048576), 0, "size the 1 MiB object") &&
                ia_errno(ctx, ia_shm_map(ctx, &big, 65536, 65536, &w), 0, "shm_map a 64 KiB window at offset 64 KiB")) {
                iface_check(ctx, ((uintptr_t)w & PAGE_MASK) == 0 && ia_kva_entry((vm_offset_t)w, &backing) && backing == big.obj,
                    "an offset window is a page-aligned kernel mapping of the object");
                for (k = 0; k < 65536; k++)
                    ((volatile unsigned char *)w)[k] = ia_shm_byte(65536 + k);
                iface_check(ctx, ia_b4_bytes(ctx, &big, 0, 65536, 0), "the bytes before the window must still be zero");
                if (ia_shm_map(ctx, &big, 131072, 0, &whole) == 0) {
                    for (k = 0; k < 65536 && same; k++)
                        same = ((volatile unsigned char *)whole)[65536 + k] == ia_shm_byte(65536 + k) && ((volatile unsigned char *)whole)[k] == 0;
                    iface_check(ctx, same, "the window's bytes are not at offset 64 KiB of the object");
                    ia_errno(ctx, ia_shm_unmap(ctx, &big, whole, 131072), 0, "unmap the whole-range mapping");
                }
                ia_errno(ctx, ia_shm_unmap(ctx, &big, w, 65536), 0, "unmap the offset window");
            }
            ia_errno(ctx, ia_shm_map(ctx, &big, 4096, 1048576, &d), EINVAL, "shm_map at an offset equal to the object size");
            ia_errno(ctx, ia_shm_map(ctx, &big, 65536, 1048576 - 4096, &d), EINVAL, "an offset window that runs past the object");
            if (ia_errno(ctx, ia_shm_map(ctx, &big, 4096, 1048576 - 4096, &w), 0, "the last page of the object maps"))
                ia_errno(ctx, ia_shm_unmap(ctx, &big, w, 4096), 0, "unmap the last page");
        }
        ia_shm_destroy(ctx, &big);
    }
out:
    ia_close(ctx, vfd);
    ia_shm_destroy(ctx, &s);
}

static void
ia_shm_unmap_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct ia_shm s, t;
    struct file *vfile = NULL;
    vm_object_t backing;
    void *a, *c;
    unsigned int before;
    int error, vfd = -1;
    bool second = false;

    memset(&t, 0, sizeof(t));
    t.fd = -1;
    if (!ia_shm_create(ctx, &s, IA_SHM_SIZE))
        goto out;
    second = ia_shm_create(ctx, &t, IA_SHM_SIZE);
    if (!second || ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;
    before = ia_shm_refs(&s);
    if (!ia_errno(ctx, ia_shm_map(ctx, &s, IA_SHM_SPAN, 0, &a), 0, "shm_map the object to unmap"))
        goto out;

    /* The whole entry or nothing: a wrong size, a wrong start, another object's file and a non-shm file are all EINVAL and change nothing. */
    ia_errno(ctx, ia_shm_unmap(ctx, &s, a, 2 * PAGE_SIZE), EINVAL, "shm_unmap of part of the entry");
    ia_errno(ctx, ia_shm_unmap(ctx, &s, (char *)a + PAGE_SIZE, 2 * PAGE_SIZE), EINVAL, "shm_unmap from the middle of the entry");
    ia_errno(ctx, i->shm_unmap(t.fp, a, IA_SHM_SPAN), EINVAL, "shm_unmap through another object's file");
    error = i->kern_openat(td, AT_FDCWD, "/dev/null", UIO_SYSSPACE, O_RDWR, 0);
    if (ia_errno(ctx, error, 0, "open /dev/null (a vnode file)")) {
        vfd = (int)td->td_retval[0];
        if (ia_shm_hold(ctx, vfd, &vfile)) {
            ia_errno(ctx, i->shm_unmap(vfile, a, IA_SHM_SPAN), EINVAL, "shm_unmap through a file that is not shared memory");
            (void)(i->fdrop)(vfile, td);
        }
    }
    iface_check(ctx, ia_kva_entry((vm_offset_t)a, &backing) && backing == s.obj &&
        ia_shm_kmappings(&s) == 1 && ia_shm_refs(&s) == before + 1,
        "refused shm_unmap calls must leave the mapping and its accounting alone");
    iface_check(ctx, ia_shm_kmappings(&t) == 0, "the other object was never mapped");

    /* The real unmap: the kernel_map entry is gone and the object reference and kernel mapping count are released. */
    ia_errno(ctx, ia_shm_unmap(ctx, &s, a, IA_SHM_SPAN), 0, "shm_unmap of the whole entry");
    iface_check(ctx, !ia_kva_entry((vm_offset_t)a, &backing) || backing != s.obj,
        "the kernel_map entry survived shm_unmap");
    iface_check(ctx, ia_shm_kmappings(&s) == 0 && ia_shm_refs(&s) == before,
        "shm_unmap must release the kernel mapping count and the object reference");
    ia_errno(ctx, i->shm_unmap(s.fp, a, IA_SHM_SPAN), EINVAL, "a second shm_unmap of the same address");
    ia_errno(ctx, kern_ftruncate(td, s.fd, (off_t)PAGE_SIZE), 0, "the object can shrink again once unmapped");

    /* An offset mapping is unmapped by the (address, size) that shm_map was given. */
    if (ia_errno(ctx, ia_shm_map(ctx, &t, 0x100, (off_t)(PAGE_SIZE + 0x40), &c), 0, "shm_map at a non-page offset")) {
        ia_errno(ctx, ia_shm_unmap(ctx, &t, c, 0x100), 0, "shm_unmap with the offset address and size");
        iface_check(ctx, ia_shm_kmappings(&t) == 0, "the offset mapping was released");
    }
out:
    ia_close(ctx, vfd);
    if (second)
        ia_shm_destroy(ctx, &t);
    else
        ia_close(ctx, t.fd);
    ia_shm_destroy(ctx, &s);
}

static void
ia_shm_kextract_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct ia_shm s;
    vm_page_t m[3], pm;
    vm_paddr_t pa[3], bpa;
    volatile unsigned char *window;
    unsigned char *buffer = NULL;
    void *a;
    int n;

    if (!iface_check(ctx, (void *)i->pmap_kextract == (void *)pmap_kextract,
        "the import is not the native pmap_kextract"))
        return;
    if (!ia_shm_create(ctx, &s, IA_SHM_SIZE))
        goto out;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;
    if (!ia_errno(ctx, ia_shm_map(ctx, &s, IA_SHM_SPAN, 0, &a), 0, "shm_map the object to translate"))
        goto out;
    ia_shm_fill(a, (size_t)IA_SHM_SIZE);

    /* A wired kernel mapping: each page translates to the physical page the OBJECT holds at that index. */
    for (n = 0; n < 3; n++) {
        m[n] = ia_shm_page(&s, n);
        pa[n] = (vm_paddr_t)i->pmap_kextract((lkl_u64)((vm_offset_t)a + n * PAGE_SIZE));
        iface_check(ctx, m[n] != NULL && pa[n] == VM_PAGE_TO_PHYS(m[n]),
            "pmap_kextract of a window page is not the physical address of the object's page");
        pm = PHYS_TO_VM_PAGE(pa[n]);
        iface_check(ctx, pm == m[n] && pm->object == s.obj && pm->pindex == (vm_pindex_t)n,
            "PHYS_TO_VM_PAGE(pmap_kextract(kva)) is not the object's page at that index");
    }
    iface_check(ctx, pa[0] != pa[1] && pa[1] != pa[2] && pa[0] != pa[2], "three object pages translate to one physical page");
    iface_check(ctx, i->pmap_kextract((lkl_u64)((vm_offset_t)a + PAGE_SIZE + 0x123)) == pa[1] + 0x123,
        "pmap_kextract must keep the offset inside the page");
    /* The bytes at that physical address are the bytes behind the virtual one. */
    if (m[2] != NULL) {
        window = (volatile unsigned char *)pmap_quick_enter_page(PHYS_TO_VM_PAGE(pa[2]));
        iface_check(ctx, ia_shm_expect(window, 2 * PAGE_SIZE, 512),
            "the physical page named by pmap_kextract does not hold the bytes written through the kernel address");
        pmap_quick_remove_page((vm_offset_t)window);
    }

    /* An ordinary wired kernel allocation translates too, and aliases through its physical page. */
    buffer = malloc(PAGE_SIZE, M_TEMP, M_WAITOK | M_ZERO);
    bpa = (vm_paddr_t)i->pmap_kextract((lkl_u64)(vm_offset_t)buffer);
    pm = PHYS_TO_VM_PAGE(bpa);
    iface_check(ctx, pm != NULL && (bpa & PAGE_MASK) == ((vm_offset_t)buffer & PAGE_MASK) &&
        bpa == (vm_paddr_t)pmap_kextract((vm_offset_t)buffer),
        "a malloc buffer must translate to a managed page at the same page offset");
    if (pm != NULL) {
        buffer[0x10] = 0xa5;
        window = (volatile unsigned char *)pmap_quick_enter_page(pm);
        iface_check(ctx, window[((vm_offset_t)buffer & PAGE_MASK) + 0x10] == 0xa5,
            "a store through the malloc address is not visible at its physical page");
        pmap_quick_remove_page((vm_offset_t)window);
    }
    free(buffer, M_TEMP);
    ia_errno(ctx, ia_shm_unmap(ctx, &s, a, IA_SHM_SPAN), 0, "shm_unmap the translated mapping");
out:
    ia_shm_destroy(ctx, &s);
}

static int
ia_shm_zone_cur(void)
{
    return (uma_zone_get_cur(zone_mbuf) + uma_zone_get_cur(zone_pack) + uma_zone_get_cur(zone_jumbop));
}

static void
ia_m_get2_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct mbuf *m, *chain, *first, *huge;
    static const struct { int size; int flags; } sizes[] = { { 128, 0 }, { 128, M_PKTHDR }, { MCLBYTES, 0 }, { MJUMPAGESIZE, 0 } };
    int n, k, base, peak, after;

    if (!iface_check(ctx, i->m_freem != NULL && (void *)i->m_get2 == (void *)m_get2, "m_get2 or m_freem is not bound to the native function"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;

    /* The control-message shape the bridge uses: a plain 128 byte MT_CONTROL mbuf that its caller fills and sets m_len on. */
    m = (struct mbuf *)i->m_get2(128, M_WAITOK, MT_CONTROL, 0);
    if (iface_check(ctx, m != NULL, "m_get2(128, M_WAITOK, MT_CONTROL) returned NULL")) {
        iface_check(ctx, m->m_type == MT_CONTROL && m->m_len == 0 && m->m_next == NULL && (m->m_flags & (M_PKTHDR | M_EXT)) == 0,
            "a 128 byte control mbuf is an empty plain MT_CONTROL mbuf");
        iface_check(ctx, M_TRAILINGSPACE(m) >= 128 && M_WRITABLE(m), "the mbuf has no 128 bytes of writable data room");
        ia_shm_fill((unsigned char *)mtod(m, unsigned char *), 128);
        m->m_len = 128;
        iface_check(ctx, m_length(m, NULL) == 128 && ia_shm_expect((unsigned char *)mtod(m, unsigned char *), 0, 128),
            "m_len and the data of the control mbuf do not round-trip");
        i->m_freem(m);
    }

    /* The type and flags are honoured; the room grows with the request. */
    for (n = 0; n < (int)nitems(sizes); n++) {
        m = (struct mbuf *)i->m_get2(sizes[n].size, M_WAITOK, n == 0 ? MT_DATA : MT_CONTROL, sizes[n].flags);
        if (!iface_check(ctx, m != NULL, "m_get2 returned NULL for a supported size"))
            continue;
        iface_check(ctx, m->m_type == (n == 0 ? MT_DATA : MT_CONTROL), "m_get2 did not honour the mbuf type");
        iface_check(ctx, ((m->m_flags & M_PKTHDR) != 0) == (sizes[n].flags == M_PKTHDR), "m_get2 did not honour M_PKTHDR");
        iface_check(ctx, M_TRAILINGSPACE(m) >= sizes[n].size, "m_get2 returned less data room than asked");
        if (M_TRAILINGSPACE(m) >= sizes[n].size) {
            ia_shm_fill((unsigned char *)mtod(m, unsigned char *), (size_t)sizes[n].size);
            m->m_len = sizes[n].size;
            iface_check(ctx, ia_shm_expect((unsigned char *)mtod(m, unsigned char *), 0, (size_t)sizes[n].size),
                "the requested data room is not usable");
        }
        i->m_freem(m);
    }
    huge = (struct mbuf *)i->m_get2(MJUMPAGESIZE + 1, M_NOWAIT, MT_CONTROL, 0);
    iface_check(ctx, huge == NULL, "m_get2 beyond a page-sized cluster must fail instead of returning a short mbuf");
    if (huge != NULL)
        i->m_freem(huge);

    /* m_freem returns everything it was given: allocate 96 of the three kinds, free them as one chain, and the UMA mbuf zones are level again. */
    base = ia_shm_zone_cur();
    first = chain = NULL;
    for (n = 0; n < 96; n++) {
        k = n % 3;
        m = (struct mbuf *)i->m_get2(k == 0 ? 128 : k == 1 ? MCLBYTES : MJUMPAGESIZE, M_WAITOK, MT_CONTROL, 0);
        if (m == NULL) {
            iface_check(ctx, false, "m_get2 returned NULL in the allocation loop");
            break;
        }
        if (first == NULL)
            first = chain = m;
        else {
            chain->m_next = m;
            chain = m;
        }
    }
    peak = ia_shm_zone_cur();
    iface_check(ctx, peak - base >= 90, "the UMA mbuf zone counters did not see the 96 allocations");
    if (first != NULL)
        i->m_freem(first);
    after = ia_shm_zone_cur();
    iface_check(ctx, after - base < 24 && peak - after >= 70,
        "m_freem of the allocated chain did not return the mbufs and clusters to their UMA zones");
}

/*
 * The optional smp_rendezvous import (lkl_kimports.h; the core's membarrier(2) IPI barrier): FreeBSD's own smp_rendezvous, which runs `action` once on EVERY CPU,
 * in IPI context with interrupts disabled, and returns only after every CPU has run it.  Each CPU counts itself in its own slot of a heap array (atomics, nothing sleeps
 * or locks in the action); the caller then reads all slots with acquire ordering.  The rendezvous phases are checked through what each CPU observes: with a setup and a
 * teardown, every CPU's action starts after ALL setups completed and every teardown starts after ALL actions completed (the import is a barrier, not a loop of calls).
 * The core's own use (NULL setup and teardown) is run 200 times: one run per CPU per call, bounded time.
 */
#define IA_SMP_ROUNDS 200

struct ia_smp {
    volatile u_int setup[MAXCPU];
    volatile u_int action[MAXCPU];
    volatile u_int teardown[MAXCPU];
    volatile u_int setups_done, actions_done, early_action, early_teardown, bad_context, wrong_cpu;
};

static void
ia_smp_ctx(struct ia_smp *s)
{
    /* IPI context: interrupts off and in a critical section (a rendezvous action may not sleep). */
    if ((read_rflags() & PSL_I) != 0 || curthread->td_critnest == 0)
        atomic_add_int(&s->bad_context, 1);
}

static void
ia_smp_setup(void *arg)
{
    struct ia_smp *s = arg;

    ia_smp_ctx(s);
    atomic_add_int(&s->setup[PCPU_GET(cpuid)], 1);
    atomic_add_int(&s->setups_done, 1);
}

static void
ia_smp_action(void *arg)
{
    struct ia_smp *s = arg;
    u_int cpu = PCPU_GET(cpuid);

    ia_smp_ctx(s);
    /* With a setup phase every setup precedes every action. */
    if (s->setup[cpu] != 0 && atomic_load_acq_int(&s->setups_done) != (u_int)mp_ncpus)
        atomic_add_int(&s->early_action, 1);
    if (cpu >= MAXCPU)
        atomic_add_int(&s->wrong_cpu, 1);
    atomic_add_int(&s->action[cpu], 1);
    atomic_add_int(&s->actions_done, 1);
}

static void
ia_smp_teardown(void *arg)
{
    struct ia_smp *s = arg;

    ia_smp_ctx(s);
    if (atomic_load_acq_int(&s->actions_done) != (u_int)mp_ncpus)
        atomic_add_int(&s->early_teardown, 1);
    atomic_add_int(&s->teardown[PCPU_GET(cpuid)], 1);
}

static bool
ia_smp_each(struct ia_smp *s, volatile u_int *slots, u_int want)
{
    int cpu;
    bool ok = true;

    CPU_FOREACH(cpu)
        ok = ok && atomic_load_acq_int(&slots[cpu]) == want;
    return (ok);
}

static void
ia_smp_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct ia_smp *s;
    struct timespec before, after;
    uint64_t worst = 0, took;
    u_int total;
    int n, cpu;

    if (!iface_check(ctx, i->smp_rendezvous != NULL && (void *)i->smp_rendezvous == (void *)smp_rendezvous,
        "smp_rendezvous import is not the native smp_rendezvous"))
        return;
    if (!iface_check(ctx, mp_ncpus >= 1 && mp_ncpus <= MAXCPU, "native CPU count is out of range"))
        return;
    s = malloc(sizeof(*s), M_TEMP, M_WAITOK | M_ZERO);
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        goto out;

    /* Full form: setup, action, teardown, each exactly once per CPU, in barrier order. */
    i->smp_rendezvous(ia_smp_setup, ia_smp_action, ia_smp_teardown, s);
    iface_check(ctx, ia_smp_each(s, s->setup, 1) && ia_smp_each(s, s->action, 1) && ia_smp_each(s, s->teardown, 1),
        "setup, action and teardown must each run exactly once on every CPU before smp_rendezvous returns");
    iface_check(ctx, s->setups_done == (u_int)mp_ncpus && s->actions_done == (u_int)mp_ncpus,
        "the rendezvous ran a phase more or fewer times than there are CPUs");
    iface_check(ctx, s->early_action == 0 && s->early_teardown == 0,
        "an action began before every setup finished, or a teardown before every action finished");
    iface_check(ctx, s->bad_context == 0 && s->wrong_cpu == 0,
        "the rendezvous callbacks did not run with interrupts disabled in a critical section on a valid CPU");

    /* The core's form: NULL setup and teardown, the action alone, repeated; every CPU once per call, each call bounded. */
    bzero(s, sizeof(*s));
    for (n = 1; n <= IA_SMP_ROUNDS; n++) {
        nanouptime(&before);
        i->smp_rendezvous(NULL, ia_smp_action, NULL, s);
        nanouptime(&after);
        took = ((uint64_t)after.tv_sec - before.tv_sec) * 1000000000ULL + after.tv_nsec - before.tv_nsec;
        if (took > worst)
            worst = took;
        if (!ia_smp_each(s, s->action, (u_int)n)) {
            iface_check(ctx, false, "a CPU did not run the action exactly once per smp_rendezvous call before it returned");
            break;
        }
    }
    total = atomic_load_acq_int(&s->actions_done);
    iface_check(ctx, n > IA_SMP_ROUNDS && total == (u_int)mp_ncpus * IA_SMP_ROUNDS,
        "200 rendezvous must run the action mp_ncpus x 200 times in total");
    iface_check(ctx, s->setups_done == 0 && s->bad_context == 0 && s->wrong_cpu == 0 && s->early_action == 0,
        "a NULL setup/teardown rendezvous ran a setup, or a callback ran in the wrong context");
    iface_check(ctx, worst < 1000000000ULL, "one smp_rendezvous took a second or more: it must be a bounded IPI round trip");
    CPU_FOREACH(cpu)
        iface_check(ctx, s->action[cpu] == IA_SMP_ROUNDS, "a CPU's own action count is not exactly one per call");
out:
    free(s, M_TEMP);
}

/*
 * B4: the memfd object imports (lkl_kimports.h shm_create THUNK, kern_ftruncate RAW).  shm_create makes an anonymous read-write DTYPE_SHM object in the caller's process and
 * returns its descriptor; kern_ftruncate sizes it.  Both are exercised on real objects through independent views (fget / struct file, fstat, F_GETFL / F_GETFD, the
 * object's pages through shm_map, the file-descriptor table's lowest-free-slot rule for the leak check).  The loader's tier selection (kern_shm_open2 on 14.x,
 * kern_shm_open before) is proven natively: the symbols the kernel really exports are looked up and the unused one is shown absent or equivalent.
 */
#define IA_B4_LOOPS 1000

/* Adopt descriptor `fd` (made by shm_create) into `s`: the held file, its shmfd and object. */
static bool
ia_shm_adopt(struct iface_context *ctx, struct ia_shm *s, int fd)
{
    memset(s, 0, sizeof(*s));
    s->fd = fd;
    if (!ia_errno(ctx, ctx->imports->fget(ctx->td, fd, NULL, (void **)&s->fp), 0, "fget the shm_create descriptor"))
        return (false);
    if (!iface_check(ctx, s->fp->f_type == DTYPE_SHM && s->fp->f_data != NULL, "shm_create did not return a DTYPE_SHM descriptor"))
        return (false);
    s->shmfd = s->fp->f_data;
    s->obj = s->shmfd->shm_object;
    return (true);
}

static bool
ia_b4_create(struct iface_context *ctx, struct ia_shm *s)
{
    int fd = -1, error;

    memset(s, 0, sizeof(*s));
    s->fd = -1;
    if (!iface_check(ctx, ctx->imports->shm_create != NULL, "shm_create is unbound"))
        return (false);
    error = ctx->imports->shm_create(ctx->td, &fd);
    if (!ia_errno(ctx, error, 0, "shm_create of an anonymous object"))
        return (false);
    if (!iface_check(ctx, fd >= 0, "shm_create returned a negative descriptor"))
        return (false);
    return (ia_shm_adopt(ctx, s, fd) || (s->fd = fd, false));
}

/* All of the object's first `n` bytes zero / equal to the pattern, read through a fresh kernel mapping of the file. */
static bool
ia_b4_bytes(struct iface_context *ctx, struct ia_shm *s, size_t offset, size_t n, int pattern)
{
    void *m;
    size_t i;
    bool ok = true;

    if (ia_shm_map(ctx, s, n, (off_t)offset, &m) != 0)
        return (false);
    for (i = 0; i < n && ok; i++)
        ok = pattern ? ((volatile unsigned char *)m)[i] == ia_shm_byte(offset + i) : ((volatile unsigned char *)m)[i] == 0;
    (void)ia_shm_unmap(ctx, s, m, n);
    return (ok);
}

static void
ia_shm_create_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct ia_shm a, b, c, direct;
    lkl_u64 size;
    lkl_u32 flags;
    off_t fsize;
    int accmode, error, n, first_b = -1, fd = -1;
    struct file *gone = NULL;

    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));
    memset(&direct, 0, sizeof(direct));
    b.fd = c.fd = direct.fd = -1;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;
    if (!ia_b4_create(ctx, &a))
        goto out;

    /* A fresh, empty, writable DTYPE_SHM object, seen through fstat / F_GETFL / F_GETFD and shm_file_info. */
    size = ~0ULL;
    flags = 0xff00u;
    ia_errno(ctx, i->shm_file_info(a.fp, &size, &flags), 0, "shm_file_info of the new object");
    iface_check(ctx, size == 0 && flags == 1u, "a new shm_create object is empty and writable");
    if (ia_shm_stat(ctx, a.fd, &fsize, &accmode))
        iface_check(ctx, fsize == 0 && accmode == O_RDWR, "fstat / F_GETFL: the new object must be empty and O_RDWR");
    error = kern_fcntl(td, a.fd, F_GETFD, 0);
    if (ia_errno(ctx, error, 0, "F_GETFD of the new descriptor"))
#if LKL_STOCK_11_0
        /* stock 11.0 kern_shm_open allocates every descriptor close-on-exec (falloc_caps(..., O_CLOEXEC, ...)); later tiers pass the caller's flags */
        iface_check(ctx, td->td_retval[0] == FD_CLOEXEC, "stock 11.0 shm_open descriptors are always close-on-exec");
#else
        iface_check(ctx, td->td_retval[0] == 0, "the descriptor must not be close-on-exec (the core sets that itself)");
#endif
    iface_check(ctx, (a.fp->f_flag & (FREAD | FWRITE)) == (FREAD | FWRITE) && a.shmfd->shm_size == 0 && a.obj != NULL,
        "the new file is not a read-write shared-memory file of size 0");

    /* A second object: distinct descriptor, distinct shmfd and object, and sizing one leaves the other alone. */
    if (ia_b4_create(ctx, &b)) {
        first_b = b.fd;
        iface_check(ctx, b.fd != a.fd && b.shmfd != a.shmfd && b.obj != a.obj, "two shm_create calls must give distinct descriptors and objects");
        ia_errno(ctx, kern_ftruncate(td, b.fd, (off_t)PAGE_SIZE), 0, "size the second object");
        ia_errno(ctx, i->shm_file_info(a.fp, &size, &flags), 0, "shm_file_info of the first object");
        iface_check(ctx, size == 0 && b.shmfd->shm_size == PAGE_SIZE, "sizing one shm_create object changed the other");
        /* Closing: the descriptor and its file hold are released; the object dies with the last reference. */
        ia_shm_destroy(ctx, &b);
        b.fp = NULL;
        b.fd = -1;
        error = i->fget(td, first_b, NULL, (void **)&gone);
        ia_errno(ctx, error, EBADF, "a closed shm_create descriptor must be gone");
        if (error == 0 && gone != NULL)
            (void)(i->fdrop)(gone, td);
    }

    /* No leak: 1000 create/close cycles leave the descriptor table as it was, so the lowest free slot is the one the second object had. */
    for (n = 0; n < IA_B4_LOOPS; n++) {
        error = i->shm_create(td, &fd);
        if (error != 0 || fd != first_b) {
            iface_check(ctx, false, "a create/close cycle did not reuse the lowest free descriptor (leak or failure)");
            ctx->result->observed_errno = error;
            if (error == 0)
                (void)kern_close(td, fd);
            break;
        }
        error = i->kern_close(td, fd);
        if (error != 0) {
            iface_check(ctx, false, "close of a shm_create descriptor failed");
            break;
        }
    }
    iface_check(ctx, n == IA_B4_LOOPS, "1000 shm_create / close cycles must succeed with a stable descriptor number");

    /* The loader's tier selection against what this kernel really exports. */
    {
        caddr_t open2 = linker_file_lookup_symbol(linker_kernel_file, "kern_shm_open2", 0);
        caddr_t open1 = linker_file_lookup_symbol(linker_kernel_file, "kern_shm_open", 0);

        iface_check(ctx, open1 != NULL, "kern_shm_open is not exported by the kernel");
#if __FreeBSD_version >= 1300000
        iface_check(ctx, open2 != NULL && (void *)open2 == (void *)kern_shm_open2, "kern_shm_open2 is not the kernel's exported symbol");
        error = kern_shm_open2(td, SHM_ANON, O_RDWR, 0600, 0, NULL, NULL);
#else
        iface_check(ctx, open2 == NULL, "11.x must not export kern_shm_open2: the loader uses kern_shm_open here");
        error = kern_shm_open(td, SHM_ANON, O_RDWR, 0600, NULL);
#endif
        if (ia_errno(ctx, error, 0, "the native call the thunk selects, made directly") && ia_shm_adopt(ctx, &direct, (int)td->td_retval[0])) {
            ia_errno(ctx, i->shm_file_info(direct.fp, &size, &flags), 0, "shm_file_info of the directly created object");
            iface_check(ctx, size == 0 && flags == 1u && direct.fp->f_ops == a.fp->f_ops && direct.fp->f_flag == a.fp->f_flag,
                "the thunk's object differs from the native call it wraps (ops, flags or size)");
        }
    }
out:
    ia_shm_destroy(ctx, &direct);
    ia_shm_destroy(ctx, &c);
    ia_shm_destroy(ctx, &a);
    if (ctx->result->failed_checks == 0) {
#if __FreeBSD_version >= 1300000
        strlcpy(ctx->result->detail, "14.x: shm_create = kern_shm_open2(SHM_ANON, O_RDWR); kern_shm_open is exported but unused by the loader", sizeof(ctx->result->detail));
#else
        strlcpy(ctx->result->detail, "11.x guard: no kern_shm_open2 symbol; shm_create = kern_shm_open(SHM_ANON, O_RDWR)", sizeof(ctx->result->detail));
#endif
    }
}

static void
ia_kern_ftruncate_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct ia_shm s;
    struct file *nfp = NULL;
    void *m;
    lkl_u64 size;
    lkl_u32 flags;
    off_t fsize;
    int accmode, error, rfd = -1, sfd = -1, pfd[2] = { -1, -1 };

    memset(&s, 0, sizeof(s));
    s.fd = -1;
    if (!iface_check(ctx, i->kern_ftruncate != NULL && (void *)i->kern_ftruncate == (void *)kern_ftruncate,
        "kern_ftruncate import is not the native kern_ftruncate"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;
    if (!ia_b4_create(ctx, &s))
        goto out;

    /* Growing: each size is what fstat and shm_file_info report, and an equal size is a no-op. */
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 65536), 0, "grow a new object to 64 KiB");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
        iface_check(ctx, fsize == 65536, "fstat does not report the 64 KiB size");
    ia_errno(ctx, i->shm_file_info(s.fp, &size, &flags), 0, "shm_file_info after the first grow");
    iface_check(ctx, size == 65536, "shm_file_info does not report the 64 KiB size");
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 1048576), 0, "grow to 1 MiB");
    ia_errno(ctx, i->shm_file_info(s.fp, &size, &flags), 0, "shm_file_info after the second grow");
    iface_check(ctx, size == 1048576, "shm_file_info does not report the 1 MiB size");
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 1048576), 0, "truncating to the current size is a no-op");
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 2097152), 0, "grow again to 2 MiB");

    /* The grown pages read as zero through a kernel mapping, and data survives a shrink-and-regrow only where it was kept. */
    iface_check(ctx, ia_b4_bytes(ctx, &s, 0, 2097152, 0), "a grown shm object must read as zero everywhere");
    if (ia_shm_map(ctx, &s, 2097152, 0, &m) == 0) {
        ia_shm_fill((volatile unsigned char *)m, PAGE_SIZE);
        ia_shm_fill((volatile unsigned char *)m + 2097152 - PAGE_SIZE, PAGE_SIZE);
        ia_errno(ctx, i->kern_ftruncate(td, s.fd, 4096), EBUSY, "shrinking a kernel-mapped object must be refused");
        ia_errno(ctx, ia_shm_unmap(ctx, &s, m, 2097152), 0, "unmap the 2 MiB mapping");
    }
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 4096), 0, "shrink an unmapped object to one page");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
        iface_check(ctx, fsize == 4096, "the shrink did not take effect");
    iface_check(ctx, ia_b4_bytes(ctx, &s, 0, 4096, 1), "the kept first page changed across the shrink");
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, 65536), 0, "grow back to 64 KiB");
    iface_check(ctx, ia_b4_bytes(ctx, &s, 4096, 65536 - 4096, 0), "pages that were truncated away must read as zero after the regrow");
    iface_check(ctx, ia_b4_bytes(ctx, &s, 0, 4096, 1), "the kept page changed across the regrow");

    /* Refusals leave the size alone. */
    ia_errno(ctx, i->kern_ftruncate(td, s.fd, -1), EINVAL, "a negative length must be refused");
    if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
        iface_check(ctx, fsize == 65536, "a refused truncate changed the size");
    ia_errno(ctx, i->kern_ftruncate(td, 9999, 4096), EBADF, "an unopened descriptor must be refused");
    /* A read-only view of the same object cannot be truncated through that descriptor. */
    error = falloc(td, &nfp, &rfd, 0);
    if (ia_errno(ctx, error, 0, "allocate a read-only view file")) {
        shm_hold(s.shmfd);
        finit(nfp, FREAD, DTYPE_SHM, s.shmfd, s.fp->f_ops);
        (void)(i->fdrop)(nfp, td);
        ia_errno(ctx, i->kern_ftruncate(td, rfd, 4096), EINVAL, "truncating through a read-only descriptor must be refused");
        if (ia_shm_stat(ctx, s.fd, &fsize, &accmode))
            iface_check(ctx, fsize == 65536, "a refused read-only truncate changed the size");
    }
    /* Files that are not shared memory. */
    error = i->kern_socket(td, AF_INET, SOCK_DGRAM, 0);
    if (ia_errno(ctx, error, 0, "create a datagram socket")) {
        sfd = (int)td->td_retval[0];
        ia_errno(ctx, i->kern_ftruncate(td, sfd, 4096), EINVAL, "truncating a socket must be refused");
    }
    error = kern_pipe(td, pfd, 0, NULL, NULL);       /* (td, fildes, flags, rpipe, wpipe) on 11.0, 11.4 and 14.4 */
    if (ia_errno(ctx, error, 0, "create a pipe"))
        ia_errno(ctx, i->kern_ftruncate(td, pfd[0], 4096), EINVAL, "truncating a pipe must be refused");
out:
    ia_close(ctx, rfd);
    ia_close(ctx, sfd);
    ia_close(ctx, pfd[0]);
    ia_close(ctx, pfd[1]);
    ia_shm_destroy(ctx, &s);
}

/*
 * The optional kq_op import (lkl_kimports.h; the GPU doorbell's kqueue), the thunk over kern_kqueue / kern_kevent with kernel-space copy callbacks.  The case runs in the
 * test module's own native child (a process with a descriptor table, td == curthread) against real pipes and socketpairs: every observation is a kqueue event the
 * kernel delivers for a real fd state (bytes written, writer closed), measured against the clock where timing matters (the timeout's seconds and nanoseconds fields),
 * against a second thread of the same process for WAKE / concurrent ADD, and against the descriptor table for leaks.
 */
#define IA_KQ_ONESHOT_COOKIE ((void *)(uintptr_t)0x1111)

static uint64_t
ia_kq_ms(void)
{
    return (ia_now() / 1000000ULL);
}

struct ia_kq_helper {
    const struct lkl_kimports *i;
    int kq, mode, fd, wfd, delay_ms, rc;
    volatile int done;
};

static void
ia_kq_helper_main(void *arg)
{
    struct ia_kq_helper *h = arg;
    struct thread *td = curthread;
    unsigned char byte = 0x5a;
    struct iovec iov;
    struct uio uio;

    pause_sbt("ifkqh", (sbintime_t)h->delay_ms * SBT_1MS, 0, 0);
    if (h->mode == 1)
        h->rc = h->i->kq_op(td, LKL_KQ_WAKE, h->kq, 0, NULL, NULL, 0, 0);
    else if (h->mode == 2) {
        /* A second thread registers a new descriptor on the kqueue the first thread is blocked in, then makes it readable. */
        h->rc = h->i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, h->kq, h->fd, (void *)(uintptr_t)0x2222, NULL, 0, 0);
        if (h->rc == 0) {
            iov.iov_base = &byte;
            iov.iov_len = 1;
            bzero(&uio, sizeof(uio));
            uio.uio_iov = &iov;
            uio.uio_iovcnt = 1;
            uio.uio_resid = 1;
            uio.uio_segflg = UIO_SYSSPACE;
            uio.uio_rw = UIO_WRITE;
            uio.uio_td = td;
            h->rc = kern_writev(td, h->wfd, &uio);
        }
    }
    h->done = 1;
    kthread_exit();
}

static bool
ia_kq_write(struct iface_context *ctx, int fd, const void *buf, size_t n)
{
    struct iovec iov;
    struct uio uio;

    iov.iov_base = __DECONST(void *, buf);
    iov.iov_len = n;
    bzero(&uio, sizeof(uio));
    uio.uio_iov = &iov;
    uio.uio_iovcnt = 1;
    uio.uio_resid = n;
    uio.uio_segflg = UIO_SYSSPACE;
    uio.uio_rw = UIO_WRITE;
    uio.uio_td = ctx->td;
    return (ia_errno(ctx, kern_writev(ctx->td, fd, &uio), 0, "write to a native pipe or socket"));
}

static bool
ia_kq_pipe(struct iface_context *ctx, int fds[2])
{
    return (ia_errno(ctx, kern_pipe(ctx->td, fds, 0, NULL, NULL), 0, "create a pipe"));
}

static void
ia_kq_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct lkl_kq_event ev[8];
    struct ia_kq_helper helper;
    struct thread *newtd;
    struct ia_shm shm;
    struct file *kfp = NULL;
    int kq = -1, kq2 = -1, p1[2] = { -1, -1 }, p2[2] = { -1, -1 }, p3[2] = { -1, -1 }, sv[2] = { -1, -1 };
    int n, r, first = -1, fd, error;
    uint64_t t0, took;
    static const char five[5] = "hello";

    memset(&shm, 0, sizeof(shm));
    shm.fd = -1;
    memset(ev, 0, sizeof(ev));
    if (!iface_check(ctx, i->kq_op != NULL, "kq_op is unbound"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;

    /* The native structures the thunk fills by field name: their offsets and sizes on this tier (the round trip below proves the stepping through real events). */
    iface_check(ctx, __offsetof(struct kevent, ident) == 0 && __offsetof(struct kevent, filter) == 8 && __offsetof(struct kevent, flags) == 10 &&
        __offsetof(struct kevent, fflags) == 12 && __offsetof(struct kevent, data) == 16 && __offsetof(struct kevent, udata) == 24 &&
        sizeof(((struct kevent *)0)->ident) == 8 && sizeof(((struct kevent *)0)->filter) == 2 && sizeof(((struct kevent *)0)->flags) == 2 &&
        sizeof(((struct kevent *)0)->fflags) == 4 && sizeof(struct timespec) == 16 && __offsetof(struct timespec, tv_sec) == 0 &&
        __offsetof(struct timespec, tv_nsec) == 8 && sizeof(u_short) == 2 && EVFILT_READ == -1 && EVFILT_WRITE == -2 &&
        EVFILT_USER == -11 && EV_ADD == 0x1 && EV_DELETE == 0x2 &&
        EV_ONESHOT == 0x10 && EV_CLEAR == 0x20 && EV_ERROR == 0x4000 && EV_EOF == 0x8000 && NOTE_TRIGGER == 0x01000000 && ENOENT == 2 && EINTR == 4 && ERESTART == -1,
        "struct kevent / struct timespec layout or an event constant is not the amd64 value the thunk relies on");
    iface_check(ctx, sizeof(struct kevent_copyops) == __offsetof(struct kevent_copyops, k_copyin) + 8 + (__FreeBSD_version >= 1200000 ? 8 : 0) &&
        __offsetof(struct kevent_copyops, k_copyout) == 8 && __offsetof(struct kevent_copyops, k_copyin) == 16,
        "struct kevent_copyops is not {arg, k_copyout, k_copyin[, kevent_size]}");
#if __FreeBSD_version >= 1200000
    iface_check(ctx, sizeof(struct kevent) == 64, "struct kevent size on 12+ (ident, filter, flags, fflags, data, udata, ext[4])");
#else
    iface_check(ctx, sizeof(struct kevent) == 32, "struct kevent size on 11.x (no ext[] yet)");
#endif

    /* The caller must be the thread that sleeps: any other td is refused before anything happens. */
    iface_check(ctx, i->kq_op(&thread0, LKL_KQ_CREATE, 0, 0, NULL, NULL, 0, 0) == -EINVAL, "a td that is not curthread must be refused with -EINVAL");
    iface_check(ctx, i->kq_op(td, 99, 0, 0, NULL, NULL, 0, 0) == -EINVAL, "an unknown operation must be -EINVAL");

    /* CREATE: a kqueue descriptor (DTYPE_KQUEUE), distinct each time, with the wake-up event already registered (WAKE never allocates or fails). */
    kq = i->kq_op(td, LKL_KQ_CREATE, 0, 0, NULL, NULL, 0, 0);
    if (!iface_check(ctx, kq >= 0, "LKL_KQ_CREATE did not return a descriptor"))
        goto out;
    if (ia_errno(ctx, i->fget(td, kq, NULL, (void **)&kfp), 0, "fget the kqueue descriptor")) {
        iface_check(ctx, kfp->f_type == DTYPE_KQUEUE, "the CREATE descriptor is not a kqueue");
        (void)(i->fdrop)(kfp, td);
    }
    kq2 = i->kq_op(td, LKL_KQ_CREATE, 0, 0, NULL, NULL, 0, 0);
    iface_check(ctx, kq2 >= 0 && kq2 != kq, "two CREATEs must give distinct kqueue descriptors");

    /* WAIT with nothing registered: returns 0 after the timeout, in bounded time; both fields of the timeout are honoured (1200 ms = 1 s + 200 ms). */
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 100);
    took = ia_kq_ms() - t0;
    iface_check(ctx, r == 0 && took >= 90 && took < 1000, "WAIT(100 ms) on an idle kqueue must return 0 after about 100 ms");
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 1200);
    took = ia_kq_ms() - t0;
    iface_check(ctx, r == 0 && took >= 1150 && took < 2500, "WAIT(1200 ms) must wait one second AND 200 ms (timeout seconds and nanoseconds)");
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 0);
    iface_check(ctx, r == 0 && ia_kq_ms() - t0 < 100, "WAIT(0) is a poll: 0 events at once");

    /* A pipe: not readable yet -> no event; 5 bytes -> exactly one event with the cookie and the byte count; ONESHOT: no second event. */
    if (!ia_kq_pipe(ctx, p1))
        goto out;
    iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p1[0], IA_KQ_ONESHOT_COOKIE, NULL, 0, 0) == 0, "ADD of a pipe read end");
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 0) == 0, "an empty pipe must not be reported readable");
    ia_kq_write(ctx, p1[1], five, 5);
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 5000);
    iface_check(ctx, r == 1 && ia_kq_ms() - t0 < 1000, "WAIT must return the readable pipe promptly");
    if (r == 1)
        iface_check(ctx, ev[0].udata == IA_KQ_ONESHOT_COOKIE && ev[0].data == 5 && ev[0].flags == 0,
            "the event must carry the cookie, 5 readable bytes and no EOF/ERROR flag");
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 100) == 0, "ONESHOT: the registration is gone after its event (the data is still unread)");
    /* Registering again reports the still-readable pipe at once (level semantics), and a repeated ADD replaces rather than duplicates. */
    iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p1[0], (void *)(uintptr_t)0x3333, NULL, 0, 0) == 0 &&
        i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p1[0], (void *)(uintptr_t)0x4444, NULL, 0, 0) == 0, "ADD twice on the same descriptor");
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 1000);
    iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x4444 && ev[0].data == 5, "a repeated ADD replaces the earlier registration (one event, the later cookie)");

    /* EOF: the writer closes. Empty -> EOF with 0 bytes; data left -> data AND EOF. */
    if (ia_kq_pipe(ctx, p2)) {
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p2[0], (void *)(uintptr_t)0x5555, NULL, 0, 0) == 0, "ADD of a second pipe");
        ia_close(ctx, p2[1]);
        p2[1] = -1;
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 2000);
        iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x5555 && ev[0].data == 0 && (ev[0].flags & LKL_KQ_EV_EOF) != 0 &&
            (ev[0].flags & LKL_KQ_EV_ERROR) == 0, "a pipe whose writer closed reports EOF with 0 bytes");
    }
    if (ia_kq_pipe(ctx, p3)) {
        ia_kq_write(ctx, p3[1], five, 3);
        ia_close(ctx, p3[1]);
        p3[1] = -1;
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p3[0], (void *)(uintptr_t)0x6666, NULL, 0, 0) == 0, "ADD of a pipe that is already readable and closed");
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 2000);
        iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x6666 && ev[0].data == 3 && (ev[0].flags & LKL_KQ_EV_EOF) != 0,
            "a pipe with data whose writer closed reports the data AND EOF");
    }

    /* A socketpair: the receive-buffer byte count, then EOF when the peer closes. */
    if (ia_errno(ctx, kern_socketpair(td, AF_UNIX, SOCK_STREAM, 0, sv), 0, "create a socketpair")) {
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_WRITE_ONESHOT, kq, sv[0], (void *)(uintptr_t)0x7701, NULL, 0, 0) == 0,
            "ADD_WRITE of a socket with send space");
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 0);
        iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x7701 && ev[0].data > 0 && ev[0].flags == 0,
            "a writable socket reports send space with the correct cookie");
        iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 0) == 0, "write watch is one-shot");
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_WRITE_ONESHOT, kq, sv[0], (void *)(uintptr_t)0x7702, NULL, 0, 0) == 0 &&
            i->kq_op(td, LKL_KQ_DEL_WRITE, kq, sv[0], NULL, NULL, 0, 0) == 0 &&
            i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 0) == 0, "DEL_WRITE removes an already-ready watch");
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, sv[0], (void *)(uintptr_t)0x7777, NULL, 0, 0) == 0, "ADD of a socket");
        ia_kq_write(ctx, sv[1], five, 4);
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 2000);
        iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x7777 && ev[0].data == 4 && (ev[0].flags & LKL_KQ_EV_EOF) == 0,
            "a socket reports its receive-buffer bytes");
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, sv[0], (void *)(uintptr_t)0x7778, NULL, 0, 0) == 0, "re-ADD the socket");
        ia_close(ctx, sv[1]);
        sv[1] = -1;
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 2000);
        iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x7778 && (ev[0].flags & LKL_KQ_EV_EOF) != 0, "a socket whose peer closed reports EOF");
    }

    /* DEL before the event: nothing is delivered; DEL of an unregistered or already delivered descriptor is success. */
    {
        int q[2] = { -1, -1 };

        if (ia_kq_pipe(ctx, q)) {
            iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, q[0], (void *)(uintptr_t)0x8888, NULL, 0, 0) == 0 &&
                i->kq_op(td, LKL_KQ_DEL, kq, q[0], NULL, NULL, 0, 0) == 0, "ADD then DEL");
            ia_kq_write(ctx, q[1], five, 2);
            iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 150) == 0, "a deleted registration must not deliver its event");
            iface_check(ctx, i->kq_op(td, LKL_KQ_DEL, kq, q[0], NULL, NULL, 0, 0) == 0, "DEL of an unregistered descriptor (ENOENT) is success");
            iface_check(ctx, i->kq_op(td, LKL_KQ_DEL, kq, p3[0], NULL, NULL, 0, 0) == 0, "DEL of an already delivered ONESHOT is success");
            ia_close(ctx, q[0]);
            ia_close(ctx, q[1]);
        }
    }

    /* Several ready descriptors: the batch is bounded by nready and every record is intact (struct kevent stepping). */
    {
        int a[2] = { -1, -1 }, b[2] = { -1, -1 }, c[2] = { -1, -1 };

        if (ia_kq_pipe(ctx, a) && ia_kq_pipe(ctx, b) && ia_kq_pipe(ctx, c)) {
            ia_kq_write(ctx, a[1], five, 1);
            ia_kq_write(ctx, b[1], five, 2);
            ia_kq_write(ctx, c[1], five, 3);
            i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, a[0], (void *)(uintptr_t)0xa1, NULL, 0, 0);
            i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, b[0], (void *)(uintptr_t)0xb2, NULL, 0, 0);
            i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, c[0], (void *)(uintptr_t)0xc3, NULL, 0, 0);
            r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 2, 1000);
            iface_check(ctx, r == 2, "WAIT(nready = 2) with three ready descriptors returns exactly two records");
            n = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev + 2, 6, 1000);
            iface_check(ctx, n == 1, "the third event stays queued for the next WAIT");
            if (r == 2 && n == 1) {
                int seen = 0, k;

                for (k = 0; k < 3; k++) {
                    uintptr_t u = (uintptr_t)ev[k].udata;

                    if ((u == 0xa1 && ev[k].data == 1) || (u == 0xb2 && ev[k].data == 2) || (u == 0xc3 && ev[k].data == 3))
                        seen |= 1 << k;
                }
                iface_check(ctx, seen == 7, "each record carries its own cookie and byte count");
            }
            ia_close(ctx, a[0]); ia_close(ctx, a[1]); ia_close(ctx, b[0]); ia_close(ctx, b[1]); ia_close(ctx, c[0]); ia_close(ctx, c[1]);
        }
    }

    /* WAKE: already pending -> the next WAIT returns at once with 0; consumed (EV_CLEAR) -> the next WAIT blocks again; with data ready the wake is silent. */
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAKE, kq, 0, NULL, NULL, 0, 0) == 0, "WAKE");
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 700);
    iface_check(ctx, r == 0 && ia_kq_ms() - t0 < 500, "a pending WAKE ends the next WAIT at once with 0 events");
    t0 = ia_kq_ms();
    r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 120);
    iface_check(ctx, r == 0 && ia_kq_ms() - t0 >= 100, "a consumed WAKE must not wake the following WAIT");
    {
        int w[2] = { -1, -1 };

        if (ia_kq_pipe(ctx, w)) {
            ia_kq_write(ctx, w[1], five, 2);
            i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, w[0], (void *)(uintptr_t)0x9999, NULL, 0, 0);
            i->kq_op(td, LKL_KQ_WAKE, kq, 0, NULL, NULL, 0, 0);
            r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 1000);
            iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x9999 && ev[0].data == 2, "the wake-up is consumed silently: only the real event is returned");
            ia_close(ctx, w[0]);
            ia_close(ctx, w[1]);
        }
    }

    /* Another thread of this process wakes a blocked WAIT, and registers + feeds a descriptor while the first thread sits in WAIT. */
    for (n = 1; n <= 2; n++) {
        int hp[2] = { -1, -1 };

        bzero(&helper, sizeof(helper));
        helper.i = i;
        helper.kq = kq;
        helper.mode = n;
        helper.delay_ms = 200;
        if (n == 2) {
            if (!ia_kq_pipe(ctx, hp))
                continue;
            helper.fd = hp[0];
            helper.wfd = hp[1];
        }
        newtd = NULL;
        error = kthread_add(ia_kq_helper_main, &helper, curproc, &newtd, 0, 0, "ifkqh");
        if (!ia_errno(ctx, error, 0, "start the second thread of the process")) {
            ia_close(ctx, hp[0]);
            ia_close(ctx, hp[1]);
            continue;
        }
        t0 = ia_kq_ms();
        r = i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 1800);
        took = ia_kq_ms() - t0;
        if (n == 1)
            iface_check(ctx, r == 0 && took >= 150 && took < 1500, "a WAKE from another thread must end a blocked WAIT promptly (0 events)");
        else {
            iface_check(ctx, r == 1 && ev[0].udata == (void *)(uintptr_t)0x2222 && ev[0].data == 1 && took >= 150 && took < 1500,
                "ADD + data from another thread while this thread waits delivers its event");
        }
        for (r = 0; r < 600 && !helper.done; r++)
            pause_sbt("ifkqj", 5 * SBT_1MS, 0, 0);
        pause_sbt("ifkqj", 50 * SBT_1MS, 0, 0);
        iface_check(ctx, helper.done && helper.rc >= 0, "the second thread's kq_op / write failed");
        ia_close(ctx, hp[0]);
        ia_close(ctx, hp[1]);
    }

    /* Bad descriptors and arguments are negated errnos. */
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, 9999, 0, NULL, ev, 8, 10) == -EBADF, "WAIT on an unopened descriptor is -EBADF");
    iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, 9999, p1[0], NULL, NULL, 0, 0) == -EBADF, "ADD on an unopened kqueue is -EBADF");
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAKE, 9999, 0, NULL, NULL, 0, 0) == -EBADF, "WAKE on an unopened kqueue is -EBADF");
    iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, 9999, NULL, NULL, 0, 0) == -EBADF, "ADD of an unopened descriptor is -EBADF");
    {
        /* A descriptor that is not a kqueue: the thunk reports exactly the errno the kernel's own kern_kevent gives for it (EINVAL / EBADF depending on the tier). */
        struct kevent_copyops nops;
        struct timespec zts = { 0, 0 };
        int nerr;

        bzero(&nops, sizeof(nops));
#if __FreeBSD_version >= 1200000
        nops.kevent_size = sizeof(struct kevent);
#endif
        nerr = kern_kevent(td, p1[0], 0, 0, &nops, &zts);
        iface_check(ctx, nerr != 0 && i->kq_op(td, LKL_KQ_WAIT, p1[0], 0, NULL, ev, 8, 10) == -nerr, "a pipe is not a kqueue: the thunk must return the kernel's negated errno");
    }
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, NULL, 8, 10) == -EINVAL && i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 0, 10) == -EINVAL,
        "WAIT without a result array or with nready 0 is -EINVAL");
    /* A descriptor that cannot be polled (a shared-memory file): the registration error comes back as the errno, not as an event. */
    if (ia_shm_create(ctx, &shm, PAGE_SIZE))
        iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, shm.fd, NULL, NULL, 0, 0) == -EINVAL, "ADD of a shared-memory descriptor (no kqfilter) must be -EINVAL");

    /* Closing the kqueue releases its registrations: the pipe is usable and registrable on another kqueue, and the closed descriptor is gone. */
    i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq2, p1[0], (void *)(uintptr_t)0xd4, NULL, 0, 0);
    ia_close(ctx, kq2);
    iface_check(ctx, i->kq_op(td, LKL_KQ_WAIT, kq2, 0, NULL, ev, 8, 10) == -EBADF, "a closed kqueue descriptor is -EBADF");
    kq2 = -1;
    iface_check(ctx, i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, kq, p1[0], (void *)(uintptr_t)0xe5, NULL, 0, 0) == 0 &&
        i->kq_op(td, LKL_KQ_WAIT, kq, 0, NULL, ev, 8, 1000) == 1 && ev[0].udata == (void *)(uintptr_t)0xe5, "the pipe registers and fires on a new kqueue after the old one was closed");

    /* No leak: 1000 create / register / close cycles reuse the same descriptor number. */
    ia_close(ctx, kq);
    kq = -1;
    for (n = 0; n < 1000; n++) {
        fd = i->kq_op(td, LKL_KQ_CREATE, 0, 0, NULL, NULL, 0, 0);
        if (first < 0)
            first = fd;
        if (fd < 0 || fd != first || i->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, fd, p1[0], NULL, NULL, 0, 0) != 0 ||
            i->kq_op(td, LKL_KQ_WAKE, fd, 0, NULL, NULL, 0, 0) != 0) {
            iface_check(ctx, false, "a CREATE / ADD / WAKE cycle failed or did not reuse the lowest free descriptor");
            if (fd >= 0)
                (void)kern_close(td, fd);
            break;
        }
        if (kern_close(td, fd) != 0) {
            iface_check(ctx, false, "close of a kqueue failed");
            break;
        }
    }
    iface_check(ctx, n == 1000, "1000 kqueue create/close cycles must succeed with a stable descriptor number");
out:
    ia_shm_destroy(ctx, &shm);
    ia_close(ctx, kq);
    ia_close(ctx, kq2);
    ia_close(ctx, p1[0]); ia_close(ctx, p1[1]); ia_close(ctx, p2[0]); ia_close(ctx, p2[1]);
    ia_close(ctx, p3[0]); ia_close(ctx, p3[1]); ia_close(ctx, sv[0]); ia_close(ctx, sv[1]);
}

/*
 * B9b: the relay imports (lkl_kimports.h kern_socketpair, kern_writev, kern_readv; RAW kernel functions, one signature on 11.0, 11.4 and 14.4).  Each case runs in the test
 * module's own native child (a kproc: a process with a descriptor table and td == curthread, the same kind of thread the "lkl" kproc's relay runs on) against real pipes and
 * socketpairs.  Observations are made through views that do not share code with the import under test: FIONREAD for the bytes the kernel queued, fget for the descriptor's
 * type and flags, the proc's signal queues for SIGPIPE, the descriptor table's lowest-free-slot rule for leaks; the writev case reads back with the kernel's own kern_readv
 * and the readv case feeds with the kernel's own kern_writev.  Every call here uses the TYPED kernel prototype of the tier the module is built against, which is also what proves
 * that the single signature written in the header is the real one on each tier.
 */
#define IA_RL_BUF (64 * 1024)

static void
ia_rl_uio(struct uio *uio, struct iovec *iov, int cnt, size_t resid, enum uio_rw rw, struct thread *td)
{
    bzero(uio, sizeof(*uio));
    uio->uio_iov = iov;
    uio->uio_iovcnt = cnt;
    uio->uio_resid = resid;
    uio->uio_segflg = UIO_SYSSPACE;
    uio->uio_rw = rw;
    uio->uio_td = td;
}

/* Write len bytes in one iovec with the KERNEL's function; *resid = bytes not written. */
static int
ia_rl_put(struct iface_context *ctx, int fd, const void *buf, size_t len, ssize_t *resid)
{
    struct iovec iov;
    struct uio uio;
    int error;

    iov.iov_base = __DECONST(void *, buf);
    iov.iov_len = len;
    ia_rl_uio(&uio, &iov, 1, len, UIO_WRITE, ctx->td);
    error = kern_writev(ctx->td, fd, &uio);
    if (resid != NULL)
        *resid = uio.uio_resid;
    return (error);
}

/* Read up to len bytes in one iovec with the KERNEL's function; *got = bytes read. */
static int
ia_rl_get(struct iface_context *ctx, int fd, void *buf, size_t len, ssize_t *got)
{
    struct iovec iov;
    struct uio uio;
    int error;

    iov.iov_base = buf;
    iov.iov_len = len;
    ia_rl_uio(&uio, &iov, 1, len, UIO_READ, ctx->td);
    error = kern_readv(ctx->td, fd, &uio);
    if (got != NULL)
        *got = (ssize_t)len - uio.uio_resid;
    return (error);
}

/* Bytes the kernel holds for descriptor fd (FIONREAD), or -1. */
static int
ia_rl_avail(struct iface_context *ctx, int fd)
{
    int n = -1;

    if (ctx->imports->kern_ioctl(ctx->td, fd, FIONREAD, &n) != 0)
        return (-1);
    return (n);
}

/* The held file's type and flags (f_type, f_flag), through fget. */
static bool
ia_rl_file(struct iface_context *ctx, int fd, int *type, u_int *flag, struct socket **sop)
{
    struct file *fp = NULL;

    if (!ia_errno(ctx, ctx->imports->fget(ctx->td, fd, NULL, (void **)&fp), 0, "fget a relay descriptor"))
        return (false);
    *type = fp->f_type;
    *flag = fp->f_flag;
    if (sop != NULL)
        *sop = fp->f_type == DTYPE_SOCKET ? fp->f_data : NULL;
    (void)(ctx->imports->fdrop)(fp, ctx->td);
    return (true);
}

static bool
ia_rl_pipe(struct iface_context *ctx, int fds[2], int flags)
{
    fds[0] = fds[1] = -1;
    return (ia_errno(ctx, kern_pipe(ctx->td, fds, flags, NULL, NULL), 0, "create a pipe"));
}

static void
ia_rl_close2(struct iface_context *ctx, int fds[2])
{
    ia_close(ctx, fds[0]);
    ia_close(ctx, fds[1]);
    fds[0] = fds[1] = -1;
}

/* Is SIGPIPE queued on the thread or its process (and, when asked, remove it)? */
static bool
ia_rl_sigpipe_pending(struct iface_context *ctx, bool clear)
{
    struct thread *td = ctx->td;
    struct proc *p = td->td_proc;
    bool pending;

    PROC_LOCK(p);
    pending = SIGISMEMBER(td->td_sigqueue.sq_signals, SIGPIPE) || SIGISMEMBER(p->p_sigqueue.sq_signals, SIGPIPE);
    if (clear) {
        sigqueue_delete(&td->td_sigqueue, SIGPIPE);
        sigqueue_delete(&p->p_sigqueue, SIGPIPE);
    }
    PROC_UNLOCK(p);
    return (pending);
}

/* Is SIGPIPE ignored by the process's disposition (what a kernel process has), and is it blocked on the thread? */
static void
ia_rl_sigpipe_state(struct iface_context *ctx, bool *ignored, bool *blocked)
{
    struct thread *td = ctx->td;
    struct proc *p = td->td_proc;

    mtx_lock(&p->p_sigacts->ps_mtx);
    *ignored = SIGISMEMBER(p->p_sigacts->ps_sigignore, SIGPIPE) != 0;
    mtx_unlock(&p->p_sigacts->ps_mtx);
    PROC_LOCK(p);
    *blocked = SIGISMEMBER(td->td_sigmask, SIGPIPE) != 0;
    PROC_UNLOCK(p);
}

/*
 * EPIPE on a descriptor whose peer is gone, written with the subject import `wv` (the real kern_writev bound in the table), with the thread exactly as the test module's kproc has it (the same
 * kind of thread the "lkl" kproc's relay runs on: the disposition of SIGPIPE is the default, it is not blocked):
 *   - EPIPE comes back, no byte is consumed, the process survives (there is no signal DELIVERY on a kproc thread);
 *   - a pipe, and a socket without SO_NOSIGPIPE, are left with SIGPIPE QUEUED on td (dofilewrite / soo_write raise it).  That is not harmless: a pending signal makes the thread's next interruptible
 *     sleep (PCATCH) return EINTR / ERESTART at once, so the relay must never leave one: the safe recipe is SO_NOSIGPIPE on its socketpair descriptors (kern_setsockopt IS imported);
 *   - with SO_NOSIGPIPE set the same EPIPE leaves NOTHING pending and the following sleep runs its full course.
 * `is_socket` selects the SO_NOSIGPIPE part; any signal this function itself queued is removed before it returns.
 */
static void
ia_rl_epipe(struct iface_context *ctx, int (*wv)(void *, int, void *), int wfd, int rfd, bool is_socket, const char *what)
{
    struct thread *td = ctx->td;
    struct iovec iov;
    struct uio uio;
    unsigned char byte = 0x42;
    uint64_t t0, took;
    int error, slept;

    ia_close(ctx, rfd);
    iov.iov_base = &byte;
    iov.iov_len = 1;
    iface_check(ctx, !ia_rl_sigpipe_pending(ctx, false), "SIGPIPE was already pending before the EPIPE write");
    ia_rl_uio(&uio, &iov, 1, 1, UIO_WRITE, td);
    error = wv(td, wfd, &uio);
    ia_errno(ctx, error, EPIPE, what);
    iface_check(ctx, uio.uio_resid == 1, "an EPIPE write must not consume any byte");
    iface_check(ctx, (td->td_proc->p_flag & P_WEXIT) == 0 && td->td_proc->p_state == PRS_NORMAL, "the process did not survive an EPIPE write");
    iface_check(ctx, ia_rl_sigpipe_pending(ctx, false), "EPIPE did not raise SIGPIPE on td (dofilewrite for a pipe, soo_write for a socket)");
    /* The consequence: an interruptible sleep with the signal pending returns at once instead of after its timeout. */
    t0 = ia_now();
    slept = tsleep(ctx, PCATCH, "ifrlsp", hz / 5);
    took = ia_now() - t0;
    iface_check(ctx, (slept == EINTR || slept == ERESTART) && took < 100 * 1000000ULL, "a PCATCH sleep with SIGPIPE pending must return EINTR/ERESTART at once");
    (void)ia_rl_sigpipe_pending(ctx, true);
    t0 = ia_now();
    slept = tsleep(ctx, PCATCH, "ifrlsp", hz / 5);
    took = ia_now() - t0;
    iface_check(ctx, slept == EWOULDBLOCK && took >= 100 * 1000000ULL, "with nothing pending a PCATCH sleep must run to its timeout");
    if (is_socket) {
        int one = 1;

        error = ctx->imports->kern_setsockopt(td, wfd, SOL_SOCKET, SO_NOSIGPIPE, &one, UIO_SYSSPACE, sizeof(one));
        if (ia_errno(ctx, error, 0, "SO_NOSIGPIPE on the socket")) {
            ia_rl_uio(&uio, &iov, 1, 1, UIO_WRITE, td);
            error = wv(td, wfd, &uio);
            ia_errno(ctx, error, EPIPE, "EPIPE with SO_NOSIGPIPE");
            iface_check(ctx, uio.uio_resid == 1, "an EPIPE write with SO_NOSIGPIPE consumed a byte");
            iface_check(ctx, !ia_rl_sigpipe_pending(ctx, true), "SO_NOSIGPIPE did not suppress SIGPIPE");
            t0 = ia_now();
            slept = tsleep(ctx, PCATCH, "ifrlsp", hz / 5);
            took = ia_now() - t0;
            iface_check(ctx, slept == EWOULDBLOCK && took >= 100 * 1000000ULL, "after an EPIPE write with SO_NOSIGPIPE a PCATCH sleep must run to its timeout");
        }
    }
}

static void
ia_relay_socketpair_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct socket *so;
    int rsv[2], plain[2], dg[2], probe[2], low[2] = { -1, -1 }, n, error, type, fdflags;
    u_int flag;
    ssize_t got, resid;
    char buf[8];

    rsv[0] = rsv[1] = plain[0] = plain[1] = dg[0] = dg[1] = probe[0] = probe[1] = -1;
    if (!iface_check(ctx, i->kern_socketpair != NULL, "kern_socketpair is unbound"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;
    iface_check(ctx, (void *)i->kern_socketpair == (void *)kern_socketpair, "the import is not the kernel's own kern_socketpair (a RAW import, no thunk)");

    /* The two lowest free descriptors, to judge leaks and the allocation order by. */
    if (!ia_rl_pipe(ctx, low, 0))
        return;
    ia_rl_close2(ctx, probe);
    n = low[0];
    ia_rl_close2(ctx, low);
    iface_check(ctx, n >= 0, "no free descriptor to start from");

    /* The relay's call: domain AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, KERNEL rsv. */
    error = i->kern_socketpair(td, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, rsv);
    if (ia_errno(ctx, error, 0, "kern_socketpair(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC)")) {
        iface_check(ctx, rsv[0] == n && rsv[1] == n + 1, "the pair must take the two lowest free descriptors, in order");
        for (int k = 0; k < 2; k++) {
            if (ia_rl_file(ctx, rsv[k], &type, &flag, &so)) {
                iface_check(ctx, type == DTYPE_SOCKET && so != NULL && so->so_type == SOCK_STREAM, "a pair end is not a SOCK_STREAM socket");
                iface_check(ctx, (flag & FNONBLOCK) != 0 && (flag & (FREAD | FWRITE)) == (FREAD | FWRITE), "SOCK_NONBLOCK did not give a non-blocking read-write descriptor");
            }
            error = kern_fcntl(td, rsv[k], F_GETFD, 0);
            fdflags = (int)td->td_retval[0];
            ia_errno(ctx, error, 0, "F_GETFD of a pair end");
            iface_check(ctx, (fdflags & FD_CLOEXEC) != 0, "SOCK_CLOEXEC did not set close-on-exec");
        }
        /* The two ends are connected to each other: bytes written to one come out of the other, in both directions, and nowhere else. */
        iface_check(ctx, ia_rl_put(ctx, rsv[0], "ping", 4, &resid) == 0 && resid == 0, "write to end 0");
        iface_check(ctx, ia_rl_avail(ctx, rsv[1]) == 4 && ia_rl_avail(ctx, rsv[0]) == 0, "the bytes must be queued on the OTHER end only");
        error = ia_rl_get(ctx, rsv[1], buf, sizeof(buf), &got);
        iface_check(ctx, error == 0 && got == 4 && memcmp(buf, "ping", 4) == 0, "end 1 must read what end 0 wrote");
        iface_check(ctx, ia_rl_put(ctx, rsv[1], "pong!", 5, &resid) == 0 && resid == 0, "write to end 1");
        error = ia_rl_get(ctx, rsv[0], buf, sizeof(buf), &got);
        iface_check(ctx, error == 0 && got == 5 && memcmp(buf, "pong!", 5) == 0, "end 0 must read what end 1 wrote");
        error = ia_rl_get(ctx, rsv[0], buf, sizeof(buf), &got);
        ia_errno(ctx, error, EAGAIN, "a non-blocking read of an empty socket must be EAGAIN");
        ia_rl_close2(ctx, rsv);
    }

    /* The flags are individual: without them the descriptors are blocking and not close-on-exec; other types and the datagram pair are real. */
    error = i->kern_socketpair(td, AF_UNIX, SOCK_STREAM, 0, plain);
    if (ia_errno(ctx, error, 0, "kern_socketpair(AF_UNIX, SOCK_STREAM)")) {
        if (ia_rl_file(ctx, plain[0], &type, &flag, &so))
            iface_check(ctx, (flag & FNONBLOCK) == 0, "a plain SOCK_STREAM pair must not be non-blocking");
        error = kern_fcntl(td, plain[0], F_GETFD, 0);
        fdflags = (int)td->td_retval[0];
        iface_check(ctx, error == 0 && (fdflags & FD_CLOEXEC) == 0, "a plain SOCK_STREAM pair must not be close-on-exec");
        ia_rl_close2(ctx, plain);
    }
    error = i->kern_socketpair(td, AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, dg);
    if (ia_errno(ctx, error, 0, "kern_socketpair(AF_UNIX, SOCK_DGRAM|SOCK_NONBLOCK)")) {
        if (ia_rl_file(ctx, dg[0], &type, &flag, &so))
            iface_check(ctx, so != NULL && so->so_type == SOCK_DGRAM, "a SOCK_DGRAM pair end is not a datagram socket");
        iface_check(ctx, ia_rl_put(ctx, dg[0], "dgram", 5, &resid) == 0 && ia_rl_get(ctx, dg[1], buf, sizeof(buf), &got) == 0 && got == 5, "datagram round trip");
        ia_rl_close2(ctx, dg);
    }

    /* Failures: the errno is the kernel's, rsv is untouched and no descriptor is left behind. */
    rsv[0] = rsv[1] = -77;
    error = i->kern_socketpair(td, 0, SOCK_STREAM, 0, rsv);
    ia_errno(ctx, error, EAFNOSUPPORT, "domain 0 (AF_UNSPEC) must be EAFNOSUPPORT");
    iface_check(ctx, rsv[0] == -77 && rsv[1] == -77, "rsv must be untouched on failure");
    error = i->kern_socketpair(td, AF_UNIX, SOCK_RAW, 0, rsv);
    ia_errno(ctx, error, EPROTOTYPE, "an AF_UNIX raw pair must be EPROTOTYPE");
    iface_check(ctx, rsv[0] == -77 && rsv[1] == -77, "rsv must be untouched after a protocol failure");
    ia_rl_pipe(ctx, probe, 0);
    iface_check(ctx, probe[0] == n && probe[1] == n + 1, "a failed kern_socketpair left a descriptor behind");
    ia_rl_close2(ctx, probe);

    /* No leak: 1000 create / use / close cycles, closed in both orders and with bytes still queued, reuse the same two descriptors. */
    for (n = 0; n < 1000; n++) {
        int a[2];

        a[0] = a[1] = -1;
        if (i->kern_socketpair(td, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, a) != 0) {
            iface_check(ctx, false, "a kern_socketpair cycle failed");
            break;
        }
        if (n == 0)
            low[0] = a[0], low[1] = a[1];
        if (a[0] != low[0] || a[1] != low[1] || ia_rl_put(ctx, a[0], "x", 1, NULL) != 0) {
            iface_check(ctx, false, "a cycle did not reuse the same descriptors or could not write (leak)");
            ia_close(ctx, a[0]);
            ia_close(ctx, a[1]);
            break;
        }
        if (n & 1)
            (void)kern_close(td, a[1]), (void)kern_close(td, a[0]);
        else
            (void)kern_close(td, a[0]), (void)kern_close(td, a[1]);
    }
    iface_check(ctx, n == 1000, "1000 socketpair create/close cycles must succeed with stable descriptor numbers");
    ia_rl_pipe(ctx, probe, 0);
    iface_check(ctx, probe[0] == low[0] && probe[1] == low[1], "the descriptor table is not as it was after the cycles");
    ia_rl_close2(ctx, probe);
}

static void
ia_relay_writev_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct iovec iov[32];
    struct uio uio;
    int rp[2], nb[2], sv[2], lowp[2], k, n, error, type;
    u_int flag;
    ssize_t got;
    char buf[32];
    unsigned char *big = NULL;
    int total, chunk, low0 = -1, low1 = -1;

    rp[0] = rp[1] = nb[0] = nb[1] = sv[0] = sv[1] = lowp[0] = lowp[1] = -1;
    if (!iface_check(ctx, i->kern_writev != NULL, "kern_writev is unbound"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;
    iface_check(ctx, (void *)i->kern_writev == (void *)kern_writev, "the import is not the kernel's own kern_writev (a RAW import, no thunk)");
    big = malloc(IA_RL_BUF, M_TEMP, M_WAITOK);
    for (k = 0; k < IA_RL_BUF; k++)
        big[k] = (unsigned char)(k * 7 + 3);
    if (!ia_rl_pipe(ctx, lowp, 0))
        goto out;
    low0 = lowp[0];
    low1 = lowp[1];
    ia_rl_close2(ctx, lowp);

    /* A gather write of three iovecs into a blocking pipe at the descriptor's offset: all bytes, in order, resid 0. */
    if (ia_rl_pipe(ctx, rp, 0)) {
        iov[0].iov_base = "abc"; iov[0].iov_len = 3;
        iov[1].iov_base = "defg"; iov[1].iov_len = 4;
        iov[2].iov_base = "hi"; iov[2].iov_len = 2;
        ia_rl_uio(&uio, iov, 3, 9, UIO_WRITE, td);
        error = i->kern_writev(td, rp[1], &uio);
        ia_errno(ctx, error, 0, "gather write of three iovecs");
        iface_check(ctx, uio.uio_resid == 0, "all nine bytes must be written (uio_resid 0)");
        iface_check(ctx, ia_rl_avail(ctx, rp[0]) == 9, "the pipe must hold exactly the nine bytes");
        memset(buf, 0, sizeof(buf));
        error = ia_rl_get(ctx, rp[0], buf, sizeof(buf), &got);
        iface_check(ctx, error == 0 && got == 9 && memcmp(buf, "abcdefghi", 9) == 0, "the bytes must come out in iovec order");
        /* A zero-length write is success and moves nothing. */
        iov[0].iov_base = buf; iov[0].iov_len = 0;
        ia_rl_uio(&uio, iov, 1, 0, UIO_WRITE, td);
        ia_errno(ctx, i->kern_writev(td, rp[1], &uio), 0, "zero-length write");
        iface_check(ctx, ia_rl_avail(ctx, rp[0]) == 0, "a zero-length write queued bytes");
        /* A FreeBSD pipe is bidirectional: both ends are FREAD | FWRITE, so a write through fd[0] reaches fd[1] (and EPIPE needs the PEER closed). */
        iov[0].iov_base = "rv"; iov[0].iov_len = 2;
        ia_rl_uio(&uio, iov, 1, 2, UIO_WRITE, td);
        ia_errno(ctx, i->kern_writev(td, rp[0], &uio), 0, "a FreeBSD pipe end opened by pipe() is also writable");
        iface_check(ctx, ia_rl_avail(ctx, rp[1]) == 2 && ia_rl_avail(ctx, rp[0]) == 0, "bytes written through fd[0] must be queued for fd[1]");
        (void)ia_rl_get(ctx, rp[1], buf, sizeof(buf), &got);
        if (ia_rl_file(ctx, rp[1], &type, &flag, NULL))
            iface_check(ctx, type == DTYPE_PIPE && (flag & FWRITE) != 0, "the pipe write end is not a DTYPE_PIPE with FWRITE");
        ia_rl_uio(&uio, iov, 1, 1, UIO_WRITE, td);
        ia_errno(ctx, i->kern_writev(td, -1, &uio), EBADF, "writing descriptor -1 must be EBADF");
        ia_rl_uio(&uio, iov, 1, 1, UIO_WRITE, td);
        ia_errno(ctx, i->kern_writev(td, 9999, &uio), EBADF, "writing an unopened descriptor must be EBADF");
        ia_rl_close2(ctx, rp);
    }

    /* EAGAIN: a full NON-BLOCKING pipe.  Fill it chunk by chunk until the kernel says EAGAIN; no byte is lost, the count is what the kernel holds. */
    if (ia_rl_pipe(ctx, nb, O_NONBLOCK)) {
        total = 0;
        chunk = 1024;
        error = 0;
        for (k = 0; k < 4096 && error == 0; k++) {
            iov[0].iov_base = big + (total % (IA_RL_BUF - chunk)); iov[0].iov_len = chunk;
            ia_rl_uio(&uio, iov, 1, chunk, UIO_WRITE, td);
            error = i->kern_writev(td, nb[1], &uio);
            if (error == 0)
                total += chunk - (int)uio.uio_resid;
            else
                iface_check(ctx, uio.uio_resid == chunk, "an EAGAIN write must not consume bytes");
        }
        ia_errno(ctx, error, EAGAIN, "a write to a full non-blocking pipe must be EAGAIN (EWOULDBLOCK), not a sleep");
        iface_check(ctx, total >= 4096 && total < 4096 * 1024, "the pipe took an implausible number of bytes before it was full");
        iface_check(ctx, ia_rl_avail(ctx, nb[0]) == total, "the bytes the writes reported must be what the pipe holds");
        /* Make room: after a read the next write succeeds again. */
        error = ia_rl_get(ctx, nb[0], buf, 16, &got);
        iface_check(ctx, error == 0 && got == 16, "drain 16 bytes");
        iov[0].iov_base = big; iov[0].iov_len = 16;
        ia_rl_uio(&uio, iov, 1, 16, UIO_WRITE, td);
        error = i->kern_writev(td, nb[1], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == 0, "a write must succeed again once the reader made room");
        /* Drain it all: every byte written is read back, in order. */
        n = 0;
        for (;;) {
            error = ia_rl_get(ctx, nb[0], buf, sizeof(buf), &got);
            if (error != 0 || got == 0)
                break;
            n += (int)got;
        }
        ia_errno(ctx, error, EAGAIN, "draining ends with EAGAIN on the non-blocking empty pipe");
        iface_check(ctx, n == total, "the drained byte count differs from what was written");

        /* A partial transfer is SUCCESS: a write far larger than the pipe moves what fits and returns 0 with uio_resid > 0. */
        for (k = 0; k < 32; k++) {
            iov[k].iov_base = big;
            iov[k].iov_len = IA_RL_BUF;
        }
        ia_rl_uio(&uio, iov, 32, 32 * (size_t)IA_RL_BUF, UIO_WRITE, td);
        error = i->kern_writev(td, nb[1], &uio);
        ia_errno(ctx, error, 0, "a 2 MiB write into an empty non-blocking pipe is a partial success, not an error");
        iface_check(ctx, uio.uio_resid > 0 && uio.uio_resid < 32 * (ssize_t)IA_RL_BUF && ia_rl_avail(ctx, nb[0]) == 32 * IA_RL_BUF - uio.uio_resid,
            "the partial write's uio_resid must be exactly the bytes the pipe did not take");
        ia_rl_close2(ctx, nb);
    }

    /* A socketpair: bytes go to the other end, EAGAIN when its buffer is full, EPIPE (+ the SIGPIPE rules) once the peer is closed. */
    if (ia_errno(ctx, kern_socketpair(td, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv), 0, "create a non-blocking socketpair")) {
        iov[0].iov_base = "sock"; iov[0].iov_len = 4;
        ia_rl_uio(&uio, iov, 1, 4, UIO_WRITE, td);
        ia_errno(ctx, i->kern_writev(td, sv[0], &uio), 0, "write to a socket");
        iface_check(ctx, uio.uio_resid == 0 && ia_rl_avail(ctx, sv[1]) == 4, "the socket must hold the four bytes on its peer");
        error = ia_rl_get(ctx, sv[1], buf, sizeof(buf), &got);
        iface_check(ctx, error == 0 && got == 4 && memcmp(buf, "sock", 4) == 0, "socket bytes read back");
        total = 0;
        error = 0;
        for (k = 0; k < 4096 && error == 0; k++) {
            iov[0].iov_base = big; iov[0].iov_len = 8192;
            ia_rl_uio(&uio, iov, 1, 8192, UIO_WRITE, td);
            error = i->kern_writev(td, sv[0], &uio);
            if (error == 0)
                total += 8192 - (int)uio.uio_resid;
        }
        ia_errno(ctx, error, EAGAIN, "a write to a full non-blocking socket must be EAGAIN");
        iface_check(ctx, ia_rl_avail(ctx, sv[1]) > 0 && total > 0, "the full socket holds nothing");
        ia_rl_epipe(ctx, i->kern_writev, sv[0], sv[1], true, "writing a socket whose peer closed must be EPIPE");
        sv[1] = -1;
    }
    ia_rl_close2(ctx, sv);

    /* EPIPE on a pipe whose read end is closed (dofilewrite raises SIGPIPE itself for non-sockets). */
    if (ia_rl_pipe(ctx, rp, 0)) {
        ia_rl_epipe(ctx, i->kern_writev, rp[1], rp[0], false, "writing a pipe whose read end closed must be EPIPE");
        rp[0] = -1;
    }
out:
    ia_rl_close2(ctx, rp);
    ia_rl_close2(ctx, nb);
    ia_rl_close2(ctx, sv);
    if (big != NULL)
        free(big, M_TEMP);
    if (ia_rl_pipe(ctx, lowp, 0)) {
        iface_check(ctx, lowp[0] == low0 && lowp[1] == low1, "the descriptor table is not as it was: a pipe or socket descriptor leaked");
        ia_rl_close2(ctx, lowp);
    }
}

static void
ia_relay_readv_case(struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct thread *td = ctx->td;
    struct iovec iov[3];
    struct uio uio;
    int rp[2], sv[2], low[2], probe[2], error, type, low0, low1;
    u_int flag;
    ssize_t resid;
    char a[2], b[3], c[8];

    rp[0] = rp[1] = sv[0] = sv[1] = low[0] = low[1] = probe[0] = probe[1] = -1;
    if (!iface_check(ctx, i->kern_readv != NULL, "kern_readv is unbound"))
        return;
    if (ia_checkpoint(ctx, IFACE_CASE_FIXTURE) != 0 || ia_checkpoint(ctx, IFACE_CASE_RUNNING) != 0)
        return;
    iface_check(ctx, (void *)i->kern_readv == (void *)kern_readv, "the import is not the kernel's own kern_readv (a RAW import, no thunk)");
    if (!ia_rl_pipe(ctx, low, 0))
        return;
    low0 = low[0];
    low1 = low[1];
    ia_rl_close2(ctx, low);

    /* A scatter read of three iovecs (2 + 3 + 8 bytes) from nine queued bytes: the kernel fills them in order, the third partly; the short read is SUCCESS with uio_resid = unfilled. */
    if (ia_rl_pipe(ctx, rp, O_NONBLOCK)) {
        resid = -1;
        error = ia_rl_put(ctx, rp[1], "abcdefghi", 9, &resid);
        iface_check(ctx, error == 0 && resid == 0, "feed nine bytes");
        memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b)); memset(c, 0, sizeof(c));
        iov[0].iov_base = a; iov[0].iov_len = sizeof(a);
        iov[1].iov_base = b; iov[1].iov_len = sizeof(b);
        iov[2].iov_base = c; iov[2].iov_len = sizeof(c);
        ia_rl_uio(&uio, iov, 3, sizeof(a) + sizeof(b) + sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, rp[0], &uio);
        ia_errno(ctx, error, 0, "scatter read of nine bytes into 2 + 3 + 8");
        iface_check(ctx, uio.uio_resid == 4, "uio_resid must be the 4 bytes of the third buffer that stayed unfilled");
        iface_check(ctx, memcmp(a, "ab", 2) == 0 && memcmp(b, "cde", 3) == 0 && memcmp(c, "fghi", 4) == 0 && c[4] == 0, "the bytes must land in iovec order, the tail untouched");
        iface_check(ctx, ia_rl_avail(ctx, rp[0]) == 0, "the read must have consumed the queued bytes");

        /* EAGAIN: nothing to read on a non-blocking pipe; no byte moved, resid unchanged. */
        iov[0].iov_base = c; iov[0].iov_len = sizeof(c);
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, rp[0], &uio);
        ia_errno(ctx, error, EAGAIN, "a read of an empty non-blocking pipe must be EAGAIN (EWOULDBLOCK), not a sleep");
        iface_check(ctx, uio.uio_resid == (ssize_t)sizeof(c), "an EAGAIN read must leave uio_resid unchanged");

        /* A zero-length read is success even when nothing is readable. */
        ia_rl_uio(&uio, iov, 1, 0, UIO_READ, td);
        iov[0].iov_len = 0;
        ia_errno(ctx, i->kern_readv(td, rp[0], &uio), 0, "zero-length read");

        /* Data then EOF: bytes written before the writer closed are read, THEN 0 bytes with resid unchanged (end of file is not an error). */
        resid = -1;
        iface_check(ctx, ia_rl_put(ctx, rp[1], "xyz", 3, &resid) == 0 && resid == 0, "feed three bytes");
        ia_close(ctx, rp[1]);
        rp[1] = -1;
        iov[0].iov_base = c; iov[0].iov_len = sizeof(c);
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, rp[0], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == (ssize_t)sizeof(c) - 3 && memcmp(c, "xyz", 3) == 0, "the data written before the writer closed must be read");
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, rp[0], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == (ssize_t)sizeof(c), "end of file (every write end closed) must be 0 bytes, no error, uio_resid unchanged");
        ia_rl_close2(ctx, rp);
    }
    /* Bad descriptors; a FreeBSD pipe is bidirectional, so BOTH ends read (fd[1] reads what was written through fd[0]). */
    if (ia_rl_pipe(ctx, rp, O_NONBLOCK)) {
        iov[0].iov_base = c; iov[0].iov_len = 1;
        ia_rl_uio(&uio, iov, 1, 1, UIO_READ, td);
        ia_errno(ctx, i->kern_readv(td, -1, &uio), EBADF, "reading descriptor -1 must be EBADF");
        ia_rl_uio(&uio, iov, 1, 1, UIO_READ, td);
        ia_errno(ctx, i->kern_readv(td, 9999, &uio), EBADF, "reading an unopened descriptor must be EBADF");
        iface_check(ctx, ia_rl_put(ctx, rp[0], "q", 1, &resid) == 0 && resid == 0, "feed through fd[0]");
        ia_rl_uio(&uio, iov, 1, 1, UIO_READ, td);
        error = i->kern_readv(td, rp[1], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == 0 && c[0] == 'q', "fd[1] of a pipe reads what fd[0] wrote");
        if (ia_rl_file(ctx, rp[0], &type, &flag, NULL))
            iface_check(ctx, type == DTYPE_PIPE && (flag & FREAD) != 0 && (flag & FNONBLOCK) != 0, "the pipe end is not a non-blocking DTYPE_PIPE with FREAD");
        ia_close(ctx, rp[0]);
        ia_rl_uio(&uio, iov, 1, 1, UIO_READ, td);
        ia_errno(ctx, i->kern_readv(td, rp[0], &uio), EBADF, "reading a closed descriptor must be EBADF");
        rp[0] = -1;
        ia_rl_close2(ctx, rp);
    }

    /* A non-blocking socketpair: EAGAIN while empty, the bytes in order, EOF (0) when the peer closed. */
    if (ia_errno(ctx, kern_socketpair(td, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv), 0, "create a non-blocking socketpair")) {
        iov[0].iov_base = c; iov[0].iov_len = sizeof(c);
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        ia_errno(ctx, i->kern_readv(td, sv[0], &uio), EAGAIN, "a read of an empty non-blocking socket must be EAGAIN");
        iface_check(ctx, uio.uio_resid == (ssize_t)sizeof(c), "an EAGAIN socket read must leave uio_resid unchanged");
        iface_check(ctx, ia_rl_put(ctx, sv[1], "12345", 5, &resid) == 0 && resid == 0, "feed a socket");
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, sv[0], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == (ssize_t)sizeof(c) - 5 && memcmp(c, "12345", 5) == 0, "socket bytes in order, short read is success");
        ia_close(ctx, sv[1]);
        sv[1] = -1;
        ia_rl_uio(&uio, iov, 1, sizeof(c), UIO_READ, td);
        error = i->kern_readv(td, sv[0], &uio);
        iface_check(ctx, error == 0 && uio.uio_resid == (ssize_t)sizeof(c), "a socket whose peer closed must read 0 bytes without an error");
        ia_rl_close2(ctx, sv);
    }
    if (ia_rl_pipe(ctx, probe, 0)) {
        iface_check(ctx, probe[0] == low0 && probe[1] == low1, "the descriptor table is not as it was: a pipe or socket descriptor leaked");
        ia_rl_close2(ctx, probe);
    }
}


int
iface_run_import_a(const char *id, struct iface_context *ctx)
{
    const struct lkl_kimports *i = ctx->imports;
    struct timespec before, after, observed;
    cap_rights_t rights, expected;
    u_int critical;
    int error, status;

    if (IA_IS(cpuset_setthread))
        return (iface_isolation_run_owned(ctx, ia_cpuset_owned));
    if (IA_IS(update_gdt_fsbase))
        return (iface_isolation_run_owned(ctx, ia_gdt_fs_owned));
    if (IA_IS(update_gdt_gsbase))
        return (iface_isolation_run_owned(ctx, ia_gdt_gs_owned));
    if (IA_IS(shm_file_info) || IA_IS(shm_map) || IA_IS(shm_unmap) || IA_IS(pmap_kextract) || IA_IS(m_get2) || IA_IS(smp_rendezvous) ||
        IA_IS(shm_create) || IA_IS(kern_ftruncate) || IA_IS(kq_op) ||
        IA_IS(kern_socketpair) || IA_IS(kern_writev) || IA_IS(kern_readv))
        return (iface_isolation_run_retired(ctx, ia_native_child, ia_native_retire));

    if (IA_IS(cpu_fork_kthread_handler))
        return (ia_isolated(ctx, NULL, ia_child_context));
    if (IA_IS(endpoint_cred_set))
        return (ia_isolated(ctx, ia_prepare_credential, ia_child_credential));
    if (IA_IS(exit1))
        return (ia_isolated(ctx, NULL, ia_child_exit));
    if (IA_IS(fork1))
        return (ia_isolated(ctx, NULL, ia_child_context));
    if (IA_IS(kern_thr_exit))
        return (ia_isolated(ctx, NULL, ia_child_thr_exit));

    if (IA_IS(copyin) || IA_IS(copyinstr) || IA_IS(copyout))
        return (ia_copy(id, ctx));
    if (IA_IS(callout_init) || IA_IS(callout_reset_sbt_on) || IA_IS(callout_stop_safe))
        return (ia_callout(ctx));
    if (IA_IS(_sleep))
        return (ia_sleep(ctx));
    if (IA_IS(PHYS_TO_VM_PAGE) || IA_IS(free) || IA_IS(kernel_arena) ||
        IA_IS(kmem_malloc) || IA_IS(kmem_free))
        return (ia_memory(id, ctx));
    if (IA_IS(crhold) || IA_IS(crfree))
        return (ia_credential(ctx));
    if (IA_IS(fpugetregs) || IA_IS(fpusetregs))
        return (ia_fpu(id, ctx));
    if (IA_IS(kern_openat) || IA_IS(kern_close) || IA_IS(kern_preadv) ||
        IA_IS(kern_pwritev) || IA_IS(fget) || IA_IS(fdrop) || IA_IS(finstall))
        return (iface_isolation_run_retired(ctx, ia_native_child, ia_native_retire));
    if (IA_IS(kern_socket) || IA_IS(kern_bindat) || IA_IS(kern_connectat) ||
        IA_IS(kern_listen) || IA_IS(kern_accept) || IA_IS(kern_getsockname) ||
        IA_IS(kern_getpeername) || IA_IS(kern_getsockopt) || IA_IS(kern_setsockopt) ||
        IA_IS(kern_ioctl) || IA_IS(kern_sendit) || IA_IS(kern_recvit) ||
        IA_IS(kern_shutdown) || IA_IS(free_soname))
        return (iface_isolation_run_retired(ctx, ia_native_child, ia_native_retire));
    if (IA_IS(cap_rights_init_)) {
        bzero(&rights, sizeof(rights));
        cap_rights_init(&expected);
        iface_check(ctx, i->cap_rights_init_(CAP_RIGHTS_VERSION, &rights,
            (uint64_t)0) == &rights, "rights initializer returns native object");
        iface_check(ctx, memcmp(&rights, &expected, sizeof(rights)) == 0 &&
            cap_rights_is_valid(&rights), "empty rights have native version/index bits");
        i->cap_rights_init_(CAP_RIGHTS_VERSION, &rights, CAP_READ, CAP_WRITE,
            (uint64_t)0);
        iface_check(ctx, cap_rights_is_set(&rights, CAP_READ, CAP_WRITE) &&
            !cap_rights_is_set(&rights, CAP_FSTAT), "rights initializer sets exactly requested permissions");
        return (0);
    }
    if (IA_IS(ldt_set))
        return (iface_run_native_coverage("loader.amd64_set_ldt", ctx));
    if (IA_IS(arc4rand)) {
        IFACE_SHARED_ARC4RAND(ctx, i->arc4rand);
        return (0);
    }
    if (IA_IS(ia32_syscall)) {
        /*
         * The core identifies the entry stub of a syscall by the `call` that pushed the return address below the trapframe: `e8 rel32` to ia32_syscall for
         * int0x80_syscall, to amd64_syscall for fast_syscall (core/vec/vec_syscall.c vec_entry_is_int80).  Check the premise on THIS kernel: the import is the
         * kernel's ia32_syscall, and the stubs call exactly those two handlers (int0x80 stub: ia32_syscall only; fast_syscall stub: amd64_syscall only).
         */
#if LKL_STOCK_11_0
        extern char Xint0x80_syscall[], Xfast_syscall[];
        extern char Xfast_syscall32[], as_lapic_eoi[];
#else
        extern char Xint0x80_syscall_pti[], Xfast_syscall_pti[];
#endif
        extern void amd64_syscall(struct thread *, int);
        extern void ia32_syscall(struct trapframe *);
        const unsigned char *s, *int80_stub, *fast_stub;
        size_t int80_len, fast_len;
        unsigned int k;
        int int_ia32 = 0, int_amd64 = 0, fast_ia32 = 0, fast_amd64 = 0;
#if LKL_STOCK_11_0
        /* 11.0 predates PTI: bound each native stub by its next real symbol,
         * not by bytes belonging to the following kernel function. */
        int80_stub = (const unsigned char *)Xint0x80_syscall;
        fast_stub = (const unsigned char *)Xfast_syscall;
        int80_len = (uintptr_t)as_lapic_eoi - (uintptr_t)int80_stub;
        fast_len = (uintptr_t)Xfast_syscall32 - (uintptr_t)fast_stub;
#else
        int80_stub = (const unsigned char *)Xint0x80_syscall_pti;
        fast_stub = (const unsigned char *)Xfast_syscall_pti;
        int80_len = 0x130;
        fast_len = 0x1e0;
#endif
        if (!iface_check(ctx, int80_len >= 5 && int80_len <= 0x200 &&
            fast_len >= 5 && fast_len <= 0x200,
            "native syscall entry-stub symbol boundaries are invalid"))
            return (0);

        if (!iface_check(ctx, i->ia32_syscall != NULL, "ia32_syscall import is unbound"))
            return (0);
        iface_check(ctx, (void *)i->ia32_syscall == (void *)ia32_syscall && (void *)ia32_syscall != (void *)amd64_syscall,
            "the import is the kernel's ia32_syscall, distinct from amd64_syscall");
        for (s = int80_stub, k = 0; k < int80_len - 5; k++) {
			if (s[k] == 0xe8) {
				uintptr_t t = (uintptr_t)(s + k + 5) + (intptr_t)*(const int32_t *)(s + k + 1);

				int_ia32 += t == (uintptr_t)ia32_syscall;
				int_amd64 += t == (uintptr_t)amd64_syscall;
			}
		}
        for (s = fast_stub, k = 0; k < fast_len - 5; k++) {
			if (s[k] == 0xe8) {
				uintptr_t t = (uintptr_t)(s + k + 5) + (intptr_t)*(const int32_t *)(s + k + 1);

				fast_ia32 += t == (uintptr_t)ia32_syscall;
				fast_amd64 += t == (uintptr_t)amd64_syscall;
			}
		}
        iface_check(ctx, int_ia32 == 1 && int_amd64 == 0, "the int $0x80 stub calls ia32_syscall (once) and never amd64_syscall");
        iface_check(ctx, fast_amd64 == 1 && fast_ia32 == 0, "the fast_syscall stub calls amd64_syscall (once) and never ia32_syscall");
        return (0);
    }
    if (IA_IS(thread_unwind_safe)) {
        if (!iface_check(ctx, i->thread_unwind_safe != NULL, "thread_unwind_safe import is unbound"))
            return (0);
        critical = ctx->td->td_critnest;
        iface_check(ctx, critical == 0 && ctx->td->td_pinned == 0 && i->thread_unwind_safe() == 1,
            "an ordinary ioctl thread (no critical section, no pin) may be abandoned");
        (i->critical_enter)();
        iface_check(ctx, i->thread_unwind_safe() == 0, "a critical section (every spin mutex implies one) forbids the unwind");
        (i->critical_exit)();
        sched_pin();
        iface_check(ctx, i->thread_unwind_safe() == 0, "a pinned thread forbids the unwind");
        sched_unpin();
        iface_check(ctx, i->thread_unwind_safe() == 1, "unwind allowed again after unpin and critical_exit");
        return (0);
    }
    if (IA_IS(critical_enter) || IA_IS(critical_exit)) {
        critical = ctx->td->td_critnest;
        (i->critical_enter)();
        IFACE_SHARED_CRITICAL_ENTER(ctx,
            ctx->td == curthread && ctx->td->td_critnest == critical + 1);
        (i->critical_exit)();
        IFACE_SHARED_CRITICAL_EXIT(ctx, ctx->td->td_critnest == critical);
        return (0);
    }
    if (IA_IS(hz)) {
        iface_check(ctx, i->hz != NULL && *i->hz == hz && *i->hz > 0,
            "imported hz equals live native scheduler tick frequency");
        return (0);
    }
    if (IA_IS(kern_clock_gettime)) {
        nanouptime(&before);
        error = i->kern_clock_gettime(ctx->td, CLOCK_MONOTONIC, &observed);
        nanouptime(&after);
        if (ia_errno(ctx, error, 0, "read native monotonic clock"))
            iface_check(ctx, observed.tv_nsec >= 0 && observed.tv_nsec < 1000000000 &&
                timespeccmp(&observed, &before, >=) && timespeccmp(&observed, &after, <=),
                "imported clock lies within native monotonic observations");
        ia_errno(ctx, i->kern_clock_gettime(ctx->td, INT_MAX, &observed), EINVAL,
            "clock rejects invalid clock identifier");
        return (0);
    }
    if (IA_IS(kern_yield)) {
        critical = ctx->td->td_critnest;
        i->kern_yield(PRI_USER);
        IFACE_SHARED_YIELD(ctx,
            curthread == ctx->td && ctx->td->td_critnest == critical);
        return (0);
    }
    if (IA_IS(kern_sigaction))
        return (ia_isolated(ctx, NULL, ia_child_sigaction));
    if (IA_IS(kern_wait6)) {
        /* Self cannot be its own child: never consume an unrelated zombie. */
        status = 0;
        ia_errno(ctx, i->kern_wait6(ctx->td, P_PID, ctx->td->td_proc->p_pid,
            &status, WEXITED | WNOHANG | WNOWAIT, NULL, NULL), ECHILD,
            "wait6 rejects nonchild without sleeping or reaping");
        ia_errno(ctx, i->kern_wait6(ctx->td, P_PID, ctx->td->td_proc->p_pid,
            &status, WNOHANG, NULL, NULL), EINVAL,
            "wait6 requires an event-selection option");
        return (ia_isolated(ctx, NULL, ia_child_context));
    }
    return (ENOENT);
}
