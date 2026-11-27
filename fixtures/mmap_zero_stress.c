/* mmap_zero_stress.c - fresh/recommitted anonymous memory must read as zero, and the user view must equal the kernel view.
 * Modes (per worker thread, own slice of a PROT_NONE reservation; all workers run concurrently):
 *   d  decommit: dirty the slice, mmap(MAP_FIXED|MAP_ANON|PROT_NONE) over it (Wine's NtFreeVirtualMemory MEM_DECOMMIT), mprotect RW, verify zero
 *   u  munmap + mmap(MAP_FIXED_NOREPLACE) at the same VA, verify zero
 *   m  madvise(MADV_DONTNEED) on the dirty slice, verify zero
 *   g  guard-growth: reserve PROT_NONE, dirty a lower-neighbor slice, then commit upward in steps with mprotect and verify each new step is zero
 * Every verification reads the slice twice: directly (user view) and with pread() on /proc/self/mem (kernel/Linux view) and requires both all-zero.
 * usage: mmap_zero_stress THREADS SECONDS [modes=dumg] [slice_pages=62] */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int procmem, nthreads, secs; static const char *modes; static size_t slice_pages = 62, PG = 4096;
static volatile int stop; static unsigned char *base;
static unsigned long long fails[4], iters[4];
static const char *mn = "dumg";

static void report(int m, int t, const char *what, size_t off, size_t len) {
    __atomic_add_fetch(&fails[m], 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&fails[m], __ATOMIC_RELAXED) < 8) fprintf(stderr, "FAIL mode %c thread %d: %s slice+0x%zx len 0x%zx\n", mn[m], t, what, off, len);
}
static int check_zero(int m, int t, unsigned char *p, size_t len, unsigned char *tmp) {
    int bad = 0; size_t i;
    const uint64_t *q = (const uint64_t *)p;
    for (i = 0; i < len / 8; i++) if (q[i]) { report(m, t, "user view nonzero", i * 8, len); bad = 1; break; }
    if (pread(procmem, tmp, len, (off_t)(uintptr_t)p) != (ssize_t)len) { report(m, t, "pread(/proc/self/mem) failed", 0, len); return 1; }
    for (i = 0; i < len; i++) if (tmp[i]) { report(m, t, "kernel view nonzero", i, len); bad = 1; break; }
    return bad;
}
static void dirty(unsigned char *p, size_t len, unsigned char pat) { memset(p, pat, len); }
static void *worker(void *a) {
    int t = (int)(intptr_t)a; size_t len = slice_pages * PG;
    unsigned char *s = base + (size_t)t * (len + 4 * PG) + 2 * PG, *tmp = malloc(len + 16 * PG);
    unsigned seed = t * 7919 + 1; int m;
    for (m = 0; mn[m]; m++) if (!strchr(modes, mn[m])) continue;
    while (!stop) for (m = 0; mn[m] && !stop; m++) {
        if (!strchr(modes, mn[m])) continue;
        iters[m]++;
        size_t l = ((rand_r(&seed) % slice_pages) + 1) * PG;
        if (mn[m] == 'd') {
            if (mprotect(s, len, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(2); }
            dirty(s, l, 0xA5);
            if (mmap(s, len, PROT_NONE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0) != (void *)s) { perror("mmap fixed"); exit(2); }
            if (mprotect(s, len, PROT_READ | PROT_WRITE)) { perror("mprotect2"); exit(2); }
            check_zero(m, t, s, len, tmp);
            mprotect(s, len, PROT_NONE);
        } else if (mn[m] == 'u') {
            if (mprotect(s, len, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(2); }
            dirty(s, l, 0x5A);
            if (munmap(s, len)) { perror("munmap"); exit(2); }
            if (mmap(s, len, PROT_READ | PROT_WRITE, MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) != (void *)s) { perror("mmap norepl"); exit(2); }
            check_zero(m, t, s, len, tmp);
            munmap(s, len); mmap(s, len, PROT_NONE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
        } else if (mn[m] == 'm') {
            if (mprotect(s, len, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(2); }
            dirty(s, l, 0xC3);
            if (madvise(s, len, MADV_DONTNEED)) { perror("madvise"); exit(2); }
            check_zero(m, t, s, len, tmp);
            mprotect(s, len, PROT_NONE);
        } else { /* g */
            size_t step = 4 * PG, off;
            if (mprotect(s, len, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(2); }
            dirty(s, len, 0x77);
            if (mmap(s, len, PROT_NONE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0) != (void *)s) { perror("mmap"); exit(2); }
            for (off = len; off >= step; off -= step) {   /* grow downwards like a stack */
                if (mprotect(s + off - step, step, PROT_READ | PROT_WRITE)) { perror("mprotect grow"); exit(2); }
                check_zero(m, t, s + off - step, step, tmp);
                dirty(s + off - step, step, 0x11);
            }
            mprotect(s, len, PROT_NONE);
        }
    }
    free(tmp); return 0;
}
int main(int argc, char **argv) {
    nthreads = argc > 1 ? atoi(argv[1]) : 4; secs = argc > 2 ? atoi(argv[2]) : 10; modes = argc > 3 ? argv[3] : "dumg"; if (argc > 4) slice_pages = atoi(argv[4]);
    procmem = open("/proc/self/mem", O_RDONLY); if (procmem < 0) { perror("/proc/self/mem"); return 2; }
    size_t total = (size_t)nthreads * (slice_pages * PG + 4 * PG) + 4 * PG;
    base = mmap(NULL, total, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) { perror("reserve"); return 2; }
    pthread_t th[64]; int i;
    for (i = 0; i < nthreads; i++) pthread_create(&th[i], 0, worker, (void *)(intptr_t)i);
    struct timespec ts = { secs, 0 }; nanosleep(&ts, 0); stop = 1;
    for (i = 0; i < nthreads; i++) pthread_join(th[i], 0);
    unsigned long long f = 0; for (i = 0; i < 4; i++) { printf("mode %c iterations %llu failures %llu\n", mn[i], iters[i], fails[i]); f += fails[i]; }
    printf("%s\n", f ? "FAILED" : "PASSED");
    return f ? 1 : 0;
}
