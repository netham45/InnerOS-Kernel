/* /proc/lkl_sigstat contract (default off, memory only; kernel/arch/lkl/kernel/sigstat.c), run as root in the guest:
 *   off      the file starts "sigstat off" and has the "spurious ..." counter line (counters are readable while off)
 *   enable   `echo 1` turns it on and clears; `echo 0` turns it off and freezes the counters; `reset` clears; anything else is EINVAL
 *   storm    a writer thread with every signal blocked writev()s 256 KiB through a pipe to a slow reader while another thread tgkill()s it blockable signals:
 *            every write is full-size and the spurious-flag counters (spurious_wake, write_exit_spurious) stay 0, the ring is empty
 *   frozen   with the stats off the SIGCHLD count does not move while children are forked and reaped
 * usage: sigstat_probe [seconds=3]   prints SIGSTAT_PROBE PASS|FAIL
 * build: gcc -O2 -pthread -o sigstat_probe sigstat_probe.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROC "/proc/lkl_sigstat"
static int failures;
static volatile int stop;
static volatile pid_t wtid;
static int pfd[2];
static unsigned long writes, shorts;

static void check(const char *name, int ok, const char *what)
{
    printf("%-8s %-4s %s\n", name, ok ? "ok" : "FAIL", what);
    if (!ok) failures++;
}

static int put(const char *s)
{
    int fd = open(PROC, O_WRONLY), r;
    if (fd < 0) return -1;
    r = write(fd, s, strlen(s)) < 0 ? -errno : 0;
    close(fd);
    return r;
}

static char *get(void)
{
    static char buf[16384];
    int fd = open(PROC, O_RDONLY);
    ssize_t n;
    if (fd < 0) { buf[0] = 0; return buf; }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    buf[n < 0 ? 0 : n] = 0;
    return buf;
}

static long field(const char *text, const char *key)
{
    const char *p = strstr(text, key);
    return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static void noop(int s) { (void)s; }

static void *writer(void *a)
{
    static char buf[262144];
    struct iovec v[2] = { { buf, 100000 }, { buf + 100000, 162144 } };
    sigset_t all;
    (void)a;
    wtid = (pid_t)syscall(SYS_gettid);
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!stop) {
        ssize_t n = writev(pfd[1], v, 2);
        writes++;
        if (n != 262144 && !stop) shorts++;
    }
    return NULL;
}

static void *reader(void *a)
{
    static char buf[65536];
    sigset_t all;
    (void)a;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!stop) {
        ssize_t n = read(pfd[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
    }
    return NULL;
}

static void *killer(void *a)
{
    unsigned r = 1;
    (void)a;
    while (!stop) {
        int s = 1 + (int)((r = r * 1103515245u + 12345u) >> 8) % 64;
        if (s == SIGKILL || s == SIGSTOP || s == SIGCONT || s == SIGTSTP || s == SIGTTIN || s == SIGTTOU || s == 32 || s == 33) continue;
        if (wtid) syscall(SYS_tgkill, getpid(), wtid, s);
        if ((r & 15) == 0) { struct timespec ts = { 0, 20000 }; nanosleep(&ts, NULL); }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 3, i;
    char *t;
    pthread_t th[3];
    long before, after;

    if (access(PROC, R_OK) != 0) { printf("SIGSTAT_PROBE FAIL (no %s)\n", PROC); return 1; }
    put("0");
    t = get();
    check("off", strncmp(t, "sigstat off", 11) == 0 && strstr(t, "spurious spurious_wake=") && strstr(t, "write_exit_spurious="), "starts 'sigstat off' and has the spurious counter line");
    check("einval", put("bogus") == -EINVAL, "an unknown command is EINVAL");
    check("enable", put("1") == 0 && strncmp(get(), "sigstat on", 10) == 0, "echo 1 turns it on");

    for (i = 1; i <= 64; i++)
        if (i != SIGKILL && i != SIGSTOP && i != 32 && i != 33 && i != SIGSEGV && i != SIGBUS && i != SIGFPE && i != SIGILL) signal(i, noop);
    if (pipe(pfd)) { perror("pipe"); return 2; }
    pthread_create(&th[0], NULL, writer, NULL);
    pthread_create(&th[1], NULL, reader, NULL);
    while (!wtid) usleep(100);
    pthread_create(&th[2], NULL, killer, NULL);
    sleep(secs);
    stop = 1;
    pthread_join(th[2], NULL);
    t = get();
    check("storm", shorts == 0 && writes > 0, "every writev to the full pipe was full-size under a blocked-signal storm");
    check("zero", field(t, "spurious_wake=") == 0 && field(t, "write_exit_spurious=") == 0 && strstr(t, "ring kind=") == NULL,
          "no spurious TIF_SIGPENDING recorded (spurious_wake=0, write_exit_spurious=0, empty ring)");

    put("0");
    before = field(get(), "SIGCHLD count=");
    for (i = 0; i < 20; i++) { pid_t p = fork(); if (p == 0) _exit(0); waitpid(p, NULL, 0); }
    after = field(get(), "SIGCHLD count=");
    check("frozen", before == after, "counters do not move while off");
    check("reset", put("reset") == 0, "reset is accepted");
    printf("SIGSTAT_PROBE %s\n", failures ? "FAIL" : "PASS");
    fflush(stdout);
    _exit(failures != 0);
}
