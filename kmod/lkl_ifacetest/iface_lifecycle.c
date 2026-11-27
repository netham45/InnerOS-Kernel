/* Real native-table lifecycle fixtures; no fake threads, global pressure,
 * priority changes, diagnostic prints or reset-based cleanup.
 *
 * Publication: core/proc/proc_thread.c; native kern_thr.c:thread_create and
 * kern_kthread.c:kthread_add. Terminal prerequisites: native kthread_exit.
 * Retirement: kern_exit.c:proc_reap -> thread_wait/vm_waitproc -> proc_dtor;
 * kern_thread.c:thread_reap_barrier (14), thread_reap (11). A destructor
 * observation is explicitly distinct from completion of its native tail.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/kthread.h>
#include <sys/sched.h>
#include <sys/malloc.h>
#include <sys/eventhandler.h>
#include <sys/signalvar.h>
#include <sys/sysent.h>
#include <sys/syscallsubr.h>
#include <sys/smp.h>
#include <sys/racct.h>
#include <sys/unistd.h>
#if __FreeBSD_version >= 1400000
#include <sys/umtxvar.h>
#else
#include <sys/umtx.h>
#endif
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/pcb.h>
#include "iface_internal.h"
#include "iface_control.h"
#include "iface_isolation.h"
#include "iface_native_fault.h"
#include "iface_lifecycle.h"

static MALLOC_DEFINE(M_IFACE_LIFECYCLE, "iface lifecycle", "owned native lifecycle fixtures");

enum lifecycle_owner {
    LC_EMPTY, LC_DETACHED, LC_COW, LC_LINKED, LC_STARTED, LC_RETIRED
};

struct lifecycle_job;
struct lifecycle_thread {
    struct lifecycle_job *job;
    struct thread *identity;
    lwpid_t tid;
    enum lifecycle_owner owner;
    bool entered;
    bool terminal;
    bool suspend_path;
    bool wrong_identity;
    bool dtor;
    bool leader;
    bool accounted;
};

struct lifecycle_job {
    struct iface_context *ctx; /* isolation heap context, never ioctl stack */
    struct mtx lock;
    struct lifecycle_thread threads[2];
    struct proc *identity;
    struct proc *signal_target; /* cleared at process_exit, before proc reuse */
    unsigned int alloc_real;
    unsigned int alloc_injected;
    struct thread *leader_identity;
    lwpid_t leader_tid;
    pid_t pid;
    bool process_exit;
    bool process_dtor;
    bool leader_dtor;
    bool release;
    bool single;
    eventhandler_tag exit_tag;
    eventhandler_tag proc_tag;
    eventhandler_tag thread_tag;
};

/* Isolation serializes jobs. This pointer is also the explicit module lease
 * while the submitting ioctl has gone away. No borrowed native pointer is
 * used to decide liveness; exact native dtor observations retire identities.
 */
static struct mtx lifecycle_lock;
MTX_SYSINIT(iface_lifecycle_lock, &lifecycle_lock, "iface lifecycle", MTX_DEF);
static struct lifecycle_job *lifecycle_pending;
static bool lifecycle_initialized;
static bool lifecycle_stopping;

static const char *
lifecycle_name(const char *id)
{
    if (strncmp(id, "kimports.", 9) == 0)
        return (id + 9);
    if (strncmp(id, "loader.", 7) == 0)
        return (id + 7);
    return (NULL);
}

static bool
lifecycle_is(struct iface_context *ctx, const char *name)
{
    const char *actual = lifecycle_name(ctx->result->id);
    return (actual != NULL && strcmp(actual, name) == 0);
}

static uint64_t
lifecycle_now(void)
{
    struct timespec ts;
    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

/* Every observational sleep is bounded and PCATCH. After a test deadline,
 * retirement still owns its resources; short sleeps do not turn a timeout
 * into permission to free an executing callback or uninterruptible KPI.
 */
static int
lifecycle_ticks(struct iface_context *ctx)
{
    uint64_t now, ticks;
    now = lifecycle_now();
    if (now >= ctx->deadline_ns)
        return (MAX(1, hz / 10));
    ticks = ((ctx->deadline_ns - now) * hz + 999999999ULL) / 1000000000ULL;
    return ((int)MIN(MAX(ticks, 1), (uint64_t)MAX(1, hz / 10)));
}

static void
lifecycle_process_exit(void *arg, struct proc *p)
{
    struct lifecycle_job *job = arg;
    mtx_lock(&job->lock);
    if (job->identity == p) {
        job->process_exit = true;
        job->signal_target = NULL;
        wakeup(job);
    }
    mtx_unlock(&job->lock);
}

static void
lifecycle_process_dtor(void *arg, struct proc *p)
{
    struct lifecycle_job *job = arg;
    mtx_lock(&job->lock);
    if (job->identity == p && job->pid == p->p_pid) {
        job->process_dtor = true;
        job->signal_target = NULL;
        wakeup(job);
    }
    mtx_unlock(&job->lock);
}

static void
lifecycle_thread_dtor(void *arg, struct thread *td)
{
    struct lifecycle_job *job = arg;
    unsigned int i;
    mtx_lock(&job->lock);
    if (td == job->leader_identity && td->td_tid == job->leader_tid)
        job->leader_dtor = true;
    for (i = 0; i < nitems(job->threads); i++) {
        if (job->threads[i].identity == td && job->threads[i].tid == td->td_tid)
            job->threads[i].dtor = true;
    }
    wakeup(job);
    mtx_unlock(&job->lock);
}

static void
lifecycle_drain_events(struct lifecycle_job *job)
{
    if (job->exit_tag != NULL)
        EVENTHANDLER_DEREGISTER(process_exit, job->exit_tag);
    if (job->proc_tag != NULL)
        EVENTHANDLER_DEREGISTER(process_dtor, job->proc_tag);
    if (job->thread_tag != NULL)
        EVENTHANDLER_DEREGISTER(thread_dtor, job->thread_tag);
}

static struct lifecycle_job *
lifecycle_acquire(struct iface_context *ctx)
{
    struct lifecycle_job *job;
    unsigned int i;
    job = malloc(sizeof(*job), M_IFACE_LIFECYCLE, M_NOWAIT | M_ZERO);
    if (job == NULL)
        return (NULL);
    job->ctx = ctx;
    job->pid = -1;
    mtx_init(&job->lock, "iface native owner", NULL, MTX_DEF);
    for (i = 0; i < nitems(job->threads); i++)
        job->threads[i].job = job;
    job->exit_tag = EVENTHANDLER_REGISTER(process_exit,
        lifecycle_process_exit, job, EVENTHANDLER_PRI_LAST);
    job->proc_tag = EVENTHANDLER_REGISTER(process_dtor,
        lifecycle_process_dtor, job, EVENTHANDLER_PRI_LAST);
    job->thread_tag = EVENTHANDLER_REGISTER(thread_dtor,
        lifecycle_thread_dtor, job, EVENTHANDLER_PRI_LAST);
    mtx_lock(&lifecycle_lock);
    if (job->exit_tag == NULL || job->proc_tag == NULL ||
        job->thread_tag == NULL || lifecycle_stopping ||
        !lifecycle_initialized || lifecycle_pending != NULL) {
        mtx_unlock(&lifecycle_lock);
        lifecycle_drain_events(job);
        mtx_destroy(&job->lock);
        free(job, M_IFACE_LIFECYCLE);
        return (NULL);
    }
    lifecycle_pending = job;
    mtx_unlock(&lifecycle_lock);
    return (job);
}

static void
lifecycle_release(struct lifecycle_job *job)
{
    /* No callback may still reference job after these native event drains. */
    lifecycle_drain_events(job);
    mtx_lock(&lifecycle_lock);
    lifecycle_pending = NULL;
    mtx_unlock(&lifecycle_lock);
    mtx_destroy(&job->lock);
    free(job, M_IFACE_LIFECYCLE);
}

static void
lifecycle_track_process(struct lifecycle_job *job, struct proc *p)
{
    /* Only called with a stopped newly created process, or by its sole
     * running leader before any siblings are created. No exit can race it.
     */
    job->identity = job->signal_target = p;
    job->pid = p->p_pid;
    job->leader_identity = FIRST_THREAD_IN_PROC(p);
    job->leader_tid = job->leader_identity->td_tid;
}

static void
lifecycle_track_thread(struct lifecycle_thread *slot, struct thread *td,
    enum lifecycle_owner owner)
{
    slot->identity = td;
    slot->tid = td->td_tid;
    slot->owner = owner;
}

static void
lifecycle_start(struct lifecycle_thread *slot, const struct lkl_kimports *imports,
    bool imported)
{
    struct thread *td = slot->identity;
    slot->owner = LC_STARTED;
    thread_lock(td);
    TD_SET_CAN_RUN(td);
#if __FreeBSD_version >= 1400000
    if (imported)
        imports->sched_add(td, SRQ_BORING | SRQ_HOLDTD);
    else
        sched_add(td, SRQ_BORING | SRQ_HOLDTD);
#else
    if (imported)
        imports->sched_add(td, SRQ_BORING);
    else
        sched_add(td, SRQ_BORING);
#endif
    thread_unlock(td);
}

/* Release gates before signalling: native kprocs do not return to userret,
 * and SIGKILL alone is not a way to unwind their kernel stacks. */
static void
lifecycle_stop(struct lifecycle_job *job, bool signal)
{
    mtx_lock(&job->lock);
    job->release = true;
    wakeup(job);
    if (signal && job->signal_target != NULL) {
        PROC_LOCK(job->signal_target);
        kern_psignal(job->signal_target, SIGKILL);
        PROC_UNLOCK(job->signal_target);
    }
    mtx_unlock(&job->lock);
}

static int
lifecycle_wait_entered(struct lifecycle_job *job)
{
    unsigned int i;
    bool ready;
    int error;
    for (;;) {
        if (iface_isolation_cancelled(job->ctx))
            return (ECANCELED);
        mtx_lock(&job->lock);
        ready = true;
        for (i = 0; i < nitems(job->threads); i++) {
            if (job->threads[i].owner == LC_STARTED && !job->threads[i].entered)
                ready = false;
        }
        if (ready) {
            mtx_unlock(&job->lock);
            return (0);
        }
        error = msleep(job, &job->lock, PWAIT | PCATCH, "ifenter",
            lifecycle_ticks(job->ctx));
        mtx_unlock(&job->lock);
        if (error != 0 && error != EWOULDBLOCK)
            return (error);
    }
}

static void
lifecycle_worker(void *arg)
{
    struct lifecycle_thread *slot = arg;
    struct lifecycle_job *job = slot->job;
    const struct lkl_kimports *imports = job->ctx->imports;
    struct proc *p = curproc;
    bool release;
    int error;

    mtx_lock(&job->lock);
    slot->wrong_identity = curthread != slot->identity || p != job->identity ||
        curthread->td_tid != slot->tid;
    slot->entered = true;
    wakeup(job);
    mtx_unlock(&job->lock);
    for (;;) {
        if (job->single) {
            PROC_LOCK(p);
            if ((p->p_flag & P_SINGLE_EXIT) != 0) {
                /* Same native suspension/exit entry used by userret/core
                 * endpoints. No job lock is carried into a terminal call.
                 */
                PROC_UNLOCK(p);
                mtx_lock(&job->lock);
                slot->suspend_path = true;
                slot->terminal = true;
                mtx_unlock(&job->lock);
                PROC_LOCK(p);
                thread_suspend_check(0);
            }
            PROC_UNLOCK(p);
        }
        error = 0;
        mtx_lock(&job->lock);
        release = job->release;
        if (!release) {
            error = msleep(job, &job->lock, PWAIT | PCATCH, "ifworker",
                lifecycle_ticks(job->ctx));
            /* Signals release a controlled worker into native cleanup.
             * Normal SINGLE_EXIT uses suspend_check, not this cancel path.
             */
            if (error != 0 && error != EWOULDBLOCK && !job->single)
                release = true;
        }
        mtx_unlock(&job->lock);
        if (!release && job->single && error != 0 && error != EWOULDBLOCK) {
            /* weed_inhib wakes SINGLE_EXIT sleepers with ERESTART. Re-enter
             * suspend_check instead of turning that wake into voluntary exit.
             * A different signal is cancellation and must not busy-loop.
             */
            PROC_LOCK(p);
            release = (p->p_flag & P_SINGLE_EXIT) == 0;
            PROC_UNLOCK(p);
        }
        if (release)
            break;
    }
    mtx_lock(&job->lock);
    slot->terminal = true;
    mtx_unlock(&job->lock);

    if (slot->leader) {
        /* The anchor outlives all siblings before the real terminal import.
         * No early wake flag is used to release the owning supervisor job.
         */
        PROC_LOCK(p);
        (void)thread_single(p, SINGLE_EXIT);
        PROC_UNLOCK(p);
        if (lifecycle_is(job->ctx, "kproc_exit"))
            imports->kproc_exit(0);
        else
            kproc_exit(0);
    } else if (lifecycle_is(job->ctx, "kthread_exit")) {
        imports->kthread_exit();
    } else if (lifecycle_is(job->ctx, "thread_exit")) {
        /* Exact kthread_exit preconditions, not a bare raw thread_exit on a
         * sole thread. Leader remains alive until native sibling retirement.
         */
        PROC_LOCK(p);
#if __FreeBSD_version >= 1400000
        if (p->p_sysent->sv_ontdexit != NULL)
            p->p_sysent->sv_ontdexit(curthread);
        tidhash_remove(curthread);
#else
        PROC_UNLOCK(p);
        tidhash_remove(curthread);
        PROC_LOCK(p);
#endif
        umtx_thread_exit(curthread);
        tdsigcleanup(curthread);
        PROC_SLOCK(p);
        imports->thread_exit();
    } else {
        if (job->single) {
            umtx_thread_exit(curthread);
            (void)kern_thr_exit(curthread);
        } else {
            kthread_exit();
        }
    }
    /* A terminal import returning is a real fixture failure. Use native
     * teardown, never return to the copied fork/user continuation.
     */
    mtx_lock(&job->lock);
    slot->wrong_identity = true;
    mtx_unlock(&job->lock);
    kthread_exit();
}

static void
lifecycle_prepare_detached_pcb(struct thread *td)
{
    /*
     * The native allocator installs a PCB on a reusable kernel stack, but
     * cpu_thread_alloc does not initialize its TSS/iomap pointer.  This
     * fixture frees the thread before a fork/copy initializes that PCB; it
     * never acquires an iomap, so cpu_thread_free must see no owned TSS.
     */
    if (td != NULL)
        td->td_pcb->pcb_tssp = NULL;
}

static void
lifecycle_free_detached(struct lifecycle_job *job)
{
    struct lifecycle_thread *slot;
    unsigned int i;
    for (i = nitems(job->threads); i != 0; i--) {
        slot = &job->threads[i - 1];
        if (slot->owner != LC_DETACHED && slot->owner != LC_COW)
            continue;
        if (slot->accounted) {
            /* A reaped process already surrendered its RACCT container.
             * Never dereference its retired native identity during rollback.
             */
            if (!job->process_dtor) {
                PROC_LOCK(slot->identity->td_proc);
                racct_sub(slot->identity->td_proc, RACCT_NTHR, 1);
                PROC_UNLOCK(slot->identity->td_proc);
            }
            slot->accounted = false;
        }
        if (slot->owner == LC_COW)
            thread_cow_free(slot->identity);
        if (lifecycle_is(job->ctx, "thread_free"))
            job->ctx->imports->thread_free(slot->identity);
        else
            thread_free(slot->identity);
        slot->owner = LC_RETIRED;
    }
}

static bool
lifecycle_dtors_seen(struct lifecycle_job *job)
{
    unsigned int i;
    if (job->identity != NULL && !job->process_dtor)
        return (false);
#if __FreeBSD_version >= 1101000
    /* Since 11.4 proc_dtor emits thread_dtor for its type-stable leader.
     * Stock 11.0 proc_dtor does not: its process_dtor follows thread_wait. */
    if (job->identity != NULL && !job->leader_dtor)
        return (false);
#endif
    for (i = 0; i < nitems(job->threads); i++) {
#if __FreeBSD_version < 1101000
        /* kproc_create's tracked thread IS the type-stable leader; 11.0
         * neither frees it nor invokes thread_dtor from proc_dtor. */
        if (job->identity != NULL &&
            job->threads[i].identity == job->leader_identity &&
            job->threads[i].tid == job->leader_tid)
            continue;
#endif
        if (job->threads[i].owner != LC_EMPTY && !job->threads[i].dtor)
            return (false);
    }
    return (true);
}

static int
lifecycle_retire(struct iface_context *ctx)
{
    struct lifecycle_job *job;
    struct proc *found;
    unsigned int i;
    bool seen, cancelled, absent;
    int error = 0;

    mtx_lock(&lifecycle_lock);
    job = lifecycle_pending;
    mtx_unlock(&lifecycle_lock);
    if (job == NULL)
        return (0); /* callback was not entered; no fixture was acquired */
    if (job->ctx != ctx)
        return (EBUSY);
    lifecycle_free_detached(job);

    /* For child fixtures this runs only after kern_wait returned. For
     * kprocs, init owns that real reap; process_dtor is its observed result.
     * No native identity is dereferenced after its destructor observation.
     */
    for (;;) {
        cancelled = iface_isolation_cancelled(ctx);
        if (cancelled) {
            error = ECANCELED;
            lifecycle_stop(job, true);
        }
        mtx_lock(&job->lock);
        seen = job->identity == NULL || job->process_dtor;
        if (!seen)
            (void)msleep(job, &job->lock, PWAIT | PCATCH, "ifpreap",
                lifecycle_ticks(ctx));
        mtx_unlock(&job->lock);
        if (seen)
            break;
    }
    if (job->identity != NULL) {
#if __FreeBSD_version >= 1400000
    /* kern_wait/init's thread_wait already synchronized with thread_exit.
     * This native API serializes the reaper task and forces CPU deadthreads.
     */
    thread_reap_barrier();
#else
    /* 11 exposes no serialized reaper barrier. Force CPU deadthreads onto
     * the native zombie list and invoke the real reaper; the event drain
     * below proves module safety, NOT that another reaper's UMA tail ended.
     */
    while (quiesce_all_cpus("ifquiesce", PWAIT | PCATCH) != 0)
        error = EINTR;
    thread_reap();
#endif
    }
    for (;;) {
#if __FreeBSD_version < 1101000
        /* No periodic zombie reaper on 11.0. A sibling's cpu_throw may
         * publish its zombie after the first thread_reap; retry outside
         * job->lock because thread_dtor takes that same lock. */
        thread_reap();
#endif
        mtx_lock(&job->lock);
        seen = lifecycle_dtors_seen(job);
        if (!seen)
            (void)msleep(job, &job->lock, PWAIT | PCATCH, "iftdtor",
                lifecycle_ticks(ctx));
        mtx_unlock(&job->lock);
        if (seen)
            break;
    }
    /* Drain before collecting/freeing observations. All module workers have
     * passed through native thread_exit/cpu_throw and matching native dtors.
     */
    lifecycle_drain_events(job);
    job->exit_tag = job->proc_tag = job->thread_tag = NULL;
    absent = true;
    if (job->identity != NULL) {
#if __FreeBSD_version >= 1400000
        found = pfind_any(job->pid);
#else
        found = pfind(job->pid);
        if (found == NULL)
            found = zpfind(job->pid);
#endif
        absent = found == NULL;
        if (found != NULL)
            PROC_UNLOCK(found);
#if __FreeBSD_version < 1101000
        /* proc_reap runs thread_wait before proc_dtor; the leader is
         * type-stable and FreeBSD 11.0 never calls thread_dtor for it. */
        iface_check(ctx, absent && job->process_exit && job->process_dtor,
            "owned process lacks exit/thread_wait/reap/PID-absence evidence");
#else
        iface_check(ctx, absent && job->process_exit && job->process_dtor &&
            job->leader_dtor, "owned process lacks exit/reap/dtor/PID-absence evidence");
#endif
    }
    for (i = 0; i < nitems(job->threads); i++) {
        if (job->threads[i].owner == LC_EMPTY)
            continue;
#if __FreeBSD_version < 1101000
        if (job->identity != NULL &&
            job->threads[i].identity == job->leader_identity &&
            job->threads[i].tid == job->leader_tid)
            iface_check(ctx, job->process_dtor,
                "owned leader lacks process_dtor after native thread_wait");
        else
#endif
            iface_check(ctx, job->threads[i].dtor,
                "owned native thread destructor was not observed");
        if (job->threads[i].owner == LC_STARTED) {
            iface_check(ctx, job->threads[i].entered && job->threads[i].terminal &&
                !job->threads[i].wrong_identity,
                "native worker identity/entry/terminal evidence mismatch");
            if (job->single && !iface_isolation_cancelled(ctx))
                iface_check(ctx, job->threads[i].suspend_path,
                    "SINGLE_EXIT sibling did not enter native suspension exit");
        }
        job->threads[i].owner = LC_RETIRED;
    }
    if (ctx->result->detail[0] == '\0' && job->identity == NULL) {
        snprintf(ctx->result->detail, sizeof(ctx->result->detail),
            "native detached tid=%d; real alloc=%u; boundary injected=%u; dtors/event drain complete",
            job->threads[0].tid, job->alloc_real, job->alloc_injected);
    } else if (ctx->result->detail[0] == '\0') {
        snprintf(ctx->result->detail, sizeof(ctx->result->detail),
#if __FreeBSD_version < 1101000
            "native pid=%d tids=%d,%d; process_dtor after thread_wait, non-leader dtors drained; PID absent=%u; %s",
#else
            "native pid=%d tids=%d,%d; exact dtors drained; PID absent=%u; %s",
#endif
            job->pid, job->threads[0].tid, job->threads[1].tid, absent,
#if __FreeBSD_version >= 1400000
            "thread_reap_barrier complete");
#else
            "11 quiesce/reap; module-safe, UMA tail not asserted");
#endif
    }
    lifecycle_release(job);
    return (error);
}

static int
lifecycle_copy_prepare(struct iface_context *ctx)
{
    struct thread *td = ctx->td;
    struct pcb *pcb = td->td_pcb;
    vm_offset_t low = td->td_kstack;
    vm_offset_t high = low + td->td_kstack_pages * PAGE_SIZE;

    ctx->imports->cpu_copy_thread(td, curthread);
    iface_check(ctx, td != curthread && td->td_pcb == pcb && pcb != NULL &&
        (vm_offset_t)td->td_frame >= low &&
        (vm_offset_t)(td->td_frame + 1) <= high &&
        pcb->pcb_rsp >= low && pcb->pcb_rsp < high,
        "cpu_copy_thread did not retain real owned PCB/frame/kernel-stack state");
    return (0); /* isolation unconditionally replaces the copied continuation */
}

static int
lifecycle_copy_child(struct iface_context *ctx)
{
    iface_check(ctx, ctx->td == curthread && curthread == FIRST_THREAD_IN_PROC(curproc),
        "copied child did not enter the reinstalled kernel trampoline");
    return (0);
}

static int
lifecycle_detached(struct iface_context *ctx)
{
    struct lifecycle_job *job;
    struct iface_native_plan plan;
    struct iface_native_report report;
    struct thread *td;
    void *newtd;
    enum iface_native_site site;
    bool kern;
    int error, injected_error;

    error = iface_case_checkpoint(ctx, IFACE_CASE_SETUP);
    if (error != 0)
        return (error);
    job = lifecycle_acquire(ctx);
    if (job == NULL)
        return (ENOMEM);
    kern = lifecycle_is(ctx, "kern_thr_alloc");
    site = kern ? IFACE_NSITE_KERN_THR_ALLOC : IFACE_NSITE_THREAD_ALLOC;
    bzero(&plan, sizeof(plan));
    error = iface_native_arm(ctx, NULL, &plan);
    if (error != 0)
        goto done;
    td = NULL;
    if (kern) {
        newtd = NULL;
        error = ctx->imports->kern_thr_alloc(curproc, 0, &newtd);
        td = newtd;
    } else {
        td = ctx->imports->thread_alloc(0);
        error = td == NULL ? ENOMEM : 0;
    }
    lifecycle_prepare_detached_pcb(td);
    bzero(&report, sizeof(report));
    if (iface_native_finish(NULL, &report) != 0)
        error = EIO;
    job->alloc_real = report.started[site];
    if (error == 0 && td == NULL) {
        iface_check(ctx, false, "native allocator returned success without an owned thread");
        error = EIO;
    }
    iface_check(ctx, report.started[site] == 1 && report.completed[site] == 1 &&
        report.injected[site] == 0, "real native detached allocation was not observed");
    if (td != NULL) {
        lifecycle_track_thread(&job->threads[0], td, LC_DETACHED);
        iface_check(ctx, td->td_state == TDS_INACTIVE && td->td_kstack != 0 &&
            td->td_kstack_pages > 0 && td->td_pcb != NULL,
            "detached allocator did not return an inactive real native kernel stack");
    }
    if (error != 0)
        goto done;
    error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error != 0 || iface_isolation_cancelled(ctx)) {
        if (error == 0)
            error = ECANCELED;
        goto done;
    }
    error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0)
        goto done;

    /* Separate, precise failure BEFORE delegation; never a claim about
     * interrupting an allocator that already entered native M_WAITOK.
     */
    plan.fail_ordinal[site] = 1;
    plan.fail_errno[site] = ENOMEM;
    error = iface_native_arm(ctx, NULL, &plan);
    if (error != 0)
        goto done;
    td = NULL;
    if (kern) {
        newtd = NULL;
        injected_error = ctx->imports->kern_thr_alloc(curproc, 0, &newtd);
        td = newtd;
    } else {
        td = ctx->imports->thread_alloc(0);
        injected_error = td == NULL ? ENOMEM : 0;
    }
    lifecycle_prepare_detached_pcb(td);
    bzero(&report, sizeof(report));
    if (iface_native_finish(NULL, &report) != 0)
        error = EIO;
    job->alloc_injected = report.injected[site];
    if (td != NULL)
        lifecycle_track_thread(&job->threads[1], td, LC_DETACHED);
    iface_check(ctx, injected_error == ENOMEM && td == NULL &&
        report.enters[site] == 1 && report.started[site] == 0 &&
        report.injected[site] == 1 && report.cancelled[site] == 0,
        "allocation boundary failure did not return observed injected ENOMEM");
done:
    /* Release the real detached allocation even after a cancelled gate. */
    lifecycle_free_detached(job);
    injected_error = lifecycle_retire(ctx);
    if (error == 0)
        error = injected_error;
    return (error);
}

static int
lifecycle_thread_child(struct iface_context *ctx)
{
    struct lifecycle_job *job;
    struct lifecycle_thread *slot;
    struct thread *td, *iter, *leader = curthread;
    struct proc *p = curproc;
    void *newtd;
    unsigned int i, count;
    int error, before, single_error;
    bool linked;

    error = iface_case_checkpoint(ctx, IFACE_CASE_SETUP);
    if (error != 0)
        return (error);
    job = lifecycle_acquire(ctx);
    if (job == NULL)
        return (ENOMEM);
    lifecycle_track_process(job, p);
    job->single = lifecycle_is(ctx, "thread_single");
    count = job->single ? 2 : 1;
    for (i = 0; i < count; i++) {
        newtd = NULL;
        error = ctx->imports->kern_thr_alloc(p, 0, &newtd);
        if (newtd != NULL)
            lifecycle_track_thread(&job->threads[i], newtd, LC_DETACHED);
        if (error == 0 && newtd == NULL) {
            iface_check(ctx, false, "kern_thr_alloc returned success without a native thread");
            error = EIO;
        }
        if (error != 0)
            goto rollback;
        td = newtd;
        slot = &job->threads[i];
        bzero(&td->td_startzero, __rangeof(struct thread, td_startzero, td_endzero));
        bcopy(&leader->td_startcopy, &td->td_startcopy,
            __rangeof(struct thread, td_startcopy, td_endcopy));
#if __FreeBSD_version >= 1101000 && __FreeBSD_version < 1400000
        td->td_sleeptimo = 0;
        td->td_vslock_sz = 0;
        bzero(&td->td_si, sizeof(td->td_si));
        td->td_sa = leader->td_sa;
#endif
        td->td_proc = p;
        td->td_rb_list = td->td_rbp_list = td->td_rb_inact = 0;
        ctx->imports->thread_cow_get(td, leader);
        slot->owner = LC_COW;
        cpu_copy_thread(td, leader);
        cpu_fork_kthread_handler(td, lifecycle_worker, slot);
    }
    if (job->single) {
        /* Native suspend_check terminates through kern_thr_exit, which
         * consumes the same RACCT_NTHR charge as native thread_create.
         */
        PROC_LOCK(p);
        error = racct_add(p, RACCT_NTHR, count);
        PROC_UNLOCK(p);
        if (error != 0)
            goto rollback;
        for (i = 0; i < count; i++)
            job->threads[i].accounted = true;
    }
    error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error != 0 || iface_isolation_cancelled(ctx)) {
        if (error == 0)
            error = ECANCELED;
        goto rollback;
    }

    for (i = 0; i < count; i++) {
        slot = &job->threads[i];
        td = slot->identity;
        PROC_LOCK(p);
        before = p->p_numthreads;
        p->p_flag |= P_HADTHREADS;
        if (lifecycle_is(ctx, "thread_link"))
            ctx->imports->thread_link(td, p);
        else
            thread_link(td, p);
        slot->owner = LC_LINKED;
        linked = false;
        FOREACH_THREAD_IN_PROC(p, iter) {
            if (iter == td)
                linked = true;
        }
        iface_check(ctx, linked && p->p_numthreads == before + 1 &&
            td->td_proc == p && td->td_state == TDS_INACTIVE,
            "thread_link did not publish exactly one still-stopped owned thread");
        bcopy(p->p_comm, td->td_name, sizeof(td->td_name));
        thread_lock(leader);
        if (lifecycle_is(ctx, "sched_fork_thread"))
            ctx->imports->sched_fork_thread(leader, td);
        else
            sched_fork_thread(leader, td);
        thread_unlock(leader);
        PROC_UNLOCK(p);
        tidhash_add(td);
        lifecycle_start(slot, ctx->imports, lifecycle_is(ctx, "sched_add"));
    }
    error = lifecycle_wait_entered(job);
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0 || iface_isolation_cancelled(ctx)) {
        if (error == 0)
            error = ECANCELED;
        lifecycle_stop(job, true);
    } else if (!job->single) {
        lifecycle_stop(job, false);
    }
    /* Keep the leader alive until the actual native single-thread operation
     * has removed siblings and p_exitthreads has drained. SINGLE_EXIT's
     * controlled siblings explicitly execute native thread_suspend_check.
     */
    PROC_LOCK(p);
    if (job->single)
        single_error = ctx->imports->thread_single(p, SINGLE_EXIT);
    else
        single_error = thread_single(p, SINGLE_EXIT);
    iface_check(ctx, single_error == 0 && p->p_numthreads == 1 &&
        p->p_exitthreads == 0, "native SINGLE_EXIT did not retire owned siblings");
    PROC_UNLOCK(p);
    return (error != 0 ? error : (single_error == 0 ? 0 : EBUSY));
rollback:
    /* In particular, surrender any RACCT/COW ownership while this process
     * still exists. The supervisor later drains dtors after actual reap.
     */
    lifecycle_free_detached(job);
    return (error);
}

static int
lifecycle_kproc(struct iface_context *ctx)
{
    struct lifecycle_job *job;
    struct proc *p = NULL;
    struct thread *td;
    void *nativep = NULL, *nativetd = NULL;
    bool add;
    unsigned int i, count;
    int error, retire_error;

    error = iface_case_checkpoint(ctx, IFACE_CASE_SETUP);
    if (error != 0)
        return (error);
    job = lifecycle_acquire(ctx);
    if (job == NULL)
        return (ENOMEM);
    job->threads[0].leader = true;
    add = lifecycle_is(ctx, "kproc_kthread_add");
    if (add) {
        error = ctx->imports->kproc_kthread_add(lifecycle_worker,
            &job->threads[0], &nativep, &nativetd, RFSTOPPED, 0,
            "iface_owned", "%s", "iface_anchor");
        p = nativep;
        td = nativetd;
    } else {
        error = ctx->imports->kproc_create(lifecycle_worker,
            &job->threads[0], &nativep, RFSTOPPED, 0, "%s", "iface_owned");
        p = nativep;
        td = p == NULL ? NULL : FIRST_THREAD_IN_PROC(p);
    }
    if (error == 0 && (p == NULL || td == NULL)) {
        iface_check(ctx, false, "native kproc creation returned no process/thread identity");
        error = EIO;
    }
    /* Even a broken tdptr publication must not abandon an acquired kproc. */
    if (p != NULL && td == NULL)
        td = FIRST_THREAD_IN_PROC(p);
    count = 0;
    if (p != NULL && td != NULL) {
        lifecycle_track_process(job, p);
        lifecycle_track_thread(&job->threads[0], td, LC_LINKED);
        count = 1;
        PROC_LOCK(p);
        iface_check(ctx, (p->p_flag & (P_SYSTEM | P_KPROC)) == (P_SYSTEM | P_KPROC) &&
            p->p_pptr == &proc0 && p->p_numthreads == 1 && td->td_proc == p &&
            td->td_state == TDS_CAN_RUN &&
            (td->td_pflags & TDP_KTHREAD) != 0,
            "native kproc creation did not publish a stopped proc0-owned kernel process");
        PROC_UNLOCK(p);
    }
    if (error == 0 && add) {
        nativetd = NULL;
        error = ctx->imports->kproc_kthread_add(lifecycle_worker,
            &job->threads[1], &nativep, &nativetd, RFSTOPPED, 0,
            "iface_owned", "%s", "iface_worker");
        if (error == 0 && nativetd == NULL) {
            iface_check(ctx, false, "native kproc add returned no sibling identity");
            error = EIO;
        }
        if (nativetd != NULL) {
            lifecycle_track_thread(&job->threads[1], nativetd, LC_LINKED);
            count = 2;
            PROC_LOCK(p);
            iface_check(ctx, nativep == p && p->p_numthreads == 2 &&
                job->threads[1].identity->td_proc == p,
                "existing-kproc add did not publish a distinct owned native sibling");
            PROC_UNLOCK(p);
        }
    }
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    /* Any acquired stopped kproc/linked thread must be scheduled into its
     * guaranteed native terminal path, including failed preparation/cancel.
     */
    for (i = count; i != 0; i--)
        lifecycle_start(&job->threads[i - 1], ctx->imports, false);
    if (error == 0)
        error = lifecycle_wait_entered(job);
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    lifecycle_stop(job, error != 0 || iface_isolation_cancelled(ctx));
    retire_error = lifecycle_retire(ctx);
    if (error == 0)
        error = retire_error;
    return (error);
}

int
iface_lifecycle_init(void)
{
    int error = 0;
    mtx_lock(&lifecycle_lock);
    if (lifecycle_initialized)
        error = EALREADY;
    else {
        lifecycle_stopping = false;
        lifecycle_initialized = true;
    }
    mtx_unlock(&lifecycle_lock);
    return (error);
}

int
iface_lifecycle_fini(void)
{
    mtx_lock(&lifecycle_lock);
    if (lifecycle_pending != NULL) {
        mtx_unlock(&lifecycle_lock);
        return (EBUSY);
    }
    lifecycle_stopping = true;
    lifecycle_initialized = false;
    mtx_unlock(&lifecycle_lock);
    return (0);
}

unsigned int
iface_lifecycle_active_count(void)
{
    unsigned int count;
    mtx_lock(&lifecycle_lock);
    count = lifecycle_pending != NULL;
    mtx_unlock(&lifecycle_lock);
    return (count);
}

int
iface_run_lifecycle(const char *id, struct iface_context *ctx)
{
    static const char *const names[] = {
        "cpu_copy_thread", "kern_thr_alloc", "kproc_create", "kproc_exit",
        "kproc_kthread_add", "kthread_exit", "sched_add", "sched_fork_thread",
        "thread_alloc", "thread_exit", "thread_free", "thread_link", "thread_single"
    };
    const char *name = lifecycle_name(id);
    unsigned int i;
    bool ready;
    int error;

    if (name == NULL)
        return (ENOENT);
    for (i = 0; i < nitems(names); i++) {
        if (strcmp(name, names[i]) == 0)
            break;
    }
    if (i == nitems(names))
        return (ENOENT);
    mtx_lock(&lifecycle_lock);
    ready = lifecycle_initialized && !lifecycle_stopping;
    mtx_unlock(&lifecycle_lock);
    if (!ready)
        return (ENXIO);
    if (strcmp(name, "cpu_copy_thread") == 0) {
        error = iface_case_checkpoint(ctx, IFACE_CASE_SETUP);
        if (error == 0)
            error = iface_isolation_run_stopped(ctx, lifecycle_copy_prepare,
                lifecycle_copy_child);
    } else if (strcmp(name, "thread_alloc") == 0 ||
        strcmp(name, "thread_free") == 0 || strcmp(name, "kern_thr_alloc") == 0) {
        error = iface_isolation_run_owned(ctx, lifecycle_detached);
    } else if (strcmp(name, "kproc_create") == 0 || strcmp(name, "kproc_exit") == 0 ||
        strcmp(name, "kproc_kthread_add") == 0) {
        error = iface_isolation_run_owned(ctx, lifecycle_kproc);
    } else {
        error = iface_isolation_run_retired(ctx, lifecycle_thread_child,
            lifecycle_retire);
    }
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_FINISH);
    return (error);
}
