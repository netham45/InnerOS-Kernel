/*
 * sig_relay.c - the Go runtime's "dump every thread on SIGQUIT" relay (Go TestCrashDumpsAllThreads), reduced to its signal behaviour.
 *
 * N threads spin in user code (the test program's `for j := 0; j < 0x7fffffff; j++ {}` loops, one per thread), plus idle threads blocked in futex waits (Go's parked Ms) and a
 * "sysmon" thread that mostly sleeps.  The process is sent ONE process-directed SIGQUIT.  The handler (sa_mask = every signal, so a thread that has handled it blocks it) records
 * its thread, then re-sends SIGQUIT to the PROCESS (kill(getpid())) while fewer than all threads have handled it, exactly as Go does: the kernel must hand each relay to a thread that has
 * not seen it yet.  Every thread must handle SIGQUIT once, so `handled` must reach spinners + idle + sysmon within a few seconds.
 * Optionally (-p) a SIGURG storm (tgkill to the spinners, the Go async-preemption signal) runs concurrently, as in a real Go program.
 *
 *   usage: sig_relay [spinners=4] [idle=2] [-p] [-t seconds=6]      exit 0 = every thread handled the relay
 *   cc -O2 -pthread -o sig_relay sig_relay.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAXT 64
static pthread_t th[MAXT];
static int nth, ntot;
static volatile int handled, stop;
static volatile pid_t seen[MAXT];
static volatile uint32_t park;
static volatile int urg_hits;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void on_quit(int sig)
{
    pid_t tid = (pid_t)syscall(SYS_gettid);
    int i, n = __atomic_fetch_add(&handled, 1, __ATOMIC_ACQ_REL);

    (void)sig;
    if (n < MAXT) seen[n] = tid;
    if (n + 1 < ntot)
        kill(getpid(), SIGQUIT);                       /* relay: the next thread that has not blocked SIGQUIT must get it */
    for (i = 0; i < 6000 && !stop; i++) usleep(1000);  /* like Go: stay in the handler (SIGQUIT stays blocked) */
}
static void on_urg(int sig) { (void)sig; __atomic_add_fetch(&urg_hits, 1, __ATOMIC_RELAXED); }

static void *spinner(void *a) { (void)a; volatile unsigned long x = 0; while (!stop) x++; return NULL; }
static void *idler(void *a)
{
    (void)a;
    while (!stop) syscall(SYS_futex, &park, FUTEX_WAIT, 0, NULL, NULL, 0);
    return NULL;
}
static void *sysmon(void *a)
{
    (void)a;
    while (!stop) usleep(20000);
    return NULL;
}

int main(int argc, char **argv)
{
    int spin = 4, idle = 2, preempt = 0, i, k = 0;
    double secs = 6, t0;
    struct sigaction sa;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p")) preempt = 1;
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) secs = atof(argv[++i]);
        else if (k == 0) { spin = atoi(argv[i]); k++; }
        else idle = atoi(argv[i]);
    }
    memset(&sa, 0, sizeof sa);
    sigfillset(&sa.sa_mask);
    sa.sa_handler = on_quit;
    sigaction(SIGQUIT, &sa, NULL);
    sa.sa_handler = on_urg;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGURG, &sa, NULL);
    for (i = 0; i < spin; i++) pthread_create(&th[nth++], NULL, spinner, NULL);
    for (i = 0; i < idle; i++) pthread_create(&th[nth++], NULL, idler, NULL);
    pthread_create(&th[nth++], NULL, sysmon, NULL);
    ntot = nth;
    { sigset_t m; sigemptyset(&m); sigaddset(&m, SIGQUIT); pthread_sigmask(SIG_BLOCK, &m, NULL); }   /* main only watches */
    usleep(300000);
    t0 = now();
    kill(getpid(), SIGQUIT);
    while (now() - t0 < secs && handled < ntot) {
        if (preempt) for (i = 0; i < spin; i++) pthread_kill(th[i], SIGURG);
        usleep(2000);
    }
    printf("%d of %d threads handled the relayed SIGQUIT within %.1f s (spinners %d, idle %d, sysmon 1)%s\n", handled, ntot, now() - t0, spin, idle,
           preempt ? ", with a SIGURG preemption storm" : "");
    printf("sig_relay: %s\n", handled >= ntot ? "ok" : "FAIL");
    fflush(stdout);
    stop = 1;
    park = 1; syscall(SYS_futex, &park, FUTEX_WAKE, 100, NULL, NULL, 0);
    _exit(handled >= ntot ? 0 : 1);
}
