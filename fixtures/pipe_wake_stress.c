/* Hunts for a writev() to a full pipe returning short (Wine 'partial write 65536'): the writer thread blocks every signal and writev()s 256 KiB at a time
 * to a pipe a slow reader drains; every call must return the full size.  Chaos around it (each in its own thread/process, all on at once):
 *   tgkill  every blocked signal (1..64 except KILL/STOP) straight at the writer at ~10-50 kHz
 *   group   kill(getpid(), sig) storms to the process (an unblocked helper thread takes them)
 *   stopcont a SIGSTOP / SIGCONT pair on the whole process from a forked process every few ms (group stop / jobctl / prepare_signal paths)
 *   children fork()+_exit() churn (SIGCHLD to the blocked writer's process, exit notification wakes)
 *   exitgroup  short-lived threads that start and exit
 * usage: pipe_wake_stress [seconds=20] [-m chaos mask: bit0 tgkill, 1 group, 2 stopcont, 3 children, 4 exitgroup; default 27: no stopcont, a real group stop legitimately gives a short write on native Linux too]   prints PIPE_WAKE_RESULT PASS|FAIL short=N writes=N
 * build: gcc -O2 -pthread -o pipe_wake_stress pipe_wake_stress.c */
#define _GNU_SOURCE
#include <errno.h>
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

static volatile int stop;
static volatile pid_t wtid;
static int pfd[2];
static unsigned long writes, shorts, last_short;
static int mask = 27;

static void noop(int s) { (void)s; }

static void nap(unsigned us)
{
    struct timespec ts = { 0, (long)us * 1000 };
    nanosleep(&ts, NULL);
}

static void *writer(void *a)
{
    sigset_t all;
    static char buf[262144];
    struct iovec v[2] = { { buf, 100000 }, { buf + 100000, 162144 } };
    (void)a;
    wtid = (pid_t)syscall(SYS_gettid);
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!stop) {
        ssize_t n = writev(pfd[1], v, 2);
        writes++;
        if (n != 262144 && !stop) { shorts++; last_short = (unsigned long)n; if (n < 0 && errno != EINTR) break; }
    }
    return NULL;
}

static void *reader(void *a)
{
    static char buf[65536];
    sigset_t all;
    (void)a;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);                 /* the reader must not be starved by the signal storms */
    while (!stop) {
        ssize_t n = read(pfd[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (writes & 1) nap(30);
    }
    return NULL;
}

static void *tgkiller(void *a)
{
    unsigned r = 1;
    (void)a;
    while (!stop) {
        int s = 1 + (int)((r = r * 1103515245u + 12345u) >> 8) % 64;
        if (s == SIGKILL || s == SIGSTOP || s == SIGCONT || s == SIGTSTP || s == SIGTTIN || s == SIGTTOU || s == 32 || s == 33) continue;
        if (wtid) syscall(SYS_tgkill, getpid(), wtid, s);
        if ((r & 15) == 0) nap(20);
    }
    return NULL;
}

static void *group_storm(void *a)
{
    (void)a;
    while (!stop) { kill(getpid(), SIGUSR2); kill(getpid(), SIGUSR1); nap(500); }
    return NULL;
}

static void *short_thread(void *a) { (void)a; return NULL; }
static void *exiter(void *a)
{
    (void)a;
    while (!stop) { pthread_t t; if (pthread_create(&t, NULL, short_thread, NULL) == 0) pthread_join(t, NULL); nap(100); }
    return NULL;
}

static void *children(void *a)
{
    (void)a;
    while (!stop) {
        pid_t p = fork();
        if (p == 0) _exit(0);
        if (p > 0) waitpid(p, NULL, 0);
        nap(200);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = 20, i;
    pthread_t th[8];
    int n = 0;
    pid_t sc = 0, me = getpid();

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-m") && i + 1 < argc) mask = atoi(argv[++i]);
        else secs = atoi(argv[i]);
    }
    signal(SIGUSR1, noop); signal(SIGUSR2, noop); signal(SIGCHLD, noop);
    for (i = 1; i <= 64; i++) if (i != SIGKILL && i != SIGSTOP && i != 32 && i != 33 && i != SIGSEGV && i != SIGBUS && i != SIGFPE && i != SIGILL) signal(i, noop);
    if (pipe(pfd)) { perror("pipe"); return 2; }
    pthread_create(&th[n++], NULL, writer, NULL);
    pthread_create(&th[n++], NULL, reader, NULL);
    while (!wtid) nap(100);
    if (mask & 1) pthread_create(&th[n++], NULL, tgkiller, NULL);
    if (mask & 2) pthread_create(&th[n++], NULL, group_storm, NULL);
    if (mask & 8) pthread_create(&th[n++], NULL, children, NULL);
    if (mask & 16) pthread_create(&th[n++], NULL, exiter, NULL);
    if (mask & 4) {
        sc = fork();
        if (sc == 0) { while (1) { kill(me, SIGSTOP); nap(2000); kill(me, SIGCONT); nap(3000); } }
    }
    sleep(secs);
    stop = 1;
    if (sc > 0) { kill(sc, SIGKILL); waitpid(sc, NULL, 0); kill(me, SIGCONT); }
    fprintf(stderr, "writes=%lu short=%lu last_short=%lu\n", writes, shorts, last_short);
    printf("PIPE_WAKE_RESULT %s short=%lu writes=%lu\n", shorts ? "FAIL" : "PASS", shorts, writes);
    fflush(stdout);
    _exit(shorts != 0);
}
