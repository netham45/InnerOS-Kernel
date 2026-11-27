#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Identity fast path fixture (core/vec/vec_fast.c fast_ident, kernel/arch/lkl/kernel/ident_gate.h).  Static Linux program of the blocking PID 1
 * fixture; every measured call is a raw `syscall` instruction.  getpid 39, gettid 186, getppid 110, getuid 102, geteuid 107, getgid 104, getegid 108.
 *
 * `eq`: equivalence scenarios.  Truth is read through the ordinary path (/proc/thread-self/status: Tgid Pid PPid Uid Gid, every read is a Linux entry) or
 * from a seccomp-allow-all reference (TIF_SECCOMP makes the Linux-side admission refuse, so every call of that task takes the ordinary entry).  Each
 * scenario first WARMS the identity calls (repeated raw calls: with the table on, hits), changes Linux state through an ordinary syscall, and requires the
 * very next call to show the change.  Scenarios: baseline, fork, threads, per-thread credentials, setters, reparent (parent exit, no notification to the
 * child), user namespace (unmapped, overflowuid/overflowgid sysctl mutation, mapped), pid namespace (PPID 0), seccomp (errno, TSYNC onto a running
 * thread), ptrace (syscall stops and a changed result), signals (no lost delivery, SIGKILL liveness), accounting (utime+stime of a getpid spinner against
 * a seccomp-forced ordinary spinner), nonleader exec.  A scenario that cannot run reports "skipped" with its errno: never a pass.
 * `bench HZ ITER`: raw-call p50/p99 (TSC bracketed, floor reported) for getpid/getppid/getuid in a tight loop and with an ordinary syscall between calls.
 *
 * Usage: ident_probe eq | bench HZ ITER | after-exec PID      Output: one JSON object per line, "fixture":"ident_probe"; "ok":false fails the run.
 */

static const int NR[7] = { 39, 186, 110, 102, 107, 104, 108 };
static const char *const NAME[7] = { "getpid", "gettid", "getppid", "getuid", "geteuid", "getgid", "getegid" };

static long sc(long n, long a, long b, long c)
{
    long r;

    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}

static long sc0(int i) { return sc(NR[i], 0, 0, 0); }

static uint64_t tsc(void)
{
    unsigned lo, hi;

    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int g_ok = 1, g_skipped;
static char g_self[256];

static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...)
{
    char buf[1536];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)!write(1, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}

static void fail(const char *label, const char *detail)
{
    g_ok = 0;
    emit("{\"fixture\":\"ident_probe\",\"event\":\"fail\",\"label\":\"%s\",\"ok\":false,\"detail\":\"%s\"}\n", label, detail);
}

static void result(const char *label, int ok, const char *extra)
{
    if (!ok)
        g_ok = 0;
    emit("{\"fixture\":\"ident_probe\",\"event\":\"scenario\",\"label\":\"%s\",\"ok\":%s%s%s}\n", label, ok ? "true" : "false", extra ? "," : "", extra ? extra : "");
}

static void skipped(const char *label, int err)
{
    g_skipped++;
    emit("{\"fixture\":\"ident_probe\",\"event\":\"scenario\",\"label\":\"%s\",\"ok\":true,\"skipped\":true,\"errno\":%d}\n", label, err);
}

/* ---- truth through the ordinary path ---- */
struct truth {
    long tgid, pid, ppid, uid, euid, gid, egid;
    int valid;
};

static int read_truth(struct truth *t)
{
    char buf[4096], *p;
    int fd = open("/proc/thread-self/status", O_RDONLY);
    ssize_t n;

    memset(t, 0, sizeof(*t));
    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    t->tgid = t->pid = t->ppid = -1;
    if ((p = strstr(buf, "\nTgid:")) != NULL) t->tgid = strtol(p + 6, NULL, 10);
    if ((p = strstr(buf, "\nPid:")) != NULL) t->pid = strtol(p + 5, NULL, 10);
    if ((p = strstr(buf, "\nPPid:")) != NULL) t->ppid = strtol(p + 6, NULL, 10);
    if ((p = strstr(buf, "\nUid:")) != NULL) { char *e; t->uid = strtol(p + 5, &e, 10); t->euid = strtol(e, NULL, 10); }
    if ((p = strstr(buf, "\nGid:")) != NULL) { char *e; t->gid = strtol(p + 5, &e, 10); t->egid = strtol(e, NULL, 10); }
    t->valid = 1;
    return 0;
}

static void truth_vec(const struct truth *t, long w[7])
{
    w[0] = t->tgid; w[1] = t->pid; w[2] = t->ppid; w[3] = t->uid; w[4] = t->euid; w[5] = t->gid; w[6] = t->egid;
}

static void snap7(long v[7])
{
    int i;

    for (i = 0; i < 7; i++)
        v[i] = sc0(i);
}

/* repeated raw calls: the first of a run after an ordinary entry is refused (stale), the rest are hits when the table is on */
static void warm(void)
{
    int i, k;

    for (k = 0; k < 16; k++)
        for (i = 0; i < 7; i++)
            (void)sc0(i);
}

static int same7(const long a[7], const long b[7])
{
    int i;

    for (i = 0; i < 7; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static void vec_json(char *out, size_t n, const long v[7])
{
    snprintf(out, n, "[%ld,%ld,%ld,%ld,%ld,%ld,%ld]", v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
}

/* warm, read the truth, call again, compare (a hit after the truth read is a stale-snapshot test: the read made Linux run) */
static int check(const char *label)
{
    struct truth t;
    long w[7], a[7], b[7];
    char ja[128], jw[128], extra[400];
    int ok;

    warm();
    if (read_truth(&t) != 0) {
        result(label, 0, "\"detail\":\"truth unreadable\"");
        return 0;
    }
    truth_vec(&t, w);
    snap7(a);
    snap7(b);
    warm();
    ok = same7(a, w) && same7(b, w);
    vec_json(ja, sizeof(ja), a);
    vec_json(jw, sizeof(jw), w);
    snprintf(extra, sizeof(extra), "\"got\":%s,\"want\":%s", ja, jw);
    result(label, ok, extra);
    return ok;
}

static int install_seccomp(const struct sock_filter *prog, unsigned len, unsigned flags)
{
    struct sock_fprog fp = { (unsigned short)len, (struct sock_filter *)prog };

    (void)prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    return (int)syscall(317 /* seccomp */, 1 /* SECCOMP_SET_MODE_FILTER */, flags, &fp);
}

static void allow_all(void)
{
    struct sock_filter f[1] = { BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };

    (void)install_seccomp(f, 1, 0);
}

/* every raw call of this task now takes the ordinary Linux entry */
static void force_slow(void) { allow_all(); }

/* fast values (warm) against the same task's ordinary values after an allow-all seccomp filter */
static int check_fast_slow(const char *label)
{
    long fast[7], slow[7];
    char jf[128], js[128], extra[400];
    int ok;

    warm();
    snap7(fast);
    force_slow();
    snap7(slow);
    ok = same7(fast, slow);
    vec_json(jf, sizeof(jf), fast);
    vec_json(js, sizeof(js), slow);
    snprintf(extra, sizeof(extra), "\"fast\":%s,\"slow\":%s", jf, js);
    result(label, ok, extra);
    return ok;
}

static int wait_ok(pid_t c, const char *label)
{
    int st = 0;

    if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        char extra[100];

        snprintf(extra, sizeof(extra), "\"detail\":\"child status 0x%x\"", st);
        result(label, 0, extra);
        return 0;
    }
    return 1;
}

static void nap_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

    nanosleep(&ts, NULL);
}

/* ---- scenarios ---- */
static void sc_baseline(void)
{
    int i, ok = 1;

    for (i = 0; i < 60; i++)
        ok &= check("baseline");
    (void)ok;
}

static void sc_fork(void)
{
    long parent = sc0(0);
    pid_t c = fork();

    if (c == 0) {
        long me;

        warm();
        me = sc0(0);
        if (!check("fork-child") || me == parent || sc0(2) != parent || sc0(1) != me)
            _exit(1);
        _exit(0);
    }
    if (wait_ok(c, "fork-child-exit") && check("fork-parent-after"))
        result("fork", 1, NULL);
}

static volatile int t_state;
static long t_main_pid;

static void *thr_fn(void *arg)
{
    (void)arg;
    warm();
    if (!check("thread") || sc0(1) == sc0(0) || sc0(0) != t_main_pid)
        t_state = -1;
    else
        t_state = 1;
    return NULL;
}

static void sc_threads(void)
{
    pthread_t th;

    t_main_pid = sc0(0);
    warm();
    if (pthread_create(&th, NULL, thr_fn, NULL)) {
        skipped("threads", errno);
        return;
    }
    pthread_join(th, NULL);
    result("threads", t_state == 1 && sc0(1) == t_main_pid && check("thread-main-after"), NULL);
}

/* raw setters change only the calling thread: another warm thread keeps its credentials, the caller sees the new ones at once */
static volatile int cr_phase;

static void *cr_thread(void *arg)
{
    (void)arg;
    warm();
    cr_phase = 1;
    while (cr_phase < 2)
        sched_yield();
    if (sc(117, 1234, 1234, 1234) != 0 || sc0(3) != 1234 || sc0(4) != 1234 || !check("cred-thread-new"))      /* setresuid */
        cr_phase = -1;
    else
        cr_phase = 3;
    while (cr_phase == 3)
        sched_yield();
    return NULL;
}

static void sc_percred(void)
{
    pid_t c = fork();

    if (c == 0) {
        pthread_t th;
        long old = sc0(3);
        int ok;

        warm();
        if (pthread_create(&th, NULL, cr_thread, NULL))
            _exit(2);
        while (cr_phase < 1)
            sched_yield();
        cr_phase = 2;
        while (cr_phase == 2)
            sched_yield();
        ok = cr_phase == 3 && sc0(3) == old && sc0(4) == old && check("cred-main-unchanged");
        cr_phase = 4;
        pthread_join(th, NULL);
        _exit(ok ? 0 : 1);
    }
    if (wait_ok(c, "percred-exit"))
        result("percred", 1, NULL);
}

static int expect_ids(const char *label, long u, long eu, long g, long eg)
{
    long v[7];
    char extra[200];
    int ok;

    snap7(v);                                           /* the very first calls after the setter */
    ok = v[3] == u && v[4] == eu && v[5] == g && v[6] == eg;
    snprintf(extra, sizeof(extra), "\"got\":[%ld,%ld,%ld,%ld],\"want\":[%ld,%ld,%ld,%ld]", v[3], v[4], v[5], v[6], u, eu, g, eg);
    result(label, ok, extra);
    return ok & check(label);
}

static void sc_setters(void)
{
    pid_t c = fork();

    if (c == 0) {
        int ok = 1;

        warm(); ok &= check("setters-pre");
        warm(); ok &= sc(119, 2000, 2001, 2002) == 0;              /* setresgid */
        ok &= expect_ids("setresgid", 0, 0, 2000, 2001);
        warm(); ok &= sc(106, 2001, 0, 0) == 0;                    /* setgid (root: sets all three) */
        ok &= expect_ids("setgid", 0, 0, 2001, 2001);
        warm(); ok &= sc(117, 1000, 1001, 1002) == 0;              /* setresuid */
        ok &= expect_ids("setresuid", 1000, 1001, 2001, 2001);
        warm(); ok &= sc(113, 1001, 1002, 0) == 0;                 /* setreuid */
        ok &= expect_ids("setreuid", 1001, 1002, 2001, 2001);
        _exit(ok ? 0 : 1);
    }
    if (wait_ok(c, "setters-exit"))
        result("setters", 1, NULL);
}

/* the parent exits without telling the child: its getppid must change (reparent runs in the parent's Linux entry, not the child's) */
static void sc_reparent(void)
{
    int to_c[2], from_c[2], rdy[2];
    pid_t p;
    char b = 0;

    if (pipe(to_c) || pipe(from_c) || pipe(rdy)) {
        skipped("reparent", errno);
        return;
    }
    p = fork();
    if (p == 0) {                                       /* P */
        pid_t c = fork();

        if (c == 0) {                                   /* C */
            long p0;
            int i, ok = 0;
            struct truth t;

            warm();
            p0 = sc0(2);
            (void)!write(rdy[1], "r", 1);
            (void)!read(to_c[0], &b, 1);                /* P exits right after this byte; keep calling */
            for (i = 0; i < 5000; i++) {
                long v = sc0(2);

                if (v != p0) {
                    ok = read_truth(&t) == 0 && t.ppid == v && sc0(2) == v;
                    break;
                }
                nap_ms(1);
            }
            b = (char)(ok ? 'y' : 'n');
            (void)!write(from_c[1], &b, 1);
            _exit(0);
        }
        (void)!read(rdy[0], &b, 1);
        (void)!write(to_c[1], "g", 1);
        _exit(0);                                       /* orphaning C */
    }
    waitpid(p, NULL, 0);
    if (read(from_c[0], &b, 1) == 1)
        result("reparent", b == 'y', NULL);
    else
        result("reparent", 0, "\"detail\":\"no answer\"");
}

static int sysctl_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = write(fd, val, strlen(val));
    close(fd);
    return n > 0 ? 0 : -1;
}

static int poll_id(int idx, long want, int ms)
{
    int i;

    for (i = 0; i < ms; i++) {
        if (sc0(idx) == want)
            return 1;
        nap_ms(1);
    }
    return sc0(idx) == want;
}

static void sc_userns(void)
{
    int to_c[2], from_c[2];
    pid_t c;
    char b = 0;

    if (pipe(to_c) || pipe(from_c)) {
        skipped("userns", errno);
        return;
    }
    c = fork();
    if (c == 0) {
        struct truth t;
        int ok = 1;
        char x;

        if (unshare(CLONE_NEWUSER) != 0) {
            x = 's';
            (void)!write(from_c[1], &x, 1);
            _exit(0);
        }
        x = 'r';
        (void)!write(from_c[1], &x, 1);
        warm();
        ok &= read_truth(&t) == 0 && t.uid == sc0(3) && t.euid == sc0(4) && t.gid == sc0(5) && t.egid == sc0(6);
        ok &= check("userns-unmapped");
        (void)!write(from_c[1], "w", 1);                /* parent: change overflowuid/overflowgid */
        (void)!read(to_c[0], &x, 1);
        ok &= poll_id(3, 65533, 5000) && poll_id(5, 65532, 5000) && check("userns-overflow-changed");
        (void)!write(from_c[1], "w", 1);                /* parent: restore */
        (void)!read(to_c[0], &x, 1);
        ok &= poll_id(3, 65534, 5000) && poll_id(5, 65534, 5000) && check("userns-overflow-restored");
        {
            int fd = open("/proc/self/uid_map", O_WRONLY);
            int gd;

            ok &= fd >= 0 && write(fd, "0 0 1\n", 6) == 6;
            if (fd >= 0) close(fd);
            gd = open("/proc/self/setgroups", O_WRONLY);
            if (gd >= 0) { (void)!write(gd, "deny", 4); close(gd); }
            gd = open("/proc/self/gid_map", O_WRONLY);
            ok &= gd >= 0 && write(gd, "0 0 1\n", 6) == 6;
            if (gd >= 0) close(gd);
        }
        ok &= expect_ids("userns-mapped", 0, 0, 0, 0);
        _exit(ok ? 0 : 1);
    }
    if (read(from_c[0], &b, 1) != 1 || b == 's') {
        waitpid(c, NULL, 0);
        skipped("userns", EPERM);
        return;
    }
    (void)!read(from_c[0], &b, 1);
    if (sysctl_write("/proc/sys/kernel/overflowuid", "65533") || sysctl_write("/proc/sys/kernel/overflowgid", "65532")) {
        int e = errno;

        kill(c, SIGKILL);
        waitpid(c, NULL, 0);
        errno = e;
        skipped("userns-overflow-sysctl", errno);
        return;
    }
    (void)!write(to_c[1], "g", 1);
    (void)!read(from_c[0], &b, 1);
    (void)sysctl_write("/proc/sys/kernel/overflowuid", "65534");
    (void)sysctl_write("/proc/sys/kernel/overflowgid", "65534");
    (void)!write(to_c[1], "g", 1);
    if (wait_ok(c, "userns-exit"))
        result("userns", 1, NULL);
}

static void sc_pidns(void)
{
    pid_t c = fork();

    if (c == 0) {
        pid_t g;
        int st = 0;

        if (unshare(CLONE_NEWPID) != 0)
            _exit(77);
        g = fork();
        if (g == 0) {
            long v[7];
            int ok;

            warm();
            snap7(v);
            ok = v[0] == 1 && v[1] == 1 && v[2] == 0;     /* the namespace's init; its parent is outside the namespace: PPID 0 is a real answer */
            ok &= check_fast_slow("pidns-fast-vs-slow");
            _exit(ok ? 0 : 1);
        }
        waitpid(g, &st, 0);
        _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 1);
    }
    {
        int st = 0;

        waitpid(c, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 77)
            skipped("pidns", EPERM);
        else
            result("pidns", WIFEXITED(st) && WEXITSTATUS(st) == 0, NULL);
    }
}

static volatile int ts_phase;

static void *ts_thread(void *arg)
{
    (void)arg;
    warm();
    ts_phase = 1;
    while (ts_phase < 2)
        warm();
    {
        int i;

        for (i = 0; i < 3000; i++) {
            if (sc0(0) == -EPERM) {
                ts_phase = 3;
                return NULL;
            }
            nap_ms(1);
        }
    }
    ts_phase = -1;
    return NULL;
}

static void sc_seccomp(void)
{
    pid_t c = fork();

    if (c == 0) {
        struct sock_filter f[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),                                         /* seccomp_data.nr */
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 39, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 102, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        };
        struct sock_fprog fp = { sizeof(f) / sizeof(f[0]), f };
        pthread_t th;
        int ok = 1;

        /* TSYNC onto a running warm thread: its next getpid must be refused by the policy */
        if (pthread_create(&th, NULL, ts_thread, NULL))
            _exit(2);
        while (ts_phase < 1)
            sched_yield();
        (void)prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        if (syscall(317, 1 /* SECCOMP_SET_MODE_FILTER */, 1 /* SECCOMP_FILTER_FLAG_TSYNC */, &fp) != 0) {
            skipped("seccomp-tsync", errno);
            ts_phase = 2;
            pthread_join(th, NULL);
            _exit(0);
        }
        ts_phase = 2;
        pthread_join(th, NULL);
        result("seccomp-tsync-thread-sees-policy", ts_phase == 3, NULL);
        ok &= ts_phase == 3;
        ok &= sc0(0) == -EPERM && sc0(3) == -EPERM;                        /* the installer too */
        {
            long ppid = sc0(2);

            ok &= ppid > 0 && sc0(2) == ppid;                             /* allowed numbers still answer (ordinary path now) */
        }
        result("seccomp-errno", ok, NULL);
        _exit(ok ? 0 : 1);
    }
    wait_ok(c, "seccomp-exit");
}

static void sc_ptrace(void)
{
    pid_t c = fork();

    if (c == 0) {
        long v[3];

        warm();
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0)
            _exit(2);
        raise(SIGSTOP);
        v[0] = sc0(0); v[1] = sc0(0); v[2] = sc0(0);
        _exit(v[1] == 4242 && v[0] > 0 && v[0] != 4242 && v[2] == v[0] ? 0 : 1);
    }
    {
        int st = 0, stops = 0, nth = 0, ok = 1;

        waitpid(c, &st, 0);
        if (!WIFSTOPPED(st)) {
            skipped("ptrace", errno);
            return;
        }
        for (;;) {
            struct user_regs_struct r;

            if (ptrace(PTRACE_SYSCALL, c, 0, 0) != 0)
                break;
            if (waitpid(c, &st, 0) != c || !WIFSTOPPED(st))
                break;
            if (ptrace(PTRACE_GETREGS, c, 0, &r) != 0)
                break;
            if (r.orig_rax == 39) {
                stops++;
                if ((stops & 1) == 0) {                 /* exit stop of the nth getpid */
                    nth++;
                    if (nth == 2) {
                        r.rax = 4242;
                        ok &= ptrace(PTRACE_SETREGS, c, 0, &r) == 0;
                    }
                }
            }
        }
        {
            char extra[100];

            snprintf(extra, sizeof(extra), "\"syscall_stops\":%d", stops);
            ok &= stops == 6 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
            result("ptrace", ok, extra);
        }
    }
}

static volatile unsigned long g_sig_count;
static void on_usr1(int s) { (void)s; g_sig_count++; }

static void sc_signals(void)
{
    enum { N = 800 };
    int p[2];
    pid_t c;

    if (pipe(p)) {
        skipped("signals", errno);
        return;
    }
    c = fork();
    if (c == 0) {
        struct sigaction sa;
        unsigned long iters = 0;
        int ok;
        char extra[120];

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_usr1;
        sa.sa_flags = SA_RESTART;
        sigaction(SIGUSR1, &sa, NULL);
        warm();
        (void)!write(p[1], "r", 1);
        while (g_sig_count < N && iters < 400000000ul) {
            (void)sc0(0);
            iters++;
        }
        ok = g_sig_count == N && iters > 10ul * N;
        snprintf(extra, sizeof(extra), "\"delivered\":%lu,\"sent\":%d,\"iterations\":%lu", g_sig_count, (int)N, iters);
        result("signals", ok, extra);
        _exit(ok ? 0 : 1);
    }
    {
        char b;
        int i;

        (void)!read(p[0], &b, 1);
        for (i = 0; i < N; i++) {
            kill(c, SIGUSR1);
            nap_ms(3);                                  /* slower than the handler: every signal is a separate delivery */
        }
        wait_ok(c, "signals-exit");
    }
    c = fork();
    if (c == 0) {
        warm();
        for (;;)
            (void)sc0(0);
    }
    nap_ms(300);
    kill(c, SIGKILL);
    {
        int st = 0, i, done = 0;

        for (i = 0; i < 5000 && !done; i++) {
            done = waitpid(c, &st, WNOHANG) == c;
            if (!done)
                nap_ms(1);
        }
        result("sigkill-spinner", done && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, NULL);
    }
}

static long cpu_ticks(pid_t pid)
{
    char path[64], buf[1024], *p;
    int fd;
    ssize_t n;
    long ut, st;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    p = strrchr(buf, ')');
    if (!p)
        return -1;
    /* fields after the comm: state(3) ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime(14) stime(15) */
    {
        int f = 3;

        p += 2;
        while (f < 14 && *p) {
            if (*p == ' ')
                f++;
            p++;
        }
        ut = strtol(p, &p, 10);
        st = strtol(p, NULL, 10);
    }
    return ut + st;
}

static void sc_accounting(void)
{
    pid_t kid[2];
    int go[2][2], k;
    long tk[2] = { 0, 0 };

    for (k = 0; k < 2; k++) {
        if (pipe(go[k])) {
            skipped("accounting", errno);
            return;
        }
        kid[k] = fork();
        if (kid[k] == 0) {
            struct timespec a, b;
            char x;

            if (k == 1)
                force_slow();                           /* the reference: the same spinner on the ordinary path */
            warm();
            clock_gettime(CLOCK_MONOTONIC, &a);
            do {
                int i;

                for (i = 0; i < 2000; i++)
                    (void)sc0(0);
                clock_gettime(CLOCK_MONOTONIC, &b);
            } while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 3000);
            (void)!read(go[k][0], &x, 1);               /* alive and idle while the parent samples */
            _exit(0);
        }
    }
    nap_ms(3800);
    for (k = 0; k < 2; k++)
        tk[k] = cpu_ticks(kid[k]);
    for (k = 0; k < 2; k++) {
        (void)!write(go[k][1], "x", 1);
        waitpid(kid[k], NULL, 0);
    }
    {
        char extra[200];
        double ratio = tk[1] > 0 ? (double)tk[0] / (double)tk[1] : 0.0;
        int ok = tk[0] >= 100 && tk[1] >= 100 && ratio >= 0.6 && ratio <= 1.5;

        snprintf(extra, sizeof(extra), "\"fast_ticks\":%ld,\"slow_ticks\":%ld,\"ratio_x1000\":%d", tk[0], tk[1], (int)(ratio * 1000));
        result("accounting", ok, extra);
    }
}

static void *exec_thread(void *arg)
{
    char pid[24];
    char *av[] = { g_self, (char *)"after-exec", pid, NULL };

    (void)arg;
    snprintf(pid, sizeof(pid), "%ld", sc0(0));
    execv(g_self, av);
    return NULL;
}

static void sc_exec(void)
{
    pid_t c = fork();

    if (c == 0) {
        pthread_t th;

        warm();
        if (pthread_create(&th, NULL, exec_thread, NULL))
            _exit(2);
        for (;;)
            nap_ms(1000);
    }
    if (wait_ok(c, "exec-nonleader"))
        result("exec-nonleader", 1, NULL);
}

static int after_exec(long old_pid)
{
    long tid, pid;

    warm();
    pid = sc0(0);
    tid = sc0(1);
    return !(pid == old_pid && tid == pid && check("after-exec")) ? 1 : 0;
}

/* ---- bench ---- */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return x < y ? -1 : x > y;
}

static void bench(uint64_t hz, unsigned iters)
{
    static uint64_t floor_s[10001];
    uint64_t *s = malloc(iters * sizeof(uint64_t));
    unsigned i, m, c;
    uint64_t f50;
    int devnull = open("/dev/null", O_WRONLY);
    static const int which[3] = { 0, 2, 3 };           /* getpid, getppid, getuid */

    if (!s || devnull < 0) {
        fail("bench-setup", "malloc/open");
        return;
    }
    for (i = 0; i < 10001; i++) {
        uint64_t t0 = tsc();

        floor_s[i] = tsc() - t0;
    }
    qsort(floor_s, 10001, sizeof(uint64_t), cmp_u64);
    f50 = floor_s[5000];
    for (m = 0; m < 2; m++) {                          /* 0: tight loop; 1: an ordinary syscall (write to /dev/null) between every two calls */
        for (c = 0; c < 3; c++) {
            int idx = which[c];
            uint64_t p50, p99;

            for (i = 0; i < 3000; i++)
                (void)sc0(idx);
            for (i = 0; i < iters; i++) {
                uint64_t t0, t1;

                if (m)
                    (void)!write(devnull, "x", 1);
                t0 = tsc();
                (void)sc0(idx);
                t1 = tsc();
                s[i] = t1 - t0;
            }
            qsort(s, iters, sizeof(uint64_t), cmp_u64);
            p50 = s[iters / 2];
            p99 = s[iters * 99 / 100];
            emit("{\"fixture\":\"ident_probe\",\"event\":\"latency\",\"call\":\"%s\",\"mode\":\"%s\",\"iterations\":%u,\"p50_tsc\":%llu,\"p99_tsc\":%llu,"
                 "\"floor_p50_tsc\":%llu,\"p50_ns\":%llu,\"p99_ns\":%llu,\"ok\":true}\n",
                 NAME[idx], m ? "after-ordinary-syscall" : "tight", iters, (unsigned long long)p50, (unsigned long long)p99, (unsigned long long)f50,
                 (unsigned long long)(p50 * 1000000000ull / hz), (unsigned long long)(p99 * 1000000000ull / hz));
        }
    }
    free(s);
}

int main(int argc, char **argv)
{
    ssize_t n = readlink("/proc/self/exe", g_self, sizeof(g_self) - 1);

    if (n > 0)
        g_self[n] = 0;
    else
        strcpy(g_self, argv[0]);
    if (argc >= 3 && !strcmp(argv[1], "after-exec"))
        return after_exec(strtol(argv[2], NULL, 10));
    if (argc >= 4 && !strcmp(argv[1], "bench")) {
        uint64_t hz = strtoull(argv[2], NULL, 10);

        if (!hz) {
            fail("bench-hz", "tsc frequency argument");
            return 2;
        }
        bench(hz, (unsigned)strtoul(argv[3], NULL, 10));
        emit("{\"fixture\":\"ident_probe\",\"event\":\"done\",\"ok\":%s}\n", g_ok ? "true" : "false");
        return g_ok ? 0 : 1;
    }
    emit("{\"fixture\":\"ident_probe\",\"event\":\"ready\",\"pid\":%ld,\"uid\":%ld}\n", sc0(0), sc0(3));
    sc_baseline();
    sc_fork();
    sc_threads();
    sc_percred();
    sc_setters();
    sc_reparent();
    sc_userns();
    sc_pidns();
    sc_seccomp();
    sc_ptrace();
    sc_signals();
    sc_exec();
    sc_accounting();
    emit("{\"fixture\":\"ident_probe\",\"event\":\"done\",\"ok\":%s,\"skipped\":%d}\n", g_ok ? "true" : "false", g_skipped);
    return g_ok ? 0 : 1;
}
