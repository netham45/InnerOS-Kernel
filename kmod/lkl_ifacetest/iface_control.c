/* Owned-case control, not a mechanism for unwinding native kernel stacks.
 * Cancellation only publishes a flag and wakes interruptible checkpoints.
 * An uninterruptible KPI retains its references and refuses module unload.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/eventhandler.h>
#include "iface_internal.h"
#include "iface_control.h"

static MALLOC_DEFINE(M_IFACE_CONTROL, "iface control", "owned interface case records");

struct iface_control_record {
    struct iface_control_request snapshot;
    struct proc *owner;
    struct proc *controller;
    struct proc *observer;
    unsigned int gate_waiters;
    bool published;
};

/* The lock outlives fini, so a status ioctl racing successful fini sees ENXIO
 * rather than a destroyed mutex. The cdev owner must drain ioctls before the
 * module itself is unloaded. No record pointer escapes except with a hold.
 */
static struct mtx control_lock;
MTX_SYSINIT(iface_control_lock, &control_lock, "iface control", MTX_DEF);
static struct iface_control_record *control_records;
static eventhandler_tag control_exit_tag;
static uint64_t control_next_token;
static bool control_stopping;

static uint64_t
control_now(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec);
}

static void
control_cancel(struct iface_control_record *record, unsigned int reason)
{
    mtx_assert(&control_lock, MA_OWNED);
    if (record->snapshot.references == 0)
        return;
    if ((record->snapshot.flags & IFACE_CONTROL_CANCELLED) == 0) {
        record->snapshot.flags |= IFACE_CONTROL_CANCELLED;
        record->snapshot.cancel_reason = reason;
    }
    wakeup(record);
}

static void
control_process_exit(void *unused __unused, struct proc *process)
{
    struct iface_control_record *record;
    unsigned int i;

    mtx_lock(&control_lock);
    if (control_records != NULL) {
        for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
            record = &control_records[i];
            if (record->owner == process) {
                control_cancel(record, IFACE_CANCEL_OWNER_EXIT);
                record->owner = NULL;
            }
            if (record->controller == process) {
                control_cancel(record, IFACE_CANCEL_CONTROLLER_EXIT);
                record->controller = NULL;
            }
            if (record->observer == process)
                record->observer = NULL;
        }
    }
    mtx_unlock(&control_lock);
}

int
iface_control_init(void)
{
    struct iface_control_record *records;

    records = malloc(sizeof(*records) * IFACE_CONTROL_RECORDS,
        M_IFACE_CONTROL, M_WAITOK | M_ZERO);
    mtx_lock(&control_lock);
    if (control_records != NULL) {
        mtx_unlock(&control_lock);
        free(records, M_IFACE_CONTROL);
        return (EALREADY);
    }
    control_records = records;
    control_stopping = false;
    /* Randomized load epoch plus monotonic sequence avoids immediate token
     * reuse after an unload/reload. Tokens are identities, not capabilities.
     */
    control_next_token = ((uint64_t)arc4random() << 32) | 1;
    mtx_unlock(&control_lock);
    control_exit_tag = EVENTHANDLER_REGISTER(process_exit,
        control_process_exit, NULL, EVENTHANDLER_PRI_FIRST);
    if (control_exit_tag == NULL) {
        mtx_lock(&control_lock);
        control_records = NULL;
        mtx_unlock(&control_lock);
        free(records, M_IFACE_CONTROL);
        return (ENOMEM);
    }
    return (0);
}

int
iface_control_quiesce(void)
{
    unsigned int i;

    mtx_lock(&control_lock);
    if (control_records != NULL) {
        for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
            if (control_records[i].snapshot.references != 0) {
                mtx_unlock(&control_lock);
                return (EBUSY);
            }
        }
        control_stopping = true;
    }
    mtx_unlock(&control_lock);
    return (0);
}

int
iface_control_fini(void)
{
    struct iface_control_record *records;
    unsigned int i;

    mtx_lock(&control_lock);
    if (control_records == NULL) {
        mtx_unlock(&control_lock);
        return (0);
    }
    for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
        if (control_records[i].snapshot.references != 0) {
            mtx_unlock(&control_lock);
            return (EBUSY);
        }
    }
    control_stopping = true;
    mtx_unlock(&control_lock);
    /* Deregistration waits for every in-progress exit callback. Do not hold
     * control_lock while draining: callbacks need that lock to finish.
     */
    EVENTHANDLER_DEREGISTER(process_exit, control_exit_tag);
    control_exit_tag = NULL;
    mtx_lock(&control_lock);
    records = control_records;
    control_records = NULL;
    mtx_unlock(&control_lock);
    free(records, M_IFACE_CONTROL);
    return (0);
}

static bool
control_exiting(struct proc *process)
{
    bool exiting;

    PROC_LOCK(process);
    exiting = (process->p_flag & P_WEXIT) != 0;
    PROC_UNLOCK(process);
    return (exiting);
}

int
iface_control_begin(struct iface_context *ctx)
{
    struct iface_control_record *record, *candidate;
    struct iface_result *result;
    struct proc *owner, *controller, *observer;
    uint64_t oldest, now;
    unsigned int i;
    int error;

    if (ctx->control != NULL || ctx->td != curthread || ctx->result == NULL)
        return (EINVAL);
    result = ctx->result;
    if (result->gate_stage > IFACE_CASE_FINISH || result->controller_pid < 0 ||
        strnlen(result->id, sizeof(result->id)) == sizeof(result->id))
        return (EINVAL);
    now = control_now();
    if (ctx->deadline_ns <= now ||
        ctx->deadline_ns - now > (uint64_t)IFACE_DEADLINE_MS * 1000000ULL)
        return (ETIMEDOUT);
    owner = curproc;
    /* p_pptr is protected by proctree_lock. Exit sets P_WEXIT before its
     * event; checking it under control_lock prevents missing an exit event
     * which raced publication. Stored pointers are compared, never dereferenced
     * after this lock scope; process_exit clears them before proc reclamation.
     */
    sx_slock(&proctree_lock);
    controller = owner;
    if (result->controller_pid != 0 && result->controller_pid != owner->p_pid) {
        controller = owner->p_pptr;
        if (controller == NULL || controller->p_pid != result->controller_pid) {
            sx_sunlock(&proctree_lock);
            return (EPERM);
        }
    }
    observer = controller->p_pptr;
    mtx_lock(&control_lock);
    error = 0;
    if (control_records == NULL || control_stopping)
        error = ENXIO;
    else if (control_exiting(controller) ||
        (observer != NULL && control_exiting(observer)))
        error = ESRCH;
    if (error != 0)
        goto out;
    if (result->token != 0) {
        record = NULL;
        for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
            if (control_records[i].snapshot.token == result->token) {
                record = &control_records[i];
                break;
            }
        }
        if (record == NULL) {
            error = ENOENT;
            goto out;
        }
        if (record->owner != owner || record->controller != controller ||
            strcmp(record->snapshot.result.id, result->id) != 0 ||
            record->snapshot.result.category != result->category) {
            error = EPERM;
            goto out;
        }
        if (record->snapshot.references == 0 ||
            (record->snapshot.flags & IFACE_CONTROL_ENDED) == 0 ||
            record->snapshot.result.phase != IFACE_PHASE_ARM ||
            result->phase != IFACE_PHASE_COLLECT ||
            result->gate_stage != record->snapshot.gate_stage) {
            error = EINVAL;
            goto out;
        }
        if ((record->snapshot.flags & IFACE_CONTROL_CANCELLED) != 0) {
            error = ECANCELED;
            goto out;
        }
        if (now >= record->snapshot.deadline_ns) {
            control_cancel(record, IFACE_CANCEL_DEADLINE);
            error = ETIMEDOUT;
            goto out;
        }
        record->snapshot.references++;
        record->snapshot.flags &= ~IFACE_CONTROL_ENDED;
        record->snapshot.ended_ns = 0;
        ctx->deadline_ns = MIN(ctx->deadline_ns, record->snapshot.deadline_ns);
    } else {
        candidate = NULL;
        oldest = UINT64_MAX;
        for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
            record = &control_records[i];
            if (record->snapshot.references == 0 &&
                (candidate == NULL || record->snapshot.token < oldest)) {
                candidate = record;
                oldest = record->snapshot.token;
            }
        }
        if (candidate == NULL || control_next_token == UINT64_MAX) {
            error = EBUSY;
            goto out;
        }
        record = candidate;
        bzero(record, sizeof(*record));
        record->owner = owner;
        record->controller = controller;
        record->observer = observer;
        record->snapshot.version = IFACE_CONTROL_VERSION;
        record->snapshot.token = control_next_token++;
        record->snapshot.owner_pid = owner->p_pid;
        record->snapshot.controller_pid = controller->p_pid;
        record->snapshot.references = 1;
        record->snapshot.flags = IFACE_CONTROL_ENTERED;
        record->snapshot.gate_stage = result->gate_stage;
        record->snapshot.started_ns = now;
        record->snapshot.deadline_ns = ctx->deadline_ns;
    }
    result->token = record->snapshot.token;
    result->controller_pid = record->snapshot.controller_pid;
    record->snapshot.result = *result;
    record->published = false;
    ctx->control = record;
out:
    mtx_unlock(&control_lock);
    sx_sunlock(&proctree_lock);
    return (error);
}

void
iface_control_hold(struct iface_context *ctx)
{
    struct iface_control_record *record = ctx->control;

    if (record == NULL)
        return;
    mtx_lock(&control_lock);
    KASSERT(record->snapshot.references != 0 &&
        record->snapshot.references != UINT_MAX, ("invalid iface control hold"));
    record->snapshot.references++;
    mtx_unlock(&control_lock);
}

static void
control_drop_locked(struct iface_control_record *record)
{
    mtx_assert(&control_lock, MA_OWNED);
    KASSERT(record->snapshot.references != 0, ("invalid iface control drop"));
    if (--record->snapshot.references == 0) {
        record->snapshot.flags |= IFACE_CONTROL_DRAINED;
        record->snapshot.flags &= ~IFACE_CONTROL_GATED;
        record->snapshot.drained_ns = control_now();
        wakeup(record);
    }
}

void
iface_control_drop(struct iface_context *ctx)
{
    struct iface_control_record *record = ctx->control;

    if (record == NULL)
        return;
    ctx->control = NULL;
    mtx_lock(&control_lock);
    control_drop_locked(record);
    mtx_unlock(&control_lock);
}

/* Publish only a completed, privately owned async result, outside native
 * locks. A later submitting-ioctl end must not overwrite it with a stale
 * timeout snapshot. Ownership remains held until the caller drops it.
 */
void
iface_control_publish(struct iface_context *ctx)
{
    struct iface_control_record *record = ctx->control;

    if (record == NULL)
        return;
    mtx_lock(&control_lock);
    KASSERT(record->snapshot.references != 0, ("invalid iface result publish"));
    record->snapshot.result = *ctx->result;
    record->published = true;
    mtx_unlock(&control_lock);
}

void
iface_control_end(struct iface_context *ctx)
{
    struct iface_control_record *record = ctx->control;

    if (record == NULL)
        return;
    ctx->control = NULL;
    mtx_lock(&control_lock);
    if (!record->published)
        record->snapshot.result = *ctx->result;
    record->snapshot.flags |= IFACE_CONTROL_ENDED;
    record->snapshot.ended_ns = control_now();
    control_drop_locked(record);
    mtx_unlock(&control_lock);
}

bool
iface_case_cancelled(const struct iface_context *ctx)
{
    struct iface_control_record *record = ctx->control;
    bool cancelled;

    if (record == NULL)
        return (false);
    mtx_lock(&control_lock);
    if (control_now() >= record->snapshot.deadline_ns)
        control_cancel(record, IFACE_CANCEL_DEADLINE);
    cancelled = (record->snapshot.flags & IFACE_CONTROL_CANCELLED) != 0;
    mtx_unlock(&control_lock);
    return (cancelled);
}

int
iface_case_checkpoint(struct iface_context *ctx, unsigned int stage)
{
    struct iface_control_record *record = ctx->control;
    uint64_t now, remaining, ticks;
    int error;
    bool gated = false;

    if (stage < IFACE_CASE_SETUP || stage > IFACE_CASE_FINISH)
        return (EINVAL);
    if (record == NULL)
        return (0);
    mtx_lock(&control_lock);
    if (record->gate_waiters == 0 || record->snapshot.gate_stage == stage)
        record->snapshot.stage = stage;
    error = 0;
    for (;;) {
        now = control_now();
        if (now >= record->snapshot.deadline_ns)
            control_cancel(record, IFACE_CANCEL_DEADLINE);
        if ((record->snapshot.flags & IFACE_CONTROL_CANCELLED) != 0) {
            error = record->snapshot.cancel_reason == IFACE_CANCEL_DEADLINE ?
                ETIMEDOUT : ECANCELED;
            break;
        }
        if (record->snapshot.gate_stage != stage)
            break;
        record->snapshot.flags |= IFACE_CONTROL_GATED;
        if (!gated) {
            record->gate_waiters++;
            gated = true;
        }
        remaining = record->snapshot.deadline_ns - now;
        ticks = (remaining * hz + 999999999ULL) / 1000000000ULL;
        error = msleep(record, &control_lock, PWAIT | PCATCH, "ifgate",
            (int)MIN(MAX(ticks, 1), (uint64_t)INT_MAX));
        if (error != 0 && error != EWOULDBLOCK) {
            control_cancel(record, IFACE_CANCEL_SIGNAL);
            break;
        }
    }
    if (gated)
        record->gate_waiters--;
    if (record->gate_waiters == 0)
        record->snapshot.flags &= ~IFACE_CONTROL_GATED;
    mtx_unlock(&control_lock);
    return (error);
}

int
iface_control_ioctl(unsigned long command, void *data, struct thread *td)
{
    struct iface_control_request *request = data;
    struct iface_control_record *record, *found;
    struct proc *caller;
    unsigned int i;

    if (command != IFACE_IOCTL_STATUS && command != IFACE_IOCTL_CANCEL)
        return (ENOTTY);
    if (request->version != IFACE_CONTROL_VERSION || request->reserved != 0 ||
        request->controller_pid < 0 ||
        (command == IFACE_IOCTL_CANCEL && request->token == 0))
        return (EINVAL);
    caller = td->td_proc;
    found = NULL;
    mtx_lock(&control_lock);
    if (control_records == NULL) {
        mtx_unlock(&control_lock);
        return (ENXIO);
    }
    for (i = 0; i < IFACE_CONTROL_RECORDS; i++) {
        record = &control_records[i];
        if (record->snapshot.token == 0 ||
            (request->token != 0 && request->token != record->snapshot.token) ||
            (request->token == 0 && record->snapshot.token <= request->after_token) ||
            (request->controller_pid != 0 &&
            request->controller_pid != record->snapshot.controller_pid))
            continue;
        if (caller != record->owner && caller != record->controller &&
            caller != record->observer) {
            if (request->token != 0) {
                mtx_unlock(&control_lock);
                return (EPERM);
            }
            continue;
        }
        if (found == NULL || record->snapshot.token < found->snapshot.token)
            found = record;
    }
    if (found == NULL) {
        mtx_unlock(&control_lock);
        return (ENOENT);
    }
    if (command == IFACE_IOCTL_CANCEL)
        control_cancel(found, IFACE_CANCEL_EXPLICIT);
    *request = found->snapshot;
    mtx_unlock(&control_lock);
    return (0);
}
