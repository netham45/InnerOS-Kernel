/* shm_touch_bench: first-touch (zero-fill) cost of a fresh 25 MiB MAP_SHARED tmpfs mapping vs anonymous memory.
 * Steam's EarlyIPCAccept thread memset()s each 25 MiB IPC section (Wine NtCreateSection => ftruncate()d tmpfs file) right after map_view;
 * natively that takes ~10-60 ms, the Steam IPC client times out and reconnects if it takes ~0.5 s.
 * usage: shm_touch_bench [dir=/run/user/UID] [mib=25] [rounds=5]; prints ms and us/page for: anon touch, shared-tmpfs touch (write), shared-tmpfs touch after a prior read. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
int main(int argc, char **argv)
{
    char dir[256]; snprintf(dir, sizeof dir, "/run/user/%d", getuid());
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    long size = (argc > 2 ? atol(argv[2]) : 25) * 1024 * 1024 + 4096; int rounds = argc > 3 ? atoi(argv[3]) : 5;
    long pages = size / 4096;
    for (int r = 0; r < rounds; r++) {
        double t0 = now_ms(); char *a = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (long i = 0; i < pages; i++) a[i * 4096] = 1;
        double anon = now_ms() - t0; munmap(a, size);
        char p[300]; snprintf(p, sizeof p, "%s/touch-%d-%d", dir, getpid(), r);
        int fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0600); unlink(p); if (fd < 0 || ftruncate(fd, size)) { perror("create"); return 2; }
        t0 = now_ms(); char *s = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); double tm = now_ms() - t0;
        t0 = now_ms(); memset(s, 0, size); double shm = now_ms() - t0;
        munmap(s, size); close(fd);
        printf("round %d: anon first-touch %.1f ms (%.2f us/page) | tmpfs mmap %.2f ms, memset(0) of the fresh shared mapping %.1f ms (%.2f us/page, %.0f MB/s)\n",
               r, anon, anon * 1000 / pages, tm, shm, shm * 1000 / pages, (size / 1048576.0) / (shm / 1000));
    }
    return 0;
}
