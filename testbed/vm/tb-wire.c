/* FreeBSD slot VM, as root: hold the VM's free memory where the console's domain 0 sits under load (design R4),
 * so the core's host allocations meet the page daemon the way they do on the console.
 *
 *   tb-wire LOG [LOW_MIB HIGH_MIB]
 *
 * The band defaults to this VM's own vm.v_free_min .. vm.v_free_target: the page daemon's working range, where the
 * console's domain 0 sits under load (its 14 .. 47 MiB).
 *
 * Every 50 ms: free above HIGH -> wire (mmap + mlock) the excess down to the middle; free below LOW -> unwire chunks
 * back up to the middle. LOG gets one line per second: time, free MiB, wired-by-us MiB, min free MiB of that second.
 * SIGTERM unwires everything and exits. */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define CHUNK_MAX 65536

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static uint64_t free_bytes(uint64_t page)
{
    u_int count = 0;
    size_t len = sizeof(count);
    sysctlbyname("vm.stats.vm.v_free_count", &count, &len, NULL, 0);
    return (uint64_t)count * page;
}

int main(int argc, char **argv)
{
    if (argc != 2 && argc != 4) {
        fprintf(stderr, "usage: %s LOG [LOW_MIB HIGH_MIB]\n", argv[0]);
        return 2;
    }
    uint64_t page = (uint64_t)getpagesize(), low, high;
    if (argc == 4) {
        low = strtoull(argv[2], NULL, 0) << 20;
        high = strtoull(argv[3], NULL, 0) << 20;
    } else {
        u_int pages = 0;
        size_t len = sizeof(pages);
        sysctlbyname("vm.v_free_min", &pages, &len, NULL, 0);
        low = (uint64_t)pages * page;
        len = sizeof(pages);
        sysctlbyname("vm.v_free_target", &pages, &len, NULL, 0);
        high = (uint64_t)pages * page;
    }
    uint64_t mid = (low + high) / 2;
    FILE *log = fopen(argv[1], "a");
    if (!log)
        return 1;
    setvbuf(log, NULL, _IOLBF, 0);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    u_long unlimited = ~0ul;
    sysctlbyname("vm.max_user_wired", NULL, NULL, &unlimited, sizeof(unlimited));
    fprintf(log, "band %.1f %.1f MiB\n", low / 1048576.0, high / 1048576.0);
    static struct { void *p; size_t len; } chunks[CHUNK_MAX];
    int n = 0;
    uint64_t wired = 0, second_min = UINT64_MAX;
    time_t last = time(NULL);
    while (!stop) {
        uint64_t f = free_bytes(page);
        if (f < second_min)
            second_min = f;
        if (f > high && n < CHUNK_MAX) {
            size_t len = (size_t)((f - mid) & ~(page - 1));
            if (len > (64u << 20))
                len = 64u << 20;                /* in steps: the page daemon keeps up */
            void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (p != MAP_FAILED && mlock(p, len) == 0) {
                chunks[n].p = p;
                chunks[n++].len = len;
                wired += len;
            } else if (p != MAP_FAILED) {
                munmap(p, len);
            }
        } else if (f < low) {
            while (n && free_bytes(page) < mid) {
                n--;
                munmap(chunks[n].p, chunks[n].len);
                wired -= chunks[n].len;
            }
        }
        if (time(NULL) != last) {
            last = time(NULL);
            fprintf(log, "%ld %.1f %.1f %.1f\n", (long)last, f / 1048576.0, wired / 1048576.0, second_min / 1048576.0);
            second_min = UINT64_MAX;
        }
        usleep(50000);
    }
    while (n--)
        munmap(chunks[n].p, chunks[n].len);
    return 0;
}
