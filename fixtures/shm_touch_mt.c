/* shm_touch_mt: first-touch cost of fresh memory, anon or MAP_SHARED tmpfs, 1..N threads, each touching its own fresh mapping; run between two
 * `lklctl snapshot ext-user` reads to attribute the fault path per phase (see scripts/fault_profile.py).
 * usage: shm_touch_mt anon|shared|shared_rd [mib=25] [threads=1] [rounds=10] [dir=/run/user/UID]
 *   shared_rd = read-fault every page first (maps the zero page / page-cache page), then write-fault (upgrade) */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static const char *mode, *dir; static long size, pages; static int rounds; static double total_ms[64];
static void *worker(void *arg)
{
    long id = (long)arg; double sum = 0;
    for (int r = 0; r < rounds; r++) {
        char *a; int fd = -1;
        if (mode[0] == 'a') a = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        else {
            char p[300]; snprintf(p, sizeof p, "%s/mt-%d-%ld-%d", dir, getpid(), id, r);
            fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0600); unlink(p); if (fd < 0 || ftruncate(fd, size)) { perror("create"); exit(2); }
            a = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        }
        if (a == MAP_FAILED) { perror("mmap"); exit(2); }
        if (!strcmp(mode, "shared_rd")) { volatile char s = 0; for (long i = 0; i < pages; i++) s += a[i * 4096]; (void)s; }
        double t0 = now_ms();
        for (long i = 0; i < pages; i++) a[i * 4096] = 1;
        sum += now_ms() - t0;
        munmap(a, size); if (fd >= 0) close(fd);
    }
    total_ms[id] = sum; return NULL;
}
int main(int argc, char **argv)
{
    char d[256]; snprintf(d, sizeof d, "/run/user/%d", getuid()); dir = d;
    mode = argc > 1 ? argv[1] : "anon"; size = (argc > 2 ? atol(argv[2]) : 25) * 1024 * 1024; int th = argc > 3 ? atoi(argv[3]) : 1; rounds = argc > 4 ? atoi(argv[4]) : 10;
    if (argc > 5) dir = argv[5];
    pages = size / 4096; pthread_t t[64]; if (th > 64) th = 64;
    double t0 = now_ms();
    for (long i = 0; i < th; i++) pthread_create(&t[i], NULL, worker, (void *)i);
    for (int i = 0; i < th; i++) pthread_join(t[i], NULL);
    double wall = now_ms() - t0, sum = 0; for (int i = 0; i < th; i++) sum += total_ms[i];
    long touched = (long)th * rounds * pages;
    printf("SHM_TOUCH mode=%s threads=%d rounds=%d mib=%ld pages_touched=%ld touch_ms_total=%.1f us_per_page=%.2f wall_ms=%.1f\n", mode, th, rounds, size >> 20, touched, sum, sum * 1000 / touched, wall);
    return 0;
}
