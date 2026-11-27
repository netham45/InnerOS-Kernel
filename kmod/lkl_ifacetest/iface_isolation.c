/* Native isolation ownership. No VM reset and no global vector mutations.
 *
 * Native sources: kern_fork.c (RFSTOPPED publication), kern_kthread.c
 * (kproc_create/exit), kern_exit.c (process_exit after sibling-thread drain),
 * subr_syscall.c (sysent cached across sy_call), kern_event.c (event drain).
 * A deadline cannot unwind a kernel stack blocked in an uninterruptible KPI.
 * Such a job remains owned, visible, and unload-blocking until actual reap.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/kthread.h>
#include <sys/sched.h>
#include <sys/malloc.h>
#include <sys/callout.h>
#include <sys/eventhandler.h>
#include <sys/signalvar.h>
#include <sys/syscall.h>
#include <sys/syscallsubr.h>
#include <sys/sysent.h>
#include <sys/unistd.h>
#include <sys/wait.h>
#include <machine/cpu.h>
#include <machine/atomic.h>
#include <net/vnet.h>
#include "iface_internal.h"
#include "iface_isolation.h"
#include "iface_control.h"

static MALLOC_DEFINE(M_IFACE_ISOLATION, "iface isolation", "native interface isolation");

struct isolation_orphan;

struct isolation_job {
    struct iface_context ctx;
    struct iface_result result;
    iface_isolation_child_fn prepare;
    iface_isolation_child_fn child_fn;
    iface_isolation_child_fn retire;
    bool owned;
    struct callout timer;
    struct proc *child;
    int error;
    int cancel_error;
    uint64_t started_ns;
    bool cancelled;
    bool completed; /* native resources retired; result is immutable */
    bool done;
    unsigned int references; /* submitting ioctl + executing worker */
    struct isolation_orphan *orphan;
    bool orphaned;
};

/* A timed-out job retains its original supervisor and module lease until
 * native retirement and process_dtor. A fresh supervisor may serve later
 * cases; neither a child nor a running callback is ever abandoned or freed.
 */
struct isolation_orphan {
    LIST_ENTRY(isolation_orphan) link;
    struct proc *supervisor;
    struct isolation_job *job;
};

struct isolation_vector {
    LIST_ENTRY(isolation_vector) link;
    struct proc *process;
    struct sysentvec *native;
    struct sysentvec clone;
    struct sysent *table;
    struct callout timer;
    bool detached;
    void *cookie;
    void (*release_cookie)(void *);
};

static struct mtx isolation_lock;
static LIST_HEAD(, isolation_vector) isolation_vectors;
static LIST_HEAD(, isolation_orphan) isolation_orphans;
static struct isolation_job *isolation_job;
static struct proc *isolation_supervisor;
static pid_t isolation_supervisor_pid;
static eventhandler_tag isolation_exit_tag;
static eventhandler_tag isolation_dtor_tag;
static bool isolation_initialized;
static bool isolation_stopping;
static char isolation_vector_name[] = "iface isolated native";

static uint64_t
isolation_now(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

/* Deadlines are capped at the protocol limit before reaching this helper. */
static int
isolation_ticks(uint64_t deadline)
{
    uint64_t now, ticks;

    now = isolation_now();
    if (deadline <= now)
        return (0);
    ticks = ((deadline - now) * hz + 999999999ULL) / 1000000000ULL;
    return ((int)MIN(ticks, (uint64_t)INT_MAX));
}

static void
isolation_job_release(struct isolation_job *job)
{
    mtx_assert(&isolation_lock, MA_OWNED);
    if (--job->references == 0) {
        if (!job->orphaned)
            free(job->orphan, M_IFACE_ISOLATION);
        free(job, M_IFACE_ISOLATION);
    }
}

/* isolation_lock prevents process_exit from retiring this proc pointer. */
static void
isolation_kill(struct proc *p)
{
    mtx_assert(&isolation_lock, MA_OWNED);
    if (p == NULL)
        return;
    PROC_LOCK(p);
    kern_psignal(p, SIGKILL);
    PROC_UNLOCK(p);
}

static void
isolation_job_timeout(void *arg)
{
    struct isolation_job *job = arg;

    if (!job->cancelled)
        job->cancel_error = ETIMEDOUT;
    job->cancelled = true;
    isolation_kill(job->child);
    wakeup(job);
}

static void
isolation_vector_timeout(void *arg)
{
    struct isolation_vector *vector = arg;

    isolation_kill(vector->process);
}

static void
isolation_process_exit(void *arg __unused, struct proc *p)
{
    struct isolation_vector *vector;

    /* Native exit1 invokes this with no proc lock, after all siblings exit.
     * This retires signal targets and private vectors, not the supervisor's
     * module lease: that requires init's real reap/process_dtor and drain.
     */
    mtx_lock(&isolation_lock);
    if (isolation_job != NULL && isolation_job->child == p)
        isolation_job->child = NULL;
    {
        struct isolation_orphan *orphan;

        LIST_FOREACH(orphan, &isolation_orphans, link) {
            if (orphan->job != NULL && orphan->job->child == p)
                orphan->job->child = NULL;
        }
    }
    LIST_FOREACH(vector, &isolation_vectors, link) {
        if (vector->process == p)
            break;
    }
    if (vector == NULL) {
        mtx_unlock(&isolation_lock);
        return;
    }
    PROC_LOCK(p);
    if (p->p_sysent == &vector->clone)
        p->p_sysent = vector->native;
    PROC_UNLOCK(p);
    vector->process = NULL;
    mtx_unlock(&isolation_lock);

    /* Retain list membership/module lease throughout callback drain. */
    callout_drain(&vector->timer);
    mtx_lock(&isolation_lock);
    LIST_REMOVE(vector, link);
    mtx_unlock(&isolation_lock);
    if (vector->release_cookie != NULL)
        vector->release_cookie(vector->cookie);
    free(vector->table, M_IFACE_ISOLATION);
    free(vector, M_IFACE_ISOLATION);
}

/* process_dtor is reached by init's real wait/reap, after thread_wait and
 * vm_waitproc. This is an observation, not completion of the UMA destructor
 * tail. fini additionally drains this event and checks PID disappearance.
 */
static void
isolation_process_dtor(void *arg __unused, struct proc *p)
{
    struct isolation_orphan *orphan;

    mtx_lock(&isolation_lock);
    if (p == isolation_supervisor) {
        isolation_supervisor = NULL;
        wakeup(&isolation_supervisor);
    }
    LIST_FOREACH(orphan, &isolation_orphans, link) {
        if (orphan->supervisor == p) {
            KASSERT(orphan->job == NULL,
                ("isolation supervisor reaped before job retirement"));
            LIST_REMOVE(orphan, link);
            break;
        }
    }
    mtx_unlock(&isolation_lock);
    if (orphan != NULL)
        free(orphan, M_IFACE_ISOLATION);
}

static void
isolation_start(struct proc *p)
{
    struct thread *td = FIRST_THREAD_IN_PROC(p);

    thread_lock(td);
    TD_SET_CAN_RUN(td);
#if __FreeBSD_version >= 1400000
    sched_add(td, SRQ_BORING | SRQ_HOLDTD);
#else
    sched_add(td, SRQ_BORING);
#endif
    thread_unlock(td);
}

/* Scope the executing native thread, including supervisor preparation whose
 * ctx->td deliberately names a stopped child rather than curthread. */
static int
isolation_call(struct iface_context *ctx, iface_isolation_child_fn fn)
{
    u_int critnest = curthread->td_critnest;
    int error;
#ifdef VIMAGE
    struct vnet *target = curvnet != NULL ? curvnet : vnet0;

    if (!iface_check(ctx, target != NULL &&
        target->vnet_magic_n == VNET_MAGIC_N,
        "owned native execution has no valid VNET context"))
        return (ENXIO);
    CURVNET_SET_QUIET(target);
    error = fn(ctx);
    if (!iface_check(ctx, curvnet == target,
        "owned native execution leaked its VNET context"))
        curvnet = target;
    CURVNET_RESTORE();
#else
    error = fn(ctx);
#endif
    iface_check(ctx, curthread->td_critnest == critnest,
        "owned native execution leaked critical nesting");
    return (error);
}

static void
isolation_child(void *arg)
{
    struct isolation_job *job = arg;
    bool run;

    mtx_lock(&isolation_lock);
    run = !job->cancelled && job->error == 0 &&
        isolation_now() < job->ctx.deadline_ns;
    mtx_unlock(&isolation_lock);
    job->ctx.td = curthread;
    if (run && job->retire == NULL) {
        job->error = iface_case_checkpoint(&job->ctx, IFACE_CASE_RUNNING);
        run = job->error == 0;
    }
    if (!run && job->error == 0)
        job->error = ECANCELED;
    if (strcmp(job->result.id, "kimports.cpu_fork_kthread_handler") == 0)
        iface_check(&job->ctx, curthread == FIRST_THREAD_IN_PROC(curproc),
            "imported fork trampoline did not enter the owned child");
    if (run && job->child_fn != NULL)
        job->error = isolation_call(&job->ctx, job->child_fn);
    exit1(curthread, 0, 0);
}

static void
isolation_worker(void *arg __unused)
{
    struct isolation_job *job;
    struct fork_req request;
    struct proc *child;
    pid_t pid;
    int error, status;
    bool publish;

    /* kproc_create defaults to auto-reaping children. Our owned supervisor
     * must retain zombies until its bounded test job harvests them. */
    mtx_lock(&curproc->p_sigacts->ps_mtx);
    curproc->p_sigacts->ps_flag &= ~PS_NOCLDWAIT;
    mtx_unlock(&curproc->p_sigacts->ps_mtx);

    mtx_lock(&isolation_lock);
    for (;;) {
        /* An old supervisor must finish only its own job, never take the
         * successor's next job after a timeout handoff.
         */
        if (curproc != isolation_supervisor)
            break;
        while (isolation_job == NULL && !isolation_stopping &&
            curproc == isolation_supervisor)
            msleep(&isolation_job, &isolation_lock, PWAIT, "ifidle", 0);
        if (isolation_stopping || curproc != isolation_supervisor)
            break;
        job = isolation_job;
        mtx_unlock(&isolation_lock);
        job->ctx.td = curthread;
        if (job->owned) {
            job->error = isolation_call(&job->ctx, job->prepare);
            goto retired;
        }

        child = NULL;
        bzero(&request, sizeof(request));
        request.fr_flags = RFPROC | RFCFDG | RFSTOPPED;
        request.fr_procp = &child;
        if (strcmp(job->result.id, "kimports.fork1") == 0) {
            error = job->ctx.imports->fork1(curthread, &request);
            iface_check(&job->ctx, error == 0 && child != NULL &&
                child->p_pptr == curproc,
                "fork1 did not create the supervisor's stopped child");
        } else {
            error = fork1(curthread, &request);
        }
        if (error == 0) {
            pid = child->p_pid;
            job->ctx.td = FIRST_THREAD_IN_PROC(child);
            mtx_lock(&isolation_lock);
            error = job->cancelled ? ETIMEDOUT : 0;
            mtx_unlock(&isolation_lock);
            if (error == 0 && job->prepare != NULL)
                error = isolation_call(&job->ctx, job->prepare);
            job->error = error;
            /* Preparation may overwrite the CPU resume context. Never run
             * its copied user/fork continuation, even after prepare failure.
             */
            if (strcmp(job->result.id,
                "kimports.cpu_fork_kthread_handler") == 0 ||
                strcmp(job->result.id,
                "loader.cpu_fork_kthread_handler") == 0)
                job->ctx.imports->cpu_fork_kthread_handler(
                    FIRST_THREAD_IN_PROC(child), isolation_child, job);
            else
                cpu_fork_kthread_handler(FIRST_THREAD_IN_PROC(child),
                    isolation_child, job);
            if (error == 0 && job->retire == NULL)
                error = iface_case_checkpoint(&job->ctx, IFACE_CASE_FIXTURE);
            job->error = error;
            mtx_lock(&isolation_lock);
            job->child = child;
            isolation_start(child);
            if (job->cancelled)
                isolation_kill(child);
            mtx_unlock(&isolation_lock);

            /* Native wait sleeps interruptibly on child-exit notifications;
             * no WNOHANG polling. The watchdog requests kill, but ownership
             * is retained until wait actually harvests the child.
             */
            if (strcmp(job->result.id, "kimports.kern_wait6") == 0) {
                do {
                    error = job->ctx.imports->kern_wait6(curthread, P_PID,
                        pid, &status, WEXITED, NULL, NULL);
                } while (error == EINTR || error == ERESTART);
                iface_check(&job->ctx, error == 0 &&
                    curthread->td_retval[0] == pid,
                    "kern_wait6 did not reap the owned child");
                if (error != 0)
                    job->error = error;
            } else {
                error = EAGAIN;
            }
            if (error != 0) {
                do {
                    error = kern_wait(curthread, pid, &status, 0, NULL);
                } while (error == EINTR || error == ERESTART);
            }
            if (error != 0) {
                job->error = error;
                iface_check(&job->ctx, false,
                    "native wait failed; ownership retained until actual reap");
                /* Unexpected wait errors do not release a child/module
                 * lease. Keep exact ownership visible rather than freeing
                 * ctx storage which native callbacks may still reference.
                 */
                while (error != 0) {
                    mtx_lock(&isolation_lock);
                    isolation_kill(job->child);
                    (void)msleep(job, &isolation_lock, PWAIT | PCATCH,
                        "ifreap", MAX(1, hz / 10));
                    mtx_unlock(&isolation_lock);
                    error = kern_wait(curthread, pid, &status, 0, NULL);
                }
            }
            if (WIFSIGNALED(status) && job->error == 0)
                job->error = EINTR;
            if (error == 0 && job->retire != NULL) {
                job->ctx.td = curthread;
                error = isolation_call(&job->ctx, job->retire);
                if (job->error == 0)
                    job->error = error;
            }
        } else {
            job->error = error;
        }
retired:
        callout_drain(&job->timer);
        mtx_lock(&isolation_lock);
        job->completed = true;
        publish = job->references == 1;
        /* Native cleanup and timer drain are complete. Release admission
         * before the last control hold: DRAINED must never expose a stale
         * busy reservation. The worker still owns job and its control hold.
         */
        if (isolation_job == job)
            isolation_job = NULL;
        mtx_unlock(&isolation_lock);
        if (publish) {
            job->result.observed_errno = job->cancel_error != 0 ?
                job->cancel_error : job->error;
            job->result.elapsed_ns = isolation_now() - job->started_ns;
            if (job->result.failed_checks == 0)
                iface_check(&job->ctx, false,
                    "Submitting ioctl cancelled; native retirement completed asynchronously");
            job->result.status = IFACE_FAIL;
            iface_control_publish(&job->ctx);
        }
        /* Never hold isolation_lock across control publication/release. */
        iface_control_drop(&job->ctx);
        mtx_lock(&isolation_lock);
        job->done = true;
        /* Successful submitting callers wake only after control release.
         * The supervisor's own unload drain still covers its final tail.
         */
        wakeup(job);
        if (job->orphaned)
            job->orphan->job = NULL;
        isolation_job_release(job);
    }
    mtx_unlock(&isolation_lock);
    kproc_exit(0);
}

int
iface_isolation_init(void)
{
    int error;

    if (isolation_initialized)
        return (EALREADY);
    mtx_init(&isolation_lock, "iface isolation", NULL, MTX_DEF);
    LIST_INIT(&isolation_vectors);
    LIST_INIT(&isolation_orphans);
    isolation_job = NULL;
    isolation_supervisor = NULL;
    isolation_stopping = false;
    isolation_exit_tag = EVENTHANDLER_REGISTER(process_exit,
        isolation_process_exit, NULL, EVENTHANDLER_PRI_FIRST);
    if (isolation_exit_tag == NULL) {
        mtx_destroy(&isolation_lock);
        return (ENOMEM);
    }
    isolation_dtor_tag = EVENTHANDLER_REGISTER(process_dtor,
        isolation_process_dtor, NULL, EVENTHANDLER_PRI_LAST);
    if (isolation_dtor_tag == NULL) {
        EVENTHANDLER_DEREGISTER(process_exit, isolation_exit_tag);
        mtx_destroy(&isolation_lock);
        return (ENOMEM);
    }
    error = kproc_create(isolation_worker, NULL, &isolation_supervisor,
        RFSTOPPED, 0, "iface_reaper");
    if (error != 0) {
        EVENTHANDLER_DEREGISTER(process_exit, isolation_exit_tag);
        EVENTHANDLER_DEREGISTER(process_dtor, isolation_dtor_tag);
        mtx_destroy(&isolation_lock);
        return (error);
    }
    isolation_initialized = true;
    isolation_supervisor_pid = isolation_supervisor->p_pid;
    isolation_start(isolation_supervisor);
    return (0);
}

int
iface_isolation_fini(void)
{
    uint64_t deadline;
    int error, ticks;
    struct proc *found;
    pid_t pid;

    if (!isolation_initialized)
        return (0);
    deadline = isolation_now() + (uint64_t)IFACE_DEADLINE_MS * 1000000;
    mtx_lock(&isolation_lock);
    if (isolation_job != NULL || !LIST_EMPTY(&isolation_vectors) ||
        !LIST_EMPTY(&isolation_orphans)) {
        mtx_unlock(&isolation_lock);
        return (EBUSY);
    }
    pid = isolation_supervisor_pid;
    isolation_stopping = true;
    wakeup(&isolation_job);
    while (isolation_supervisor != NULL) {
        ticks = isolation_ticks(deadline);
        if (ticks == 0) {
            mtx_unlock(&isolation_lock);
            return (EBUSY);
        }
        error = msleep(&isolation_supervisor, &isolation_lock,
            PWAIT | PCATCH, "iffini", ticks);
        if (error != 0 && isolation_supervisor != NULL) {
            mtx_unlock(&isolation_lock);
            return (EBUSY);
        }
    }
    mtx_unlock(&isolation_lock);
    if (pid != -1) {
#if __FreeBSD_version >= 1400000
        found = pfind_any(pid);
#else
        found = pfind(pid);
        if (found == NULL)
            found = zpfind(pid);
#endif
        /* A reused PID is also conservatively busy. Never dereference the
         * retired proc pointer or advertise full UMA-tail reclamation.
         */
        if (found != NULL) {
            PROC_UNLOCK(found);
            return (EBUSY);
        }
    }
    /* Drain module callbacks; destructor entry is not its native tail. */
    EVENTHANDLER_DEREGISTER(process_exit, isolation_exit_tag);
    EVENTHANDLER_DEREGISTER(process_dtor, isolation_dtor_tag);
    isolation_initialized = false;
    mtx_destroy(&isolation_lock);
    return (0);
}

unsigned int
iface_isolation_active_count(void)
{
    struct isolation_vector *vector;
    unsigned int count;

    if (!isolation_initialized)
        return (0);
    mtx_lock(&isolation_lock);
    count = (isolation_supervisor != NULL) + (isolation_job != NULL);
    LIST_FOREACH(vector, &isolation_vectors, link)
        count++;
    {
        struct isolation_orphan *orphan;

        LIST_FOREACH(orphan, &isolation_orphans, link)
            count++;
    }
    mtx_unlock(&isolation_lock);
    return (count);
}

bool
iface_isolation_cancelled(struct iface_context *ctx)
{
    struct isolation_orphan *orphan;
    bool cancelled;

    if (iface_case_cancelled(ctx) || isolation_now() >= ctx->deadline_ns)
        return (true);
    mtx_lock(&isolation_lock);
    cancelled = isolation_job != NULL && &isolation_job->ctx == ctx &&
        isolation_job->cancelled;
    LIST_FOREACH(orphan, &isolation_orphans, link) {
        if (orphan->job != NULL && &orphan->job->ctx == ctx)
            cancelled = orphan->job->cancelled;
    }
    mtx_unlock(&isolation_lock);
    return (cancelled);
}

/* Transfer only admission to a fresh stopped supervisor. The old worker
 * retains its own job and all callback memory until real native retirement.
 * Its process_dtor owns the orphan record after the job is finally released.
 */
static int
isolation_replace(struct isolation_job *job)
{
    struct isolation_orphan *orphan;
    struct proc *successor;
    int error;

    orphan = malloc(sizeof(*orphan), M_IFACE_ISOLATION, M_WAITOK | M_ZERO);
    error = kproc_create(isolation_worker, NULL, &successor,
        RFSTOPPED, 0, "iface_reaper");
    if (error != 0) {
        free(orphan, M_IFACE_ISOLATION);
        return (error);
    }
    mtx_lock(&isolation_lock);
    KASSERT(isolation_supervisor != NULL,
        ("isolation timeout with no supervisor"));
    orphan->supervisor = isolation_supervisor;
    orphan->job = job->done ? NULL : job;
    job->orphan = orphan;
    job->orphaned = true;
    LIST_INSERT_HEAD(&isolation_orphans, orphan, link);
    isolation_supervisor = successor;
    isolation_supervisor_pid = successor->p_pid;
    wakeup(&isolation_job);
    isolation_start(successor);
    mtx_unlock(&isolation_lock);
    return (0);
}

static int
isolation_submit(struct iface_context *ctx,
    iface_isolation_child_fn prepare, iface_isolation_child_fn child,
    bool owned, iface_isolation_child_fn retire)
{
    struct isolation_job *job;
    uint64_t deadline;
    int error, ticks;

    if (!isolation_initialized)
        return (ENXIO);
    if (ctx->td != curthread || ctx->result == NULL ||
        (prepare == NULL && child == NULL))
        return (EINVAL);
    deadline = MIN(ctx->deadline_ns,
        isolation_now() + (uint64_t)IFACE_DEADLINE_MS * 1000000);
    ticks = isolation_ticks(deadline);
    if (ticks == 0)
        return (ETIMEDOUT);
    job = malloc(sizeof(*job), M_IFACE_ISOLATION, M_NOWAIT | M_ZERO);
    if (job == NULL)
        return (ENOMEM);
    job->ctx = *ctx;
    iface_control_hold(&job->ctx);
    job->result = *ctx->result;
    /* Never expose an ioctl caller's user address to an empty native child. */
    job->result.user_pointer = 0;
    job->result.user_length = 0;
    job->ctx.result = &job->result;
    job->ctx.deadline_ns = deadline;
    job->prepare = prepare;
    job->child_fn = child;
    job->owned = owned;
    job->retire = retire;
    job->references = 2;
    job->started_ns = isolation_now();
    callout_init_mtx(&job->timer, &isolation_lock, 0);
    mtx_lock(&isolation_lock);
    if (isolation_stopping || isolation_job != NULL) {
        mtx_unlock(&isolation_lock);
        iface_control_drop(&job->ctx);
        free(job, M_IFACE_ISOLATION);
        return (EBUSY);
    }
    isolation_job = job;
    callout_reset(&job->timer, ticks, isolation_job_timeout, job);
    wakeup(&isolation_job);
    error = 0;
    while (!job->done && !job->cancelled) {
        ticks = isolation_ticks(deadline);
        if (ticks == 0) {
            error = ETIMEDOUT;
            break;
        }
        error = msleep(job, &isolation_lock, PWAIT | PCATCH,
            "ifchild", ticks);
        if (error != 0)
            break;
    }
    if (job->done) {
        *ctx->result = job->result;
        error = job->cancelled ? job->cancel_error : job->error;
        isolation_job_release(job);
        mtx_unlock(&isolation_lock);
        return (error);
    }
    /* An interrupt in the short control-release interval still receives
     * every completed native check. Its ioctl end preserves that evidence;
     * an already-abandoned caller is handled by worker publication instead.
     */
    if (job->completed)
        *ctx->result = job->result;
    job->cancelled = true;
    job->cancel_error = error == 0 || error == EWOULDBLOCK ? ETIMEDOUT : error;
    isolation_kill(job->child);
    mtx_unlock(&isolation_lock);
    if (isolation_replace(job) != 0)
        iface_check(ctx, false,
            "timed-out native supervisor could not be replaced");
    mtx_lock(&isolation_lock);
    isolation_job_release(job);
    mtx_unlock(&isolation_lock);
    return (error == 0 || error == EWOULDBLOCK ? ETIMEDOUT : error);
}

int
iface_isolation_run_stopped(struct iface_context *ctx,
    iface_isolation_child_fn prepare, iface_isolation_child_fn child)
{
    return (isolation_submit(ctx, prepare, child, false, NULL));
}

int
iface_isolation_run_owned(struct iface_context *ctx,
    iface_isolation_child_fn operation)
{
    return (isolation_submit(ctx, operation, NULL, true, NULL));
}

int
iface_isolation_run_retired(struct iface_context *ctx,
    iface_isolation_child_fn child, iface_isolation_child_fn retire)
{
    return (isolation_submit(ctx, NULL, child, false, retire));
}

int
iface_isolation_run_child(struct iface_context *ctx,
    iface_isolation_child_fn child)
{
    return (iface_isolation_run_stopped(ctx, NULL, child));
}

static int
isolation_unavailable(struct thread *td __unused, void *args __unused)
{
    return (EOPNOTSUPP);
}

static void
isolation_deny(struct sysent *entry)
{
    bzero(entry, sizeof(*entry));
    entry->sy_call = isolation_unavailable;
    entry->sy_thrcnt = SY_THR_STATIC;
    entry->sy_flags = SYF_CAPENABLED;
}

int
iface_isolation_attach_vector(struct thread *td,
    iface_isolation_vector_fn configure, void *arg,
    void (*release_cookie)(void *))
{
    static const unsigned int blocked[] = {
        SYS_fork, SYS_vfork, SYS_rfork, SYS_pdfork, SYS_execve, SYS_fexecve
    };
    struct isolation_vector *vector, *other;
    struct proc *p;
    struct sysentvec *native;
    unsigned int i;
    int error;

    if (!isolation_initialized)
        return (ENXIO);
    if (td != curthread || configure == NULL)
        return (EINVAL);
    p = td->td_proc;
    PROC_LOCK(p);
    native = p->p_sysent;
    error = p->p_numthreads != 1 ||
        (p->p_flag & (P_WEXIT | P_SYSTEM | P_TRACED)) != 0 ||
        native == NULL || SV_PROC_ABI(p) != SV_ABI_FREEBSD ? EBUSY : 0;
    PROC_UNLOCK(p);
    if (error != 0)
        return (error);
    if (native->sv_size <= 0 ||
        (size_t)native->sv_size > SIZE_MAX / sizeof(struct sysent))
        return (EINVAL);
    vector = malloc(sizeof(*vector), M_IFACE_ISOLATION, M_NOWAIT | M_ZERO);
    if (vector == NULL)
        return (ENOMEM);
    vector->table = malloc((size_t)native->sv_size * sizeof(struct sysent),
        M_IFACE_ISOLATION, M_NOWAIT | M_ZERO);
    if (vector->table == NULL) {
        free(vector, M_IFACE_ISOLATION);
        return (ENOMEM);
    }
    vector->native = native;
    vector->clone = *native;
    vector->clone.sv_table = vector->table;
    for (i = 0; i < (unsigned int)native->sv_size; i++) {
        /* Loadable entries can disappear independently of this lease. */
        if ((atomic_load_acq_int(&native->sv_table[i].sy_thrcnt) &
            SY_THR_STATIC) != 0) {
            vector->table[i] = native->sv_table[i];
            vector->table[i].sy_entry = 0;
            vector->table[i].sy_return = 0;
        } else {
            isolation_deny(&vector->table[i]);
        }
    }
    error = configure(&vector->clone, native, arg);
    if (error != 0)
        goto fail;
    if (vector->clone.sv_table != vector->table ||
        vector->clone.sv_size != native->sv_size) {
        error = EINVAL;
        goto fail;
    }
    for (i = 0; i < nitems(blocked); i++) {
        if (blocked[i] < (unsigned int)native->sv_size)
            isolation_deny(&vector->table[blocked[i]]);
    }
    callout_init_mtx(&vector->timer, &isolation_lock, 0);
    mtx_lock(&isolation_lock);
    error = isolation_stopping ? EBUSY : 0;
    LIST_FOREACH(other, &isolation_vectors, link) {
        if (other->process == p)
            error = EBUSY;
    }
    PROC_LOCK(p);
    if (p->p_numthreads != 1 || p->p_sysent != native ||
        (p->p_flag & (P_WEXIT | P_TRACED)) != 0)
        error = EBUSY;
    if (error == 0) {
        vector->process = p;
        vector->cookie = arg;
        vector->release_cookie = release_cookie;
        vector->clone.sv_name = isolation_vector_name;
        LIST_INSERT_HEAD(&isolation_vectors, vector, link);
        p->p_sysent = &vector->clone;
        callout_reset(&vector->timer,
            MAX(1, (int)(((uint64_t)IFACE_DEADLINE_MS * hz + 999) / 1000)),
            isolation_vector_timeout, vector);
    }
    PROC_UNLOCK(p);
    mtx_unlock(&isolation_lock);
    if (error == 0)
        return (0);
fail:
    free(vector->table, M_IFACE_ISOLATION);
    free(vector, M_IFACE_ISOLATION);
    return (error);
}

void *
iface_isolation_vector_cookie(struct thread *td)
{
    struct sysentvec *sv;
    struct isolation_vector *vector;

    /* No mutex: sendsig can enter with PROC_LOCK held. Current-process
     * callbacks are protected by the exit1 sibling-drain barrier, and normal
     * detach is permitted only when the invoking thread is the sole thread.
     */
    if (td != curthread)
        return (NULL);
    sv = td->td_proc->p_sysent;
    if (sv == NULL || sv->sv_name != isolation_vector_name)
        return (NULL);
    vector = __containerof(sv, struct isolation_vector, clone);
    return (vector->cookie);
}

int
iface_isolation_detach_vector(struct thread *td)
{
    struct isolation_vector *vector;
    struct proc *p;
    int error;

    if (!isolation_initialized)
        return (ENXIO);
    if (td != curthread)
        return (EINVAL);
    p = td->td_proc;
    mtx_lock(&isolation_lock);
    LIST_FOREACH(vector, &isolation_vectors, link) {
        if (vector->process == p)
            break;
    }
    if (vector == NULL) {
        mtx_unlock(&isolation_lock);
        return (ENOENT);
    }
    PROC_LOCK(p);
    error = 0;
    if (p->p_numthreads != 1 || (p->p_flag & P_WEXIT) != 0)
        error = EBUSY;
    else if (!vector->detached && p->p_sysent != &vector->clone)
        error = EINVAL;
    else {
        p->p_sysent = vector->native;
        vector->detached = true;
    }
    PROC_UNLOCK(p);
    mtx_unlock(&isolation_lock);
    return (error);
}
