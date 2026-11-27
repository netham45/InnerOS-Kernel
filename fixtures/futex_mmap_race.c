#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* The slot3 Chrome wedge as a stress test: futex_wait_setup() spinning for ever with the single LKL CPU lease held (a writer queued on mmap_lock
 * makes every ATOMIC user access fail - rwsem_read_trylock() refuses while waiters are queued - while the sleeping fault-in steals the lock and
 * never yields, so the woken writer never runs).  Needs a lock holder that SLEEPS with mmap_lock read-held while a writer queues behind it, and a
 * futex caller running right after: Chrome's thread pools provide that; this fixture imitates it with
 *   - FUTEX_THREADS threads hammering FUTEX_WAIT_BITSET_PRIVATE (value mismatch + short timeout) and FUTEX_WAKE on pages of one shared mapping,
 *   - MAP_THREADS threads doing mmap / touch / mprotect / munmap (mmap_lock WRITERS) of private regions of the same mm,
 *   - FAULT_THREADS threads faulting pages of a file-backed MAP_PRIVATE mapping in and dropping them (madvise DONTNEED): read-held sleeps in the fault path,
 *   - a progress counter; the process must finish SECONDS seconds of this: a core stuck in the livelock never gets there.
 * usage: futex_mmap_race [SECONDS] [FUTEX_THREADS] [MAP_THREADS] [FAULT_THREADS] [TMPDIR (a writable dir; default /tmp)]; prints one JSON line; exit 0 = finished. */
static atomic_long g_futex_ops, g_map_ops, g_fault_ops;
static atomic_int g_stop;
static unsigned *g_words;
static char *g_file_map;
static size_t g_file_len = 8u << 20;

static long futex(unsigned *uaddr, int op, unsigned val, const struct timespec *to, unsigned *uaddr2, unsigned val3)
{
    return syscall(SYS_futex, uaddr, op, val, to, uaddr2, val3);
}

static void *futex_thread(void *arg)
{
    long id = (long)arg;
    unsigned *w = &g_words[(id * 16) % 4096];

    while (!atomic_load(&g_stop)) {
        struct timespec to = { 0, 200000 };

        (void)futex(w, FUTEX_WAIT_BITSET_PRIVATE, 0xdead, &to, NULL, FUTEX_BITSET_MATCH_ANY);   /* value mismatch: EAGAIN after the atomic read */
        (void)futex(w, FUTEX_WAIT_BITSET_PRIVATE, 0, &to, NULL, FUTEX_BITSET_MATCH_ANY);        /* value matches: sleeps up to 0.2 ms */
        (void)futex(w, FUTEX_WAKE_PRIVATE, 8, NULL, NULL, 0);
        atomic_fetch_add(&g_futex_ops, 1);
    }
    return NULL;
}

static void *map_thread(void *arg)
{
    (void)arg;
    while (!atomic_load(&g_stop)) {
        size_t len = 64 * 4096;
        char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) continue;
        for (size_t o = 0; o < len; o += 4096) p[o] = 1;
        mprotect(p, len, PROT_READ);
        mprotect(p, len, PROT_READ | PROT_WRITE);
        munmap(p, len);
        atomic_fetch_add(&g_map_ops, 1);
    }
    return NULL;
}

static void *fault_thread(void *arg)
{
    unsigned seed = (unsigned)(long)arg * 2654435761u;
    volatile char sink = 0;

    while (!atomic_load(&g_stop)) {
        size_t o = ((size_t)rand_r(&seed) % (g_file_len / 4096)) * 4096;

        sink += g_file_map[o];
        if ((seed & 7) == 0) madvise(g_file_map + (o & ~(size_t)0xfffff), 1u << 20, MADV_DONTNEED);
        atomic_fetch_add(&g_fault_ops, 1);
    }
    (void)sink;
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 60, nf = argc > 2 ? atoi(argv[2]) : 4, nm = argc > 3 ? atoi(argv[3]) : 2, nd = argc > 4 ? atoi(argv[4]) : 2;
    pthread_t th[64];
    int n = 0, fd;
    struct timespec t0, now;
    char path[256];

    if (nf + nm + nd > 60) return 2;
    snprintf(path, sizeof(path), "%s/futex_mmap_race.XXXXXX", argc > 5 ? argv[5] : "/tmp");
    g_words = mmap(NULL, 4096 * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    fd = mkstemp(path);
    if (g_words == MAP_FAILED || fd < 0 || ftruncate(fd, (off_t)g_file_len) != 0) { printf("{\"fixture\":\"futex_mmap_race\",\"error\":\"setup\"}\n"); return 2; }
    unlink(path);
    g_file_map = mmap(NULL, g_file_len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (g_file_map == MAP_FAILED) return 2;
    for (long i = 0; i < nf; i++) pthread_create(&th[n++], NULL, futex_thread, (void *)i);
    for (long i = 0; i < nm; i++) pthread_create(&th[n++], NULL, map_thread, (void *)i);
    for (long i = 0; i < nd; i++) pthread_create(&th[n++], NULL, fault_thread, (void *)i);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec ts = { 1, 0 };

        nanosleep(&ts, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - t0.tv_sec >= secs) break;
    }
    atomic_store(&g_stop, 1);
    for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
    printf("{\"fixture\":\"futex_mmap_race\",\"seconds\":%d,\"futex_ops\":%ld,\"map_ops\":%ld,\"fault_ops\":%ld}\n", secs, atomic_load(&g_futex_ops),
           atomic_load(&g_map_ops), atomic_load(&g_fault_ops));
    return 0;
}
