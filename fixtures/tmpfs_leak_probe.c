/* tmpfs section-file lifecycle leak probe (Wine NtCreateSection/MapViewOfFile pattern that CEF uses for 25 MiB frame buffers):
 * create O_EXCL file in DIR (default /run/user/UID), ftruncate(25 MiB+4K), unlink at once, mmap(MAP_SHARED) in several threads, touch every page, then munmap/close from the main
 * thread (not a toucher), odd rounds after a MADV_DONTNEED of half the range, repeated ROUNDS times.  After everything is released the tmpfs used bytes (statfs) must be
 * back to the baseline (within 1 MiB).  usage: tmpfs_leak_probe [rounds=60] [threads=3] [dir]   build: gcc -O2 -pthread -o tmpfs_leak_probe tmpfs_leak_probe.c
 * prints TMPFSLEAK_RESULT PASS|FAIL */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/statfs.h>
#include <unistd.h>
#define SZ (25u * 1024 * 1024 + 4096)
static unsigned long used(const char *dir) { struct statfs s; statfs(dir, &s); return (unsigned long)(s.f_blocks - s.f_bfree) * s.f_bsize; }
struct job { int fd; uint8_t *map; pthread_barrier_t *b; int idx; };
static void *toucher(void *p) { struct job *j = p; for (size_t o = (size_t)j->idx * 4096; o < SZ; o += 4096 * 3) j->map[o] = (uint8_t)o; pthread_barrier_wait(j->b); return NULL; }
int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 60, T = argc > 2 ? atoi(argv[2]) : 3; char dir[128]; snprintf(dir, sizeof dir, "/run/user/%u", (unsigned)getuid()); if (argc > 3) snprintf(dir, sizeof dir, "%s", argv[3]);
    unsigned long base = used(dir), peak = 0;
    for (int r = 0; r < rounds; r++) {
        char path[256]; snprintf(path, sizeof path, "%s/leakprobe-%d-%d", dir, (int)getpid(), r);
        int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600); if (fd < 0) { perror("open"); return 2; }
        if (ftruncate(fd, SZ)) { perror("ftruncate"); return 2; } unlink(path);
        uint8_t *m = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (m == MAP_FAILED) { perror("mmap"); return 2; }
        pthread_barrier_t b; pthread_barrier_init(&b, NULL, (unsigned)T + 1); pthread_t th[8]; struct job jb[8];
        for (int i = 0; i < T && i < 8; i++) { jb[i] = (struct job){fd, m, &b, i}; pthread_create(&th[i], NULL, toucher, &jb[i]); }
        pthread_barrier_wait(&b);                                /* all touching done */
        for (int i = 0; i < T && i < 8; i++) pthread_join(th[i], NULL);
        if (r % 2) { madvise(m, SZ / 2, MADV_DONTNEED); }        /* odd rounds: drop half before unmapping (CEF/Wine decommit pattern) */
        munmap(m, SZ); close(fd);
        pthread_barrier_destroy(&b);
        unsigned long u = used(dir); if (u > peak) peak = u;
    }
    usleep(200000); unsigned long end = used(dir); long delta = (long)end - (long)base;
    printf("tmpfs %s: base %lu KiB, peak %lu KiB, end %lu KiB, delta %ld KiB after %d rounds x %u KiB\n", dir, base / 1024, peak / 1024, end / 1024, delta / 1024, rounds, SZ / 1024);
    int fail = delta > 1024 * 1024; printf("TMPFSLEAK_RESULT %s\n", fail ? "FAIL" : "PASS"); return fail;
}
