/*
 * sig_latency_load.c - signal delivery latency to a CPU-bound thread under CPU oversubscription (portable POSIX: Linux, FreeBSD, and the LKL guest).
 *
 * The Wine NtSuspendThread / APC pattern: a thread spins in user code; another thread sends it SIGUSR1; its handler answers on a pipe; the sender measures the round trip.
 * With `stressors` process pairs ping-ponging over pipes (interactive, short bursts) and `busy` CPU-bound processes competing for the CPUs, a scheduler that ranks interactive
 * threads above CPU-bound ones delays the spinner for as long as the interactive load lasts (FreeBSD ULE), where a fair scheduler (Linux CFS) delays it by a few ms.
 *
 *   usage: sig_latency_load [stressors=6] [busy=4] [samples=3000] [max_seconds=60]
 *   prints one line: latency p50/p90/p99/max in us, samples taken, and how many round trips took > 20 ms / > 100 ms / > 1 s.
 *   cc -O2 -pthread -o sig_latency_load sig_latency_load.c
 */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int rp[2];
static volatile int run = 1;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void handler(int s) { (void)s; if (write(rp[1], "s", 1) != 1) run = 0; }
static void *spinner(void *a) { (void)a; volatile unsigned long x = 0; while (run) x++; return NULL; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

static void stress_pair(int dur)
{
    int ab[2], ba[2];
    pid_t c;
    double end = now() + dur;
    char b;

    if (pipe(ab) || pipe(ba)) _exit(1);
    c = fork();
    if (c == 0) {
        alarm(dur + 2);                                   /* never outlive the run: this child holds both ends of its own pipe, so it would not see EOF */
        while (now() < end) { if (read(ab[0], &b, 1) != 1) break; if (write(ba[1], "y", 1) != 1) break; }
        _exit(0);
    }
    while (now() < end) { if (write(ab[1], "x", 1) != 1) break; if (read(ba[0], &b, 1) != 1) break; }
    close(ab[1]);
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    _exit(0);
}

int main(int argc, char **argv)
{
    int stress = argc > 1 ? atoi(argv[1]) : 6, busy = argc > 2 ? atoi(argv[2]) : 4, samples = argc > 3 ? atoi(argv[3]) : 3000, maxs = argc > 4 ? atoi(argv[4]) : 60;
    int i, n = 0, over20 = 0, over100 = 0, over1000 = 0;
    pid_t kids[64];
    int nk = 0;
    double *lat = malloc(sizeof(double) * samples), t0;
    struct sigaction sa;
    pthread_t t;

    fflush(stdout);
    for (i = 0; i < stress && nk < 60; i++) { pid_t p = fork(); if (p == 0) { close(1); close(2); stress_pair(maxs + 5); } kids[nk++] = p; }
    for (i = 0; i < busy && nk < 60; i++) { pid_t p = fork(); if (p == 0) { close(1); close(2); double e = now() + maxs + 5; volatile unsigned long x = 0; while (now() < e) for (int k = 0; k < 100000; k++) x++; _exit(0); } kids[nk++] = p; }
    if (pipe(rp)) return 1;
    memset(&sa, 0, sizeof sa); sa.sa_handler = handler; sigaction(SIGUSR1, &sa, NULL);
    pthread_create(&t, NULL, spinner, NULL);
    usleep(300000);
    t0 = now();
    while (n < samples && now() - t0 < maxs) {
        double a = now(), d;
        struct pollfd pf = { rp[0], POLLIN, 0 };
        char b;
        pthread_kill(t, SIGUSR1);
        if (poll(&pf, 1, 10000) <= 0) { printf("no handler reply for 10 s at sample %d\n", n); break; }
        if (read(rp[0], &b, 1) != 1) break;
        d = now() - a;
        lat[n++] = d;
        if (d > 0.020) over20++;
        if (d > 0.100) over100++;
        if (d > 1.0) over1000++;
    }
    run = 0;
    pthread_join(t, NULL);
    for (i = 0; i < nk; i++) kill(kids[i], SIGKILL);
    for (i = 0; i < nk; i++) waitpid(kids[i], NULL, 0);
    if (!n) return 1;
    qsort(lat, n, sizeof(double), cmp);
    printf("stressors=%d busy=%d: %d samples in %.1f s: p50 %.0f us p90 %.0f us p99 %.0f us max %.0f us; >20ms %d >100ms %d >1s %d\n", stress, busy, n, now() - t0,
           lat[n / 2] * 1e6, lat[(long)(n * 0.90)] * 1e6, lat[(long)(n * 0.99)] * 1e6, lat[n - 1] * 1e6, over20, over100, over1000);
    return 0;
}
