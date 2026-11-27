/*
 * proc_spawn.c - PID 1, the Linux launcher task, SPAWN and WAIT (plan 3.1 "Initial processes").
 *
 * All of it runs on the calling controller thread, which is the Linux task's host thread (lkl_external_task_bind)
 * while Linux builds the task: clone, stock execve.  Only when exec succeeded is the task unbound and a native
 * endpoint created for it (lkl_endpoint_create); a failing exec creates no FreeBSD process at all: the task is
 * retired in Linux and the Linux errno is returned.
 *
 *   launcher: a Linux task cloned from PID 1 at BOOT, never given an endpoint; the Linux parent of every SPAWNed
 *   process.  Binding is exclusive per host thread, so SPAWN and WAIT serialise on launcher_lock.
 */
#include "proc_internal.h"

#define SPAWN_PATH_MAX   4096u
#define SPAWN_BUF_MAX    (256u * 1024u)
#define SPAWN_ARG_MAX    4096u

/* ---- argument import -------------------------------------------------------------------------- */

struct strvec {
    char *buf;
    const char **vec;
};

static void
strvec_free(struct strvec *s)
{
    proc_free(s->buf);
    proc_free(s->vec);
    s->buf = NULL;
    s->vec = NULL;
}

static int
copy_in(void *dst, const void *src, unsigned long n, int user)
{
    unsigned long i;

    if (user)
        return VI->copyin(src, dst, n);
    for (i = 0; i < n; i++)
        ((u8 *)dst)[i] = ((const u8 *)src)[i];
    return 0;
}

/* `count` NUL-terminated strings back to back in [src, src+len). */
static int
strvec_import(struct strvec *s, const char *src, u32 len, u32 count, int user)
{
    u32 i, pos = 0;
    int err;

    s->buf = NULL;
    s->vec = NULL;
    if (len > SPAWN_BUF_MAX || count > SPAWN_ARG_MAX || (count != 0 && (src == NULL || len == 0)))
        return LKL_EINVAL;
    s->vec = proc_alloc(((unsigned long)count + 1) * sizeof(char *));
    s->buf = proc_alloc((unsigned long)len + 1);
    if (s->vec == NULL || s->buf == NULL) {
        strvec_free(s);
        return LKL_ENOMEM;
    }
    if (len != 0) {
        err = copy_in(s->buf, src, len, user);
        if (err != 0) {
            strvec_free(s);
            return err == LKL_EFAULT ? LKL_EFAULT : err;
        }
    }
    s->buf[len] = '\0';
    for (i = 0; i < count; i++) {
        u32 start = pos;

        while (pos < len && s->buf[pos] != '\0')
            pos++;
        if (pos >= len) {                                   /* unterminated */
            strvec_free(s);
            return LKL_EINVAL;
        }
        s->vec[i] = &s->buf[start];
        pos++;
    }
    s->vec[count] = NULL;
    return 0;
}

static int
path_import(char **out, const char *src, int user)
{
    char *p = proc_alloc(SPAWN_PATH_MAX);
    unsigned long done = 0;
    int err;

    if (p == NULL)
        return LKL_ENOMEM;
    if (src == NULL) {
        proc_free(p);
        return LKL_EINVAL;
    }
    if (user) {
        err = VI->copyinstr(src, p, SPAWN_PATH_MAX, &done);
        if (err != 0) {
            proc_free(p);
            return err == 63 /* ENAMETOOLONG */ ? LKL_EINVAL : err;
        }
    } else {
        unsigned long i;

        for (i = 0; i < SPAWN_PATH_MAX - 1 && src[i] != '\0'; i++)
            p[i] = src[i];
        if (src[i] != '\0') {
            proc_free(p);
            return LKL_EINVAL;
        }
        p[i] = '\0';
    }
    if (p[0] == '\0') {
        proc_free(p);
        return LKL_EINVAL;
    }
    *out = p;
    return 0;
}

static const char *
base_name(const char *path)
{
    const char *b = path;

    for (; *path != '\0'; path++)
        if (*path == '/' && path[1] != '\0')
            b = path + 1;
    return b;
}

/* ---- retiring a Linux task that never got an endpoint ---------------------------------------------------- */

/* The task is unbound.  Bind it, exit it in Linux (zombie child of the launcher), reap it through the launcher
 * and release the handle.  Called with launcher_lock held. */
int
proc_launcher_kill_task(void *task, int wait_status)
{
    struct lkl_et_identity id;
    struct lkl_et_wait_result res;
    int r, pid = 0;

    if (lkl_external_task_get_identity(task, &id) == 0)
        pid = id.pid;
    r = lkl_external_task_bind(task);
    if (r == 0)
        r = lkl_external_task_exit_commit(task, wait_status);       /* the binding is consumed */
    if (r < 0)
        return -r;
    if (lkl_external_task_bind(proc_g.launcher) == 0) {
        (void)lkl_external_task_wait4(proc_g.launcher, pid, 0, &res);
        (void)lkl_external_task_unbind(proc_g.launcher);
    }
    (void)lkl_external_task_release(task);
    return 0;
}

/* ---- zombies of the launcher: reaped as soon as they appear ------------------------------------------------ */

/* Every SPAWNed process is a Linux child of the launcher.  Nobody calls WAIT for most of them (a driver that spawns
 * `systemctl poweroff`, a shell that finishes), and an unreaped child stays a zombie for ever: it is visible to the guest
 * (systemd-shutdown waits for "process 829 (systemctl)" until timeout, kill(pid, 0) succeeds on a zombie) and it holds one
 * of the kernel's 360 thread-cap reservations.  The lkl-handle kthread therefore reaps the launcher's zombies right after
 * every endpoint exit (proc_unbind_event raises drain_req) and keeps the wait status in a small table; WAIT serves from the
 * table first and from the real wait4 second, so the observable semantics (status, pid, WNOHANG, ECHILD) are unchanged.
 * The table write happens under launcher_lock, the same lock every Linux wait4 of the launcher takes: a WAIT probe that
 * found nothing in wait4 and then looks at the table again cannot miss an entry whose zombie it did not see. */
static void
exited_put_locked(int pid, int status)
{
    unsigned slot;

    if (proc_g.exited_n == PROC_EXITED_MAX) {                         /* full: forget the oldest */
        proc_g.exited_head = (proc_g.exited_head + 1) % PROC_EXITED_MAX;
        proc_g.exited_n--;
    }
    slot = (proc_g.exited_head + proc_g.exited_n) % PROC_EXITED_MAX;
    proc_g.exited[slot].pid = pid;
    proc_g.exited[slot].status = status;
    proc_g.exited_n++;
}

/* pid > 0: that child; pid == -1: the oldest.  Other selectors (process groups) never match the table. */
static int
exited_take(int pid, int *status)
{
    unsigned i, j;
    int r = 0;

    if (pid <= 0 && pid != -1)
        return 0;
    proc_lock();
    for (i = 0; i < proc_g.exited_n; i++) {
        unsigned idx = (proc_g.exited_head + i) % PROC_EXITED_MAX;

        if (pid != -1 && proc_g.exited[idx].pid != pid)
            continue;
        r = proc_g.exited[idx].pid;
        *status = proc_g.exited[idx].status;
        for (j = i; j + 1 < proc_g.exited_n; j++)                    /* close the gap, keep the order */
            proc_g.exited[(proc_g.exited_head + j) % PROC_EXITED_MAX] =
                proc_g.exited[(proc_g.exited_head + j + 1) % PROC_EXITED_MAX];
        proc_g.exited_n--;
        break;
    }
    proc_unlock();
    return r;
}

struct drain_run {
    unsigned n;
    int locked;                                                      /* launcher_lock is held by this call */
    int bound;                                                       /* the launcher is bound to this thread */
};

static void
launcher_drain_body(void *a)
{
    struct drain_run *d = a;
    struct lkl_et_wait_result res;
    int r;

    PHOST->mutex_lock(proc_g.launcher_lock);                         /* a contended host mutex unwinds under DEAD: locked stays 0 */
    d->locked = 1;
    if (lkl_external_task_bind(proc_g.launcher) == 0) {
        d->bound = 1;
        while ((r = lkl_external_task_wait4(proc_g.launcher, -1, LKL_ET_WNOHANG, &res)) > 0) {
            proc_lock();
            exited_put_locked(r, res.wait_status);
            proc_unlock();
            d->n++;
        }
        (void)lkl_external_task_unbind(proc_g.launcher);
        d->bound = 0;
    }
    PHOST->mutex_unlock(proc_g.launcher_lock);
    d->locked = 0;
}

/* Runs on the lkl-handle kthread with no entry frame of its own: bind/wait4/unbind are Linux calls through the lease, so a DEAD/HALT landing
 * after the is_dead test unwound the kthread with launcher_lock still held (and the thread gone from the teardown's point of view).  Private
 * frame: after an unwind Linux is gone, only the lock needs to be given back. */
void
proc_launcher_drain(void)
{
    volatile struct drain_run d;

    d.n = 0;
    d.locked = 0;
    d.bound = 0;
    if (!proc_g.ready || proc_g.launcher == NULL || lkl_host_is_dead())
        return;
    if (!proc_call_nounwind(launcher_drain_body, (void *)&d) && d.locked)
        PHOST->mutex_unlock(proc_g.launcher_lock);                   /* unwound while holding it */
    if (d.n != 0)
        proc_bump_exit_gen();                                        /* WAIT sleepers: an exit is ready in the table */
}

/* ---- PID 1 ----------------------------------------------------------------------------------------------- */

int
lkl_proc_start_init(const char *path, const char *const argv[], const char *const envp[], int *linux_errno)
{
    struct lkl_et_lifecycle lc;
    void *init = NULL, *launcher = NULL;
    int pid = 0, r, err;
    long x;

    if (linux_errno != NULL)
        *linux_errno = 0;
    if (!proc_g.ready)
        return LKL_ENXIO;
    if (path == NULL || argv == NULL || envp == NULL)
        return LKL_EINVAL;
    r = lkl_external_task_claim_init(&init);                /* binds PID 1 to this thread */
    if (r < 0) {
        if (linux_errno != NULL)
            *linux_errno = -r;
        return LKL_EBUSY;
    }
    /* The launcher is a child of PID 1 that never executes user code.  It is a kernel thread to userspace (PF_KTHREAD): systemd
     * never signals or waits for kernel threads, so an orderly shutdown is not held by a task that can only clone. */
    r = lkl_external_task_clone(init, 0, LKL_ET_SIGCHLD, "lkl-launcher", &launcher);
    if (r == 0)
        r = lkl_external_task_commit(launcher);
    if (r == 0)
        r = lkl_external_task_set_kthread(launcher);
    if (r < 0) {
        if (launcher != NULL)
            (void)lkl_external_task_rollback(launcher);
        (void)lkl_external_task_unbind(init);
        if (linux_errno != NULL)
            *linux_errno = -r;
        return LKL_ENOMEM;
    }
    proc_g.launcher = launcher;
    proc_umh_prepare(init);                                 /* the launcher of usermode helpers (failure: helpers keep the stock path) */

    x = lkl_ext_user_exec(init, path, argv, envp);          /* stock Linux execve of the init path */
    if (x != LKL_EXT_USER_EXEC_IMAGE_READY) {
        (void)lkl_external_task_unbind(init);
        if (linux_errno != NULL)
            *linux_errno = x < 0 ? (int)-x : LKL_VEC_ENOSYS_LINUX;
        return LKL_EINVAL;
    }
    r = lkl_ext_user_take_lifecycle(init, &lc);
    (void)lkl_external_task_unbind(init);                   /* the endpoint thread binds it */
    if (r < 0 || lc.action != LKL_EXT_USER_EXEC_IMAGE_READY) {
        if (linux_errno != NULL)
            *linux_errno = r < 0 ? -r : LKL_VEC_ENOSYS_LINUX;
        return LKL_EINVAL;
    }
    proc_g.init_handle = init;
    err = lkl_endpoint_create(init, init, LKL_EXT_USER_EXEC_IMAGE_READY, &lc.regs, base_name(path), &pid);
    if (err != 0)
        proc_g.init_handle = NULL;
    else
        proc_umh_start();
    return err;
}

/* ---- SPAWN ----------------------------------------------------------------------------------------------- */

int
lkl_proc_spawn(lkl_u32 callflags, struct lkl_ctl_spawn_args *a)
{
    const int user = (callflags & LKL_CALL_KERNEL) == 0;
    struct lkl_et_lifecycle lc;
    struct lkl_et_identity id;
    struct strvec argv = { NULL, NULL }, envp = { NULL, NULL };
    char *path = NULL;
    void *child = NULL;
    int err, r, pid = 0;
    long x;

    if (a == NULL)
        return LKL_EINVAL;
    a->out_pid = 0;
    a->out_linux_errno = 0;
    if (!proc_g.ready || proc_g.launcher == NULL)
        return LKL_ENXIO;
    if (lkl_host_is_dead())
        return LKL_ENXIO;
    err = path_import(&path, a->path, user);
    if (err == 0)
        err = strvec_import(&argv, a->argv_buf, a->argv_len, a->argc, user);
    if (err == 0)
        err = strvec_import(&envp, a->envp_buf, a->envp_len, a->envc, user);
    if (err != 0)
        goto out;

    PHOST->mutex_lock(proc_g.launcher_lock);
    r = lkl_external_task_bind(proc_g.launcher);
    if (r == 0) {
        r = lkl_external_task_clone(proc_g.launcher, 0, LKL_ET_SIGCHLD, base_name(path), &child);
        if (r == 0)
            r = lkl_external_task_commit(child);
        if (r < 0 && child != NULL) {
            (void)lkl_external_task_rollback(child);
            child = NULL;
        }
        (void)lkl_external_task_unbind(proc_g.launcher);
    }
    if (r < 0) {                                            /* Linux could not even create the task */
        a->out_linux_errno = -r;
        PST(spawn_failed);
        PHOST->mutex_unlock(proc_g.launcher_lock);
        goto out;
    }
    if (lkl_external_task_get_identity(child, &id) == 0)
        pid = id.pid;

    if (a->flags & LKL_SPAWN_F_CONSOLE) {                   /* fds 0/1/2 = the console rings, installed before exec */
        err = proc_g.spawn_prepare != NULL ? proc_g.spawn_prepare(child, a->flags) : LKL_ENOTSUP;
        if (err != 0) {
            (void)proc_launcher_kill_task(child, 9);
            PST(spawn_failed);
            PHOST->mutex_unlock(proc_g.launcher_lock);
            goto out;
        }
    }
    r = lkl_external_task_bind(child);                      /* this thread is the child's host thread for exec */
    x = r == 0 ? lkl_ext_user_exec(child, path, argv.vec, envp.vec) : r;
    if (x != LKL_EXT_USER_EXEC_IMAGE_READY) {
        /* exec failed: no FreeBSD process is ever created; the task exits in Linux. */
        a->out_linux_errno = x < 0 ? (int)-x : LKL_VEC_ENOSYS_LINUX;
        if (r == 0)
            (void)lkl_external_task_unbind(child);
        (void)proc_launcher_kill_task(child, 127 << 8);
        PST(spawn_exec_failed);
        PHOST->mutex_unlock(proc_g.launcher_lock);
        err = 0;
        goto out;
    }
    r = lkl_ext_user_take_lifecycle(child, &lc);
    (void)lkl_external_task_unbind(child);
    if (r < 0 || lc.action != LKL_EXT_USER_EXEC_IMAGE_READY) {
        (void)proc_launcher_kill_task(child, 9);
        PST(spawn_failed);
        PHOST->mutex_unlock(proc_g.launcher_lock);
        err = LKL_EINVAL;
        goto out;
    }
    PHOST->mutex_unlock(proc_g.launcher_lock);              /* creation can take a while; the child is unbound */

    err = lkl_endpoint_create(child, child, LKL_EXT_USER_EXEC_IMAGE_READY, &lc.regs, base_name(path), &pid);
    if (err != 0) {
        PHOST->mutex_lock(proc_g.launcher_lock);
        (void)proc_launcher_kill_task(child, 9);            /* never got to run: SIGKILL status */
        PHOST->mutex_unlock(proc_g.launcher_lock);
        PST(spawn_failed);
        goto out;
    }
    a->out_pid = pid;
    PST(spawn_ok);
    if (vec_trace_on()) {                                   /* a spawned process never calls execve: its image is the SPAWN path */
        lkl_u32 n = 0;

        while (path[n] != '\0')
            n++;
        vec_trace_exec(pid, pid, path, n);
    }
    err = 0;
out:
    proc_free(path);
    strvec_free(&argv);
    strvec_free(&envp);
    return err;
}

/* ---- services for host-side code that needs a bound Linux task ---------------------------------------------------- */

int
lkl_proc_launcher_run(int (*fn)(void *), void *arg)
{
    int r, rv;

    if (fn == NULL)
        return -LKL_EINVAL;
    if (!proc_g.ready || proc_g.launcher == NULL)
        return -LKL_ENXIO;
    PHOST->mutex_lock(proc_g.launcher_lock);
    r = lkl_external_task_bind(proc_g.launcher);
    if (r < 0) {
        PHOST->mutex_unlock(proc_g.launcher_lock);
        return r;
    }
    rv = fn(arg);
    (void)lkl_external_task_unbind(proc_g.launcher);
    PHOST->mutex_unlock(proc_g.launcher_lock);
    return rv;
}

lkl_u32
lkl_proc_core_owned_tasks(void)
{
    lkl_u32 n = 0;

    if (!proc_g.ready)
        return 0;
    /* The launcher is a PF_KTHREAD task now: the kernel's user-task census (lkl_external_count_user_tasks, which the drivers
     * compare with this number) no longer counts it, so neither do we. */
    proc_lock();
    if (proc_g.init_handle != NULL && !proc_g.init_exited)
        n++;
    proc_unlock();
    return n;
}

/* ---- WAIT ------------------------------------------------------------------------------------------------- */

/* Blocking wait: the Linux wait4 is always the nonblocking probe; when nothing is ready the caller sleeps on
 * proc_g.exit_gen (a BSD wakeup channel, interlocked by the BSD mutex wait_mtx) with PCATCH.  Every Linux EXIT
 * (proc_exit.c), BSD reap and HALT/DEAD/fini bumps the generation under the same mutex and wakes the channel, so there
 * is no lost wakeup and no polling.  A signal for the calling thread ends the sleep with EINTR. */
int
lkl_proc_wait(lkl_u32 callflags, struct lkl_ctl_wait_args *a)
{
    struct lkl_et_wait_result res;
    void *wm;
    u32 gen;
    int r, err;

    (void)callflags;
    if (a == NULL)
        return LKL_EINVAL;
    a->out_pid = -1;
    a->out_linux_errno = 0;
    a->out_status = 0;
    if (!proc_g.ready || proc_g.launcher == NULL)
        return LKL_ENXIO;
    wm = (u8 *)proc_g.wait_mtx + VK->mtx_mtx_lock;
    for (;;) {
        if (lkl_host_is_dead() || !proc_g.ready)
            return LKL_ENXIO;
        VI->mtx_lock_flags_(wm, 0, "lkl", 0);
        gen = proc_g.exit_gen;
        VI->mtx_unlock_flags_(wm, 0, "lkl", 0);
        r = exited_take(a->pid, &res.wait_status);                  /* already reaped by proc_launcher_drain */
        if (r > 0) {
            a->out_pid = r;
            a->out_status = res.wait_status;
            return 0;
        }
        PHOST->mutex_lock(proc_g.launcher_lock);
        r = lkl_external_task_bind(proc_g.launcher);
        if (r == 0) {
            r = lkl_external_task_wait4(proc_g.launcher, a->pid, a->options, &res);   /* always nonblocking */
            (void)lkl_external_task_unbind(proc_g.launcher);
        }
        PHOST->mutex_unlock(proc_g.launcher_lock);
        if (r <= 0) {                                               /* the drain may have reaped it between the two looks */
            int ds, dp = exited_take(a->pid, &ds);

            if (dp > 0) {
                a->out_pid = dp;
                a->out_status = ds;
                return 0;
            }
        }
        if (r > 0) {
            a->out_pid = r;
            a->out_status = res.wait_status;
            /* The task handle is released by the lkl-handle kthread: Linux reported the reap from release_task(). */
            return 0;
        }
        if (r < 0) {
            a->out_linux_errno = -r;
            return 0;
        }
        if (a->options & LKL_ET_WNOHANG) {                  /* eligible children, no event */
            a->out_pid = 0;
            return 0;
        }
        VI->mtx_lock_flags_(wm, 0, "lkl", 0);
        err = 0;
        if (proc_g.exit_gen == gen)                         /* nothing happened since the probe */
            err = VI->_sleep(&proc_g.exit_gen, (u8 *)proc_g.wait_mtx + VK->mtx_lock_object, (int)VK->k_PCATCH, "lklwait", 0, 0, 0);
        VI->mtx_unlock_flags_(wm, 0, "lkl", 0);
        if (err == P_EINTR || err == P_ERESTART) {
            PST(wait_eintr);
            return LKL_EINTR;
        }
    }
}
