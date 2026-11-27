/* Private-vector callbacks retain a control hold and owned result storage
 * through isolation's process_exit release, even after normal COLLECT.
 * The detach fixture forces a parked native user sibling through SINGLE_EXIT,
 * then restores its vector before the dedicated CLI child immediately exits.
 */
#include "iface_internal.h"
#include "iface_isolation.h"
#include "iface_control.h"
#include "iface_hook_protocol.h"
#include "iface_lifecycle.h"
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/kernel.h>
#include <sys/signalvar.h>
#include <sys/syscall.h>
#include <sys/sysent.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <machine/atomic.h>
#include <machine/frame.h>
#include <machine/trap.h>
#include "../lkl_loader/lkl_compat110.h"

static MALLOC_DEFINE(M_IFACE_HOOK, "iface hook", "isolated hook observations");

enum hook_kind {
    HOOK_CALL, HOOK_FETCH, HOOK_RETVAL, HOOK_SENDSIG, HOOK_TRAP, HOOK_DETACH
};
struct hook_state {
    struct sysentvec native;
    struct iface_context ctx;
    struct iface_result result;
    struct mtx lock;
    struct thread *leader;
    struct thread *worker;
    enum hook_kind kind;
    unsigned calls, fetches, returns, signals, traps, fault_hits, bad;
    uint64_t fault_address;
    volatile u_int detaches, detach_bad;
    lwpid_t worker_tid;
    bool parked, retiring, retired;
};

static uint64_t
hook_now(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

/* Short interruptible sleeps also notice controller cancellation without
 * introducing a callback or leaving an unbounded waiter behind. */
static int
hook_ticks(struct hook_state *state)
{
    uint64_t now, ticks;

    now = hook_now();
    if (now >= state->ctx.deadline_ns)
        return (0);
    ticks = ((state->ctx.deadline_ns - now) * hz + 999999999ULL) /
        1000000000ULL;
    return ((int)MIN(MAX(ticks, 1), (uint64_t)MAX(hz / 20, 1)));
}

static u_int
hook_syscall_code(struct thread *td)
{
#if LKL_STOCK_11_0
    u_int code;

    /* 11.0 keeps syscall_args local to syscallenter.  The CLI uses
     * syscall(SYS_getpid/ppid), so cpu_fetch_syscall_args reads tf_rdi
     * when tf_rax names the SYS_syscall wrapper (trap.c:882-890). */
    if (td->td_frame == NULL)
        return ((u_int)-1);
    code = (u_int)td->td_frame->tf_rax;
    if (code == SYS_syscall || code == SYS___syscall)
        code = (u_int)td->td_frame->tf_rdi;
    return (code);
#else
    return (td->td_sa.code);
#endif
}

static int
hook_call(struct thread *td, void *args __unused)
{
    struct hook_state *state = iface_isolation_vector_cookie(td);
    if (state == NULL)
        return (EINVAL);
    state->calls++;
    if (hook_syscall_code(td) == SYS_getpid) {
        td->td_retval[0] = 0x12345;
        return (0);
    }
    if (hook_syscall_code(td) == SYS_getppid)
        return (EACCES);
    state->bad++;
    return (EINVAL);
}

#if LKL_STOCK_11_0
static int
hook_fetch(struct thread *td, struct syscall_args *sa)
#else
static int
hook_fetch(struct thread *td)
#endif
{
    struct hook_state *state = iface_isolation_vector_cookie(td);
    struct sysent *callp;
    u_int code;
    int error;

    if (state == NULL)
        return (EINVAL);
#if LKL_STOCK_11_0
    error = state->native.sv_fetch_syscall_args(td, sa);
    code = sa->code;
    callp = sa->callp;
#else
    error = state->native.sv_fetch_syscall_args(td);
    code = td->td_sa.code;
    callp = td->td_sa.callp;
#endif
    if (code == SYS_getpid || code == SYS_getppid) {
        state->fetches++;
        if (error != 0 || callp == NULL ||
            callp != &td->td_proc->p_sysent->sv_table[code])
            state->bad++;
    }
    return (error);
}

static void
hook_retval(struct thread *td, int error)
{
    struct hook_state *state = iface_isolation_vector_cookie(td);
    if (state == NULL)
        return;
    if (hook_syscall_code(td) == SYS_getpid ||
        hook_syscall_code(td) == SYS_getppid) {
        state->returns++;
        if (error != 0)
            state->bad++;
    }
    state->native.sv_set_syscall_retval(td, error);
}

static void
hook_sendsig(void (*handler)(int), struct ksiginfo *info, struct __sigset *mask)
{
    struct hook_state *state = iface_isolation_vector_cookie(curthread);
    if (state == NULL)
        return;
    if (info->ksi_signo == SIGUSR1)
        state->signals++;
    state->native.sv_sendsig(handler, info, mask);
}

static int
hook_trap(struct thread *td)
{
    struct hook_state *state = iface_isolation_vector_cookie(td);
    if (state == NULL)
        return (1);
    state->traps++;
    if (td->td_frame == NULL || td->td_frame->tf_trapno != T_PAGEFLT)
        state->bad++;
    else if ((uint64_t)td->td_frame->tf_addr == state->fault_address)
        state->fault_hits++;
    return (state->native.sv_trap != NULL ? state->native.sv_trap(td) : 1);
}

static void
hook_thread_detach(struct thread *td)
{
    struct hook_state *state = iface_isolation_vector_cookie(td);

    if (state == NULL)
        return;
    /* Native thread_suspend_check releases PROC_LOCK before this callback.
     * No control lock, allocation, or syscall is needed in the callback. */
    if (td != curthread || td != state->worker ||
        td == state->leader || td->td_tid != state->worker_tid ||
        (td->td_proc->p_flag & P_SINGLE_EXIT) == 0 ||
        td->td_proc->p_singlethread != state->leader)
        atomic_add_int(&state->detach_bad, 1);
    atomic_add_rel_int(&state->detaches, 1);
    if (state->native.sv_thread_detach != NULL)
        state->native.sv_thread_detach(td);
}

static int
hook_configure(struct sysentvec *vector, const struct sysentvec *native,
    void *arg)
{
    struct hook_state *state = arg;
    state->native = *native;
    switch (state->kind) {
    case HOOK_CALL:
        if (vector->sv_size <= SYS_getppid)
            return (EINVAL);
        vector->sv_table[SYS_getpid].sy_call = hook_call;
        vector->sv_table[SYS_getppid].sy_call = hook_call;
        break;
    case HOOK_FETCH:
        if (native->sv_fetch_syscall_args == NULL)
            return (EOPNOTSUPP);
        vector->sv_fetch_syscall_args = hook_fetch;
        break;
    case HOOK_RETVAL:
        if (native->sv_set_syscall_retval == NULL)
            return (EOPNOTSUPP);
        vector->sv_set_syscall_retval = hook_retval;
        break;
    case HOOK_SENDSIG:
        if (native->sv_sendsig == NULL)
            return (EOPNOTSUPP);
        vector->sv_sendsig = hook_sendsig;
        break;
    case HOOK_TRAP:
        vector->sv_trap = hook_trap;
        break;
    case HOOK_DETACH:
        vector->sv_thread_detach = hook_thread_detach;
        break;
    }
    return (0);
}

static void
hook_release(void *arg)
{
    struct hook_state *state = arg;

    iface_control_drop(&state->ctx);
    mtx_destroy(&state->lock);
    free(state, M_IFACE_HOOK);
}

/* These commands borrow the process-owned cookie. process_exit cannot release
 * it while this process still has executing threads. No ioctl-stack pointers
 * are published; the worker is never forced to exit inside the cdev handler.
 */
int
iface_hook_ioctl(unsigned long command, void *data, struct thread *td)
{
    struct iface_hook_request *request = data;
    struct hook_state *state;
    struct proc *p;
    int error, ticks;

    if (command != IFACE_IOCTL_HOOK_PARK &&
        command != IFACE_IOCTL_HOOK_RETIRE)
        return (ENOTTY);
    if (request->version != IFACE_HOOK_VERSION || request->reserved != 0 ||
        request->token == 0 || td != curthread)
        return (EINVAL);
    state = iface_isolation_vector_cookie(td);
    if (state == NULL || state->kind != HOOK_DETACH ||
        request->token != state->result.token)
        return (EPERM);
    if (iface_case_cancelled(&state->ctx))
        return (ECANCELED);
    p = td->td_proc;
    if (command == IFACE_IOCTL_HOOK_PARK) {
        if (td == state->leader)
            return (EINVAL);
        mtx_lock(&state->lock);
        if (state->worker != NULL || state->retiring || state->retired) {
            mtx_unlock(&state->lock);
            return (EBUSY);
        }
        PROC_LOCK(p);
        error = p->p_numthreads == 2 ? 0 : EINVAL;
        PROC_UNLOCK(p);
        if (error != 0) {
            mtx_unlock(&state->lock);
            return (error);
        }
        state->worker = td;
        state->worker_tid = td->td_tid;
        state->parked = true;
        wakeup(state);
        for (;;) {
            ticks = hook_ticks(state);
            if (ticks == 0) {
                error = ETIMEDOUT;
                break;
            }
            error = msleep(state, &state->lock, PWAIT | PCATCH,
                "ifhkpark", ticks);
            if (error != 0 && error != EWOULDBLOCK)
                break;
            mtx_unlock(&state->lock);
            error = iface_case_cancelled(&state->ctx) ? ECANCELED : 0;
            mtx_lock(&state->lock);
            if (error != 0)
                break;
        }
        state->parked = false;
        mtx_unlock(&state->lock);
        /* SINGLE_EXIT's interruption must unwind devfs/ioctl references first.
         * Native userret then calls thread_suspend_check(0) and our hook. */
        return (error);
    }
    if (td != state->leader)
        return (EPERM);
    mtx_lock(&state->lock);
    if (state->retiring || state->retired) {
        mtx_unlock(&state->lock);
        return (EALREADY);
    }
    while (!state->parked) {
        ticks = hook_ticks(state);
        if (ticks == 0) {
            mtx_unlock(&state->lock);
            return (ETIMEDOUT);
        }
        error = msleep(state, &state->lock, PWAIT | PCATCH,
            "ifhkready", ticks);
        if (error != 0 && error != EWOULDBLOCK) {
            mtx_unlock(&state->lock);
            return (error);
        }
        mtx_unlock(&state->lock);
        error = iface_case_cancelled(&state->ctx) ? ECANCELED : 0;
        mtx_lock(&state->lock);
        if (error != 0) {
            mtx_unlock(&state->lock);
            return (error);
        }
    }
    state->retiring = true;
    mtx_unlock(&state->lock);
    error = iface_case_checkpoint(&state->ctx, IFACE_CASE_RUNNING);
    if (error != 0)
        return (error);
    PROC_LOCK(p);
    if (p->p_numthreads != 2 || p->p_singlethread != NULL ||
        (p->p_flag & (P_WEXIT | P_TRACED)) != 0) {
        PROC_UNLOCK(p);
        return (EBUSY);
    }
    error = thread_single(p, SINGLE_EXIT);
    state->retired = error == 0 && p->p_numthreads == 1 &&
        p->p_exitthreads == 0;
    PROC_UNLOCK(p);
    return (error != 0 ? EBUSY : state->retired ? 0 : EIO);
}

static int
hook_callback(const char *id, struct iface_context *ctx)
{
    struct iface_context native_ctx = *ctx;
    struct iface_result native_result = *ctx->result;
    const char *native_id;
    int (*run)(const char *, struct iface_context *) = iface_run_import;
    int error;

    if (ctx->result->phase != IFACE_PHASE_RUN)
        return (EINVAL);
    if (strcmp(id, "hook.kimports.callout_reset_sbt_on.fn") == 0)
        native_id = "kimports.callout_reset_sbt_on";
    else if (strcmp(id, "hook.kimports.cpu_fork_kthread_handler.fn") == 0)
        native_id = "kimports.cpu_fork_kthread_handler";
    else if (strcmp(id, "hook.kimports.kproc_create.fn") == 0) {
        native_id = "kimports.kproc_create";
        run = iface_run_lifecycle;
    } else if (strcmp(id, "hook.kimports.kproc_kthread_add.fn") == 0) {
        native_id = "kimports.kproc_kthread_add";
        run = iface_run_lifecycle;
    } else if (strcmp(id, "hook.kimports.solisten_upcall_set.func") == 0)
        native_id = "kimports.solisten_upcall_set";
    else if (strcmp(id, "hook.kimports.soupcall_set.func") == 0)
        native_id = "kimports.soupcall_set";
    else if (strcmp(id, "hook.kevent_copyops.k_copyin") == 0 || strcmp(id, "hook.kevent_copyops.k_copyout") == 0)
        native_id = "kimports.kq_op";   /* the kernel calls the thunk's copy callbacks on every ADD / DEL / WAIT (ia_kq_case) */
    else if (strcmp(id, "hook.kimports.smp_rendezvous.action") == 0)
        native_id = "kimports.smp_rendezvous";   /* the action callback (core: membarrier_ipi_action): run exactly once on every CPU, counted per CPU by ia_smp_case */
    else if (strcmp(id, "hook.kimports.smp_rendezvous.setup") == 0)
        native_id = "kimports.smp_rendezvous";   /* the setup callback the import runs once on every CPU (ia_smp_case) */
    else if (strcmp(id, "hook.moduledata.evhand") == 0) {
        native_id = "loader.moduledata_t";
        run = iface_run_declaration;
    } else
        return (ENOENT);

    /* Existing native fixtures select their trampoline/worker paths by the
     * result ID as well as the runner argument. Keep the public hook identity
     * untouched, including when isolation retains its own async result copy. */
    strlcpy(native_result.id, native_id, sizeof(native_result.id));
    native_ctx.result = &native_result;
    error = run(native_id, &native_ctx);
    strlcpy(native_result.id, ctx->result->id, sizeof(native_result.id));
    *ctx->result = native_result;
    return (error);
}

int
iface_run_hook(const char *id, struct iface_context *ctx)
{
    struct hook_state *state;
    struct iface_hook_input input;
    enum hook_kind kind;
    int error;

    if (strcmp(id, "hook.sysent.sy_call") == 0)
        kind = HOOK_CALL;
    else if (strcmp(id, "hook.sysentvec.sv_fetch_syscall_args") == 0)
        kind = HOOK_FETCH;
    else if (strcmp(id, "hook.sysentvec.sv_set_syscall_retval") == 0)
        kind = HOOK_RETVAL;
    else if (strcmp(id, "hook.sysentvec.sv_sendsig") == 0)
        kind = HOOK_SENDSIG;
    else if (strcmp(id, "hook.sysentvec.sv_trap") == 0)
        kind = HOOK_TRAP;
    else if (strcmp(id, "hook.sysentvec.sv_thread_detach") == 0)
        kind = HOOK_DETACH;
    else
        return (hook_callback(id, ctx));

    if (ctx->result->phase == IFACE_PHASE_ARM) {
        bzero(&input, sizeof(input));
        if (kind == HOOK_TRAP) {
            error = ctx->result->user_length < sizeof(input) ? EINVAL :
                ctx->imports->copyin(
                    (void *)(uintptr_t)ctx->result->user_pointer,
                    &input, sizeof(input));
            if (error != 0 || input.fault_address == 0)
                return (error != 0 ? error : EINVAL);
        }
        state = malloc(sizeof(*state), M_IFACE_HOOK, M_NOWAIT | M_ZERO);
        if (state == NULL)
            return (ENOMEM);
        state->kind = kind;
        state->fault_address = input.fault_address;
        state->ctx = *ctx;
        state->result = *ctx->result;
        state->result.user_pointer = 0;
        state->result.user_length = 0;
        state->ctx.result = &state->result;
        state->leader = ctx->td;
        mtx_init(&state->lock, "iface hook", NULL, MTX_DEF);
        iface_control_hold(&state->ctx);
        error = iface_isolation_attach_vector(ctx->td, hook_configure,
            state, hook_release);
        if (error != 0) {
            hook_release(state);
        } else {
            error = iface_case_checkpoint(&state->ctx, IFACE_CASE_FIXTURE);
            if (error == 0 && kind != HOOK_DETACH)
                error = iface_case_checkpoint(&state->ctx, IFACE_CASE_RUNNING);
            if (error != 0)
                (void)iface_isolation_detach_vector(ctx->td);
        }
        iface_check(ctx, error == 0, "isolated hook attachment failed");
        return (error);
    }
    if (ctx->result->phase != IFACE_PHASE_COLLECT)
        return (EINVAL);
    state = iface_isolation_vector_cookie(ctx->td);
    if (state == NULL || state->kind != kind)
        return (EINVAL);
    error = ctx->result->user_length < sizeof(input) ? EINVAL :
        ctx->imports->copyin((void *)(uintptr_t)ctx->result->user_pointer,
            &input, sizeof(input));
    if (error == 0) {
        iface_check(ctx, state->bad == 0, "native hook context/return mismatch");
        switch (kind) {
        case HOOK_CALL:
            iface_check(ctx, state->calls == 2 &&
                input.syscall_return == 0x12345 && input.syscall_errno == EACCES,
                "sy_call success/error dispatch or user return mismatch");
            break;
        case HOOK_FETCH:
            iface_check(ctx, state->fetches == 2 && input.syscall_return > 0 &&
                input.syscall_errno == 0, "native argument-fetch dispatch mismatch");
            break;
        case HOOK_RETVAL:
            iface_check(ctx, state->returns == 2 && input.syscall_return > 0 &&
                input.syscall_errno == 0, "native syscall-return dispatch mismatch");
            break;
        case HOOK_SENDSIG:
            iface_check(ctx, state->signals == 1 && input.signal_count == 1,
                "native signal delivery did not reach hook and user handler");
            break;
        case HOOK_TRAP:
            iface_check(ctx, state->fault_hits == 1 && input.signal_count == 1,
                "specified user fault did not reach trap hook and user handler");
            break;
        case HOOK_DETACH:
            iface_check(ctx, state->retired &&
                atomic_load_acq_int(&state->detaches) == 1 &&
                atomic_load_acq_int(&state->detach_bad) == 0,
                "SINGLE_EXIT did not invoke exactly one owned sibling detach");
            PROC_LOCK(ctx->td->td_proc);
            iface_check(ctx, ctx->td == state->leader &&
                ctx->td->td_proc->p_numthreads == 1 &&
                ctx->td->td_proc->p_exitthreads == 0,
                "forced sibling retirement did not drain native exit threads");
            PROC_UNLOCK(ctx->td->td_proc);
            break;
        }
    }
    /* Even a failed copy/observation must restore before returning to user. */
    if (iface_isolation_detach_vector(ctx->td) != 0 && error == 0)
        error = EBUSY;
    if (error == 0 && ctx->result->failed_checks == 0)
        snprintf(ctx->result->detail, sizeof(ctx->result->detail),
            "native hooks: call=%u fetch=%u retval=%u signal=%u fault=%u/%u "
            "detach=%u tid=%d; vector restored; lease until process_exit",
            state->calls, state->fetches, state->returns, state->signals,
            state->fault_hits, state->traps,
            atomic_load_acq_int(&state->detaches), state->worker_tid);
    return (error);
}
