/*
 * proc_umh.c - usermode helpers as native endpoints (docs/KERNEL_LKL_KPI.md "Usermode helpers").
 *
 * Linux asks for a helper (core_pattern pipe, request_module -> modprobe, orderly_poweroff, request_key, hotplug, cgroup release agent) through
 * call_usermodehelper_exec().  The kernel overlay hands the request here (ops->launch, called with the CPU lease held: it only queues); the lkl-umh kthread runs it
 * exactly like SPAWN (proc_spawn.c) but from ITS OWN launcher task:
 *
 *   clone from the umh launcher -> bind -> lkl_umh_exec (stock pre-exec work + sub_info->init, then the stock exec) -> take the lifecycle -> unbind
 *   -> lkl_endpoint_create -> complete the request (UMH_NO_WAIT / UMH_WAIT_EXEC: now; UMH_WAIT_PROC: when the launcher drain reaps the helper, with its wait status).
 *
 * Deadlock freedom BY CONSTRUCTION (Main's requirement, proof in the KPI doc): the lkl-umh thread
 *   - never takes launcher_lock (SPAWN/WAIT hold it across an exec, and that exec can request a helper (request_module for a binfmt) and wait for it);
 *   - is the ONLY user of the umh launcher, so that binding needs no lock at all;
 *   - never waits for anything that a requester can hold: its blocking points are Linux I/O of the helper's exec, the endpoint start (lkl-spawn kthread) and the
 *     lease; none of them is held across a helper request by anybody (every requester sleeps in Linux, which releases the lease);
 *   - cannot be asked to serve a request made BY ITS OWN exec: the child carries thread.lkl_umh_exec during lkl_umh_exec and a helper requested from that exec fails with
 *     -EAGAIN in the kernel (umh.c), so a single serving thread is enough and cannot wait for itself.
 */
#include "proc_internal.h"

#define UMH_WAIT_PROC_BIT 0x02
#define E_NOMEM    12
#define E_AGAIN    11
#define E_NXIO     6
#define E_IO       5
#define E_NOEXEC   8
#define E_CANCELED 125

struct umh_wait {
    struct umh_wait *next;
    lkl_s32 pid;
    struct lkl_umh_req *req;
};

static struct {
    void *launcher;                     /* the umh launcher task handle (never has an endpoint) */
    void *sem;                          /* requests / drain / stop */
    lkl_thread_t tid;
    struct lkl_umh_req *q_head, *q_tail;
    struct umh_wait *waits;             /* UMH_WAIT_PROC helpers started, not yet reaped (proc_lock) */
    lkl_u32 nwaits;                     /* atomic: length of `waits` */
    lkl_u32 nlive;                      /* atomic: helpers launched (any wait mode) and not yet reaped by the drain.  Endpoint exits wake the umh thread only while it is non-zero (no wake-up
                                         * per exit otherwise): a UMH_NO_WAIT / UMH_WAIT_EXEC helper has no waits entry, but it is a child of the launcher and its zombie must be reaped too */
    lkl_u32 drain_req;                  /* atomic */
    lkl_u32 stopping;                   /* atomic */
    lkl_u32 running;                    /* atomic: ops registered, thread serving */
    lkl_u64 launched, failed, completed;    /* ring-visible through umh_log only */
} umh;

static const struct lkl_et_umh_ops umh_ops;

/* "core: umh <what> pid=N err=M" into the log ring (never printk). */
static void
umh_log(const char *what, int pid, int err)
{
    char line[96];
    static const char pre[] = "core: umh ";
    unsigned n = 0, i;
    int v[2];
    static const char *const names[2] = { " pid=", " err=" };

    v[0] = pid;
    v[1] = err;
    for (i = 0; pre[i]; i++)
        line[n++] = pre[i];
    for (i = 0; what[i] && n < 40; i++)
        line[n++] = what[i];
    for (i = 0; i < 2; i++) {
        char d[12];
        unsigned k = 0, m;
        lkl_u32 x = v[i] < 0 ? (lkl_u32)(-v[i]) : (lkl_u32)v[i];

        for (m = 0; names[i][m]; m++)
            line[n++] = names[i][m];
        if (v[i] < 0)
            line[n++] = '-';
        do {
            d[k++] = (char)('0' + x % 10);
            x /= 10;
        } while (x != 0);
        while (k != 0)
            line[n++] = d[--k];
    }
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
}

/* ops->launch: kworker context, CPU lease held: queue and wake, nothing else. */
static int
umh_launch(struct lkl_umh_req *req)
{
    if (!__atomic_load_n(&umh.running, __ATOMIC_ACQUIRE) || __atomic_load_n(&umh.stopping, __ATOMIC_ACQUIRE))
        return -E_NXIO;
    req->core = NULL;
    proc_lock();
    if (umh.q_tail != NULL)
        umh.q_tail->core = req;
    else
        umh.q_head = req;
    umh.q_tail = req;
    proc_unlock();
    PHOST->sem_up(umh.sem);
    return 0;
}

static struct lkl_umh_req *
umh_pop(void)
{
    struct lkl_umh_req *r;

    proc_lock();
    r = umh.q_head;
    if (r != NULL) {
        umh.q_head = r->core;
        if (umh.q_head == NULL)
            umh.q_tail = NULL;
        r->core = NULL;
    }
    proc_unlock();
    return r;
}

/* Complete a request: needs a Linux context, so the umh launcher is bound around the call (its binding is only ever held by this thread). */
static void
umh_finish(struct lkl_umh_req *req, int retval)
{
    if (lkl_external_task_bind(umh.launcher) == 0) {
        lkl_umh_done(umh.launcher, req, retval);
        (void)lkl_external_task_unbind(umh.launcher);
        __atomic_add_fetch(&umh.completed, 1, __ATOMIC_RELAXED);
    }
}

/* A task that never got an endpoint: exit it in Linux, reap it through the umh launcher, release the handle (proc_launcher_kill_task for this launcher). */
static void
umh_kill_task(void *task, int wait_status)
{
    struct lkl_et_wait_result res;
    struct lkl_et_identity id;
    int pid = 0;

    if (lkl_external_task_get_identity(task, &id) == 0)
        pid = id.pid;
    if (lkl_external_task_bind(task) == 0 && lkl_external_task_exit_commit(task, wait_status) == 0) {   /* the binding is consumed */
        if (lkl_external_task_bind(umh.launcher) == 0) {
            (void)lkl_external_task_wait4(umh.launcher, pid, 0, &res);
            (void)lkl_external_task_unbind(umh.launcher);
        }
    }
    (void)lkl_external_task_release(task);
}

static const char *
umh_base(const char *path)
{
    const char *b = path;

    for (; *path != '\0'; path++)
        if (*path == '/' && path[1] != '\0')
            b = path + 1;
    return b;
}

static void
umh_wait_remove(struct umh_wait *w)
{
    struct umh_wait **pp;

    proc_lock();
    for (pp = &umh.waits; *pp != NULL; pp = &(*pp)->next)
        if (*pp == w) {
            *pp = w->next;
            __atomic_sub_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);
            break;
        }
    proc_unlock();
}

struct umh_run {
    struct lkl_umh_req *req;
};

static void
umh_serve_body(void *a)
{
    struct lkl_umh_req *r = ((struct umh_run *)a)->req;
    struct lkl_et_lifecycle lc;
    struct lkl_et_identity id;
    struct umh_wait *w = NULL;
    char comm[16];
    void *child = NULL;
    int rc, x, pid = 0, err, bound = 0, i;
    const char *base = umh_base(r->path);

    for (i = 0; i < 15 && base[i] != '\0'; i++)
        comm[i] = base[i];
    comm[i] = '\0';

    /* 1. the Linux task: a child of the umh launcher (never the SPAWN launcher: no launcher_lock) */
    rc = lkl_external_task_bind(umh.launcher);
    if (rc == 0) {
        rc = lkl_external_task_clone(umh.launcher, 0, LKL_ET_SIGCHLD, comm, &child);
        if (rc == 0)
            rc = lkl_external_task_commit(child);
        if (rc < 0 && child != NULL) {
            (void)lkl_external_task_rollback(child);
            child = NULL;
        }
        (void)lkl_external_task_unbind(umh.launcher);
    }
    if (rc < 0) {
        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);
        umh_log("clone failed", 0, rc);
        umh_finish(r, rc);
        return;
    }
    if (lkl_external_task_get_identity(child, &id) == 0)
        pid = id.pid;

    /* 2. bound: the stock pre-exec work, then the stock exec */
    rc = lkl_external_task_bind(child);
    bound = rc == 0;
    if (bound) {
        x = lkl_umh_exec(child, r, (const char *const *)r->argv, (const char *const *)r->envp);     /* stock pre-exec work (sub_info->init) + execve, in the child's context */
    } else {
        x = rc;
    }
    if (x != LKL_EXT_USER_EXEC_IMAGE_READY) {
        int e = x < 0 ? (int)x : -E_NOEXEC;

        if (bound)
            (void)lkl_external_task_unbind(child);
        umh_kill_task(child, 127 << 8);
        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);
        umh_log("exec failed", pid, e);
        umh_finish(r, e);
        return;
    }
    rc = lkl_ext_user_take_lifecycle(child, &lc);
    (void)lkl_external_task_unbind(child);
    if (rc < 0 || lc.action != LKL_EXT_USER_EXEC_IMAGE_READY) {
        umh_kill_task(child, 9 << 0);
        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);
        umh_log("lifecycle failed", pid, rc < 0 ? rc : -E_IO);
        umh_finish(r, rc < 0 ? rc : -E_IO);
        return;
    }

    /* 3. UMH_WAIT_PROC: register BEFORE the endpoint can run and exit (the launcher drain looks the pid up) */
    if (r->wait & UMH_WAIT_PROC_BIT) {
        w = proc_alloc(sizeof(*w));
        if (w == NULL) {
            umh_kill_task(child, 9 << 0);
            umh_log("no memory", pid, -E_NOMEM);
            umh_finish(r, -E_NOMEM);
            return;
        }
        w->pid = pid;
        w->req = r;
        __atomic_add_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);          /* counted before the endpoint can run and exit */
        proc_lock();
        w->next = umh.waits;
        umh.waits = w;
        proc_unlock();
    }

    /* 4. the native endpoint (the same call SPAWN makes).  Counted before it can run and exit: its exit event must find nlive != 0 and drain (reap) it, whatever the wait mode */
    __atomic_add_fetch(&umh.nlive, 1, __ATOMIC_ACQ_REL);
    err = lkl_endpoint_create(child, child, LKL_EXT_USER_EXEC_IMAGE_READY, &lc.regs, comm, &pid);
    if (err != 0) {
        __atomic_sub_fetch(&umh.nlive, 1, __ATOMIC_ACQ_REL);
        if (w != NULL) {
            umh_wait_remove(w);
            proc_free(w);
        }
        umh_kill_task(child, 9 << 0);
        __atomic_add_fetch(&umh.failed, 1, __ATOMIC_RELAXED);
        umh_log("endpoint failed", pid, err);
        umh_finish(r, -E_AGAIN);
        return;
    }
    __atomic_add_fetch(&umh.launched, 1, __ATOMIC_RELAXED);
    if (w == NULL)
        umh_finish(r, 0);               /* UMH_NO_WAIT / UMH_WAIT_EXEC: the helper exists and runs; the pipe of a core dump is installed */
}

static void
umh_drain_body(void *unused)
{
    struct lkl_et_wait_result res;
    int pid;

    (void)unused;
    if (lkl_external_task_bind(umh.launcher) != 0)
        return;
    while ((pid = lkl_external_task_wait4(umh.launcher, -1, LKL_ET_WNOHANG, &res)) > 0) {
        struct umh_wait *w, **pp;

        if (__atomic_load_n(&umh.nlive, __ATOMIC_ACQUIRE) != 0)        /* a zombie child of the launcher: reaped whatever its wait mode (NO_WAIT / WAIT_EXEC have no entry) */
            __atomic_sub_fetch(&umh.nlive, 1, __ATOMIC_ACQ_REL);

        proc_lock();
        for (pp = &umh.waits; (w = *pp) != NULL; pp = &w->next)
            if (w->pid == pid) {
                *pp = w->next;
                __atomic_sub_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);
                break;
            }
        proc_unlock();
        if (w != NULL) {
            lkl_umh_done(umh.launcher, w->req, res.wait_status);       /* inside the launcher-bound frame: a Linux context */
            __atomic_add_fetch(&umh.completed, 1, __ATOMIC_RELAXED);
            proc_free(w);
        }
    }
    (void)lkl_external_task_unbind(umh.launcher);
}

static void
umh_main(void *arg)
{
    (void)arg;
    for (;;) {
        struct lkl_umh_req *r;

        PHOST->sem_down(umh.sem);
        for (;;) {
            struct umh_run run;

            if (__atomic_exchange_n(&umh.drain_req, 0, __ATOMIC_ACQ_REL) != 0 && !lkl_host_is_dead())
                (void)proc_call_nounwind(umh_drain_body, NULL);
            r = __atomic_load_n(&umh.stopping, __ATOMIC_ACQUIRE) ? NULL : umh_pop();
            if (r == NULL)
                break;
            if (lkl_host_is_dead())
                continue;                       /* no Linux after DEAD: nobody to complete */
            run.req = r;
            (void)proc_call_nounwind(umh_serve_body, &run);
        }
        if (__atomic_load_n(&umh.stopping, __ATOMIC_ACQUIRE))
            break;
    }
}

/* ---- life cycle -------------------------------------------------------------------------------------------------- */

/* While init is still bound to the calling thread (lkl_proc_start_init): the umh launcher is a second kthread-to-userspace child of PID 1.  A failure only
 * means helpers keep the stock path. */
void
proc_umh_prepare(void *init)
{
    void *h = NULL;
    int r;

    umh.launcher = NULL;
    r = lkl_external_task_clone(init, 0, LKL_ET_SIGCHLD, "lkl-umh", &h);
    if (r == 0)
        r = lkl_external_task_commit(h);
    if (r == 0)
        r = lkl_external_task_set_kthread(h);
    if (r < 0) {
        if (h != NULL)
            (void)lkl_external_task_rollback(h);
        umh_log("launcher failed", 0, r);
        return;
    }
    umh.launcher = h;
}

/* After PID 1 runs: start the serving thread and register the launch ops with the kernel. */
void
proc_umh_start(void)
{
    if (umh.launcher == NULL || umh.tid != 0)
        return;
    umh.q_head = umh.q_tail = NULL;
    umh.waits = NULL;
    umh.drain_req = umh.stopping = umh.running = umh.nwaits = umh.nlive = 0;
    umh.launched = umh.failed = umh.completed = 0;
    umh.sem = PHOST->sem_alloc(0);
    if (umh.sem == NULL)
        return;
    umh.tid = PHOST->thread_create(umh_main, NULL);
    if (umh.tid == 0) {
        PHOST->sem_free(umh.sem);
        umh.sem = NULL;
        return;
    }
    __atomic_store_n(&umh.running, 1, __ATOMIC_RELEASE);
    if (lkl_ext_user_register_umh_ops(&umh_ops) != 0)
        __atomic_store_n(&umh.running, 0, __ATOMIC_RELEASE);       /* the kernel keeps the stock path */
}

/* An endpoint exited and unbound: a helper (any wait mode) may be a zombie now. */
void
proc_umh_event(void)
{
    if (!__atomic_load_n(&umh.running, __ATOMIC_ACQUIRE) || __atomic_load_n(&umh.nlive, __ATOMIC_ACQUIRE) == 0)
        return;
    __atomic_store_n(&umh.drain_req, 1, __ATOMIC_RELEASE);
    PHOST->sem_up(umh.sem);
}

/* lkl_proc_fini: stop serving.  0, or 1 when the thread could not be joined (the caller reports EBUSY). */
int
proc_umh_stop(void)
{
    struct lkl_umh_req *r;
    struct umh_wait *w;

    if (umh.tid == 0 && umh.sem == NULL)
        return 0;
    if (!lkl_host_is_dead())
        (void)lkl_ext_user_register_umh_ops(NULL);
    __atomic_store_n(&umh.stopping, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&umh.running, 0, __ATOMIC_RELEASE);
    PHOST->sem_up(umh.sem);
    if (umh.tid != 0) {
#ifdef LKL_PROC_TEST
        if (PHOST->thread_join(umh.tid) != 0)
#else
        if (lkl_host_thread_join_bounded(umh.tid, 100) != 0)
#endif
            return 1;
        umh.tid = 0;
    }
    /* Requests nobody served and helpers nobody reaped: complete them with -ECANCELED while Linux is still there (after DEAD there is nobody to wake). */
    while ((r = umh_pop()) != NULL)
        if (!lkl_host_is_dead())
            umh_finish(r, -E_CANCELED);
    for (;;) {
        proc_lock();
        w = umh.waits;
        if (w != NULL) {
            umh.waits = w->next;
            __atomic_sub_fetch(&umh.nwaits, 1, __ATOMIC_ACQ_REL);
        }
        proc_unlock();
        if (w == NULL)
            break;
        if (!lkl_host_is_dead())
            umh_finish(w->req, -E_CANCELED);
        proc_free(w);
    }
    PHOST->sem_free(umh.sem);
    umh.sem = NULL;
    umh.launcher = NULL;
    return 0;
}

static const struct lkl_et_umh_ops umh_ops = {
    .launch = umh_launch,
};
