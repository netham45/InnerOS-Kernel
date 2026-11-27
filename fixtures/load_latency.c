/*
 * load_latency.c - latency (us) of a few guest syscalls while K other processes compete for the one CPU: pure spinners (no syscalls), syscallers (getpid in a loop) and blockers.
 *   getpid            lease entry and exit only
 *   getsockname      a host-socket control op (round trip to the FreeBSD net thread: request, completion irq, wake)
 *   loopback_rtt     send one byte to a TCP echo peer thread over 127.0.0.1 and read it back (two host socket ops + two wakes)
 * usage: load_latency [iterations=2000] [K=0..4]   prints one JSON line per mode: none, spin K, syscall K.   gcc -O2 -static -pthread
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static int cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void report(const char *name, uint64_t *v, int n)
{
    qsort(v, n, sizeof(*v), cmp);
    printf("\"%s\":{\"med_us\":%.1f,\"p90_us\":%.1f,\"p99_us\":%.1f,\"max_us\":%.1f}", name, v[n / 2] / 1e3, v[n * 9 / 10] / 1e3, v[n * 99 / 100] / 1e3, v[n - 1] / 1e3);
}
static int lfd;
static void *echo(void *arg)
{
    int c = accept(lfd, 0, 0); char b;
    (void)arg;
    while (read(c, &b, 1) == 1) if (write(c, &b, 1) != 1) break;
    return 0;
}
static pid_t spawn_load(int syscaller)
{
    pid_t p = fork();
    if (p == 0) { volatile unsigned long x = 0; for (;;) { if (syscaller) (void)getppid(); else x++; } }
    return p;
}
static void run(const char *label, int k, int syscaller, int iters)
{
    pid_t kids[8]; int i;
    uint64_t *a = malloc(sizeof(uint64_t) * iters), *b = malloc(sizeof(uint64_t) * iters), *c = malloc(sizeof(uint64_t) * iters);
    for (i = 0; i < k; i++) kids[i] = spawn_load(syscaller);
    usleep(200000);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    lfd = socket(AF_INET, SOCK_STREAM, 0); bind(lfd, (void *)&sa, sizeof sa); listen(lfd, 1);
    socklen_t sl = sizeof sa; getsockname(lfd, (void *)&sa, &sl);
    pthread_t th; pthread_create(&th, 0, echo, 0);
    connect(s, (void *)&sa, sizeof sa);
    for (i = 0; i < iters; i++) {
        uint64_t t0 = now_ns(); (void)getpid(); a[i] = now_ns() - t0;
        struct sockaddr_in q; socklen_t ql = sizeof q;
        t0 = now_ns(); getsockname(s, (void *)&q, &ql); b[i] = now_ns() - t0;
        char ch = 'x'; t0 = now_ns(); write(s, &ch, 1); read(s, &ch, 1); c[i] = now_ns() - t0;
    }
    printf("{\"mode\":\"%s\",\"k\":%d,", label, k); report("getpid", a, iters); printf(","); report("getsockname", b, iters); printf(","); report("loopback_rtt", c, iters); printf("}\n");
    fflush(stdout);
    close(s); pthread_join(th, 0); close(lfd);
    for (i = 0; i < k; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], 0, 0); }
    free(a); free(b); free(c);
}
int main(int argc, char **argv)
{
    int iters = argc > 1 ? atoi(argv[1]) : 2000, kmax = argc > 2 ? atoi(argv[2]) : 3, k;
    run("none", 0, 0, iters);
    for (k = 1; k <= kmax; k++) run("spin", k, 0, iters);
    for (k = 1; k <= kmax; k++) run("syscall", k, 1, iters);
    return 0;
}
