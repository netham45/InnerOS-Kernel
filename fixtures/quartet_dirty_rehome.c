/* Rehome a dirty shared file page into mixed 16 KiB granules under concurrent
 * native faults and page-out.  Other simultaneous repairs can transiently
 * pin the same source while migration tests its exact reference count; an
 * unbounded asynchronous retry must never strand a faulting thread.
 * The guest sees a single ordinary MAP_SHARED file throughout the test.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define GRANULE (4 * PAGE)
#define WORKERS 8
#define ROUNDS 8
#define PRESSURE (32 * 1024 * 1024UL)

static int file_fd;
static unsigned char *file_view;
static unsigned char *pressure;
static atomic_int start, stop, failed;
static int worker_cpu;

static void pin_to_worker_cpu(void)
{
    cpu_set_t one;

    CPU_ZERO(&one);
    CPU_SET(worker_cpu, &one);
    if (sched_setaffinity(0, sizeof(one), &one))
        atomic_store(&failed, 1);
}

static void *churn(void *unused)
{
    (void)unused;
    pin_to_worker_cpu();
    while (!atomic_load_explicit(&start, memory_order_acquire))
        sched_yield();
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (size_t pos = 0; pos < PRESSURE; pos += PAGE)
            pressure[pos] = (unsigned char)(pressure[pos] + 1);
        if (madvise(pressure, PRESSURE, MADV_PAGEOUT) && errno != EAGAIN)
            atomic_store(&failed, 1);
    }
    return NULL;
}

static void *faults(void *opaque)
{
    size_t id = (size_t)(uintptr_t)opaque;
    pin_to_worker_cpu();

    while (!atomic_load_explicit(&start, memory_order_acquire))
        sched_yield();
    for (unsigned round = 0; round < ROUNDS && !atomic_load(&failed); round++) {
        unsigned char *region = mmap(NULL, 2 * GRANULE, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned char *base;
        volatile unsigned char got;

        if (region == MAP_FAILED) { atomic_store(&failed, 1); break; }
        base = (unsigned char *)(((uintptr_t)region + GRANULE - 1) & ~(GRANULE - 1));
        base[2 * PAGE] = (unsigned char)(id + round + 1);
        if (munmap(base, PAGE) ||
            mmap(base, PAGE, PROT_READ, MAP_SHARED | MAP_FIXED, file_fd, 0) != base) {
            atomic_store(&failed, 1);
            munmap(region, 2 * GRANULE);
            break;
        }
        /* The file page's original owner differs from the anonymous slot 2.
         * A successful fault must preserve both shared-file and anon bytes. */
        got = base[0];
        if (got != 0x5a || base[2 * PAGE] != (unsigned char)(id + round + 1))
            atomic_store(&failed, 1);
        munmap(region, 2 * GRANULE);
    }
    return NULL;
}

int main(void)
{
    char path[] = "/mnt/quartet-dirty-rehome-XXXXXX";
    pthread_t thread[WORKERS], pressure_thread, first;
    struct timespec before, middle, after;
    cpu_set_t allowed, one;
    unsigned char byte;
    int result, creator_cpu = -1;

    if (sched_getaffinity(0, sizeof(allowed), &allowed)) { perror("affinity"); return 1; }
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (!CPU_ISSET(cpu, &allowed))
            continue;
        if (creator_cpu < 0)
            creator_cpu = cpu;
        else { worker_cpu = cpu; break; }
    }
    if (creator_cpu < 0 || creator_cpu == worker_cpu) {
        fputs("quartet_dirty_rehome: requires two guest CPUs\n", stderr);
        return 1;
    }
    CPU_ZERO(&one);
    CPU_SET(creator_cpu, &one);
    if (sched_setaffinity(0, sizeof(one), &one)) { perror("pin creator"); return 1; }

    file_fd = mkstemp(path);
    if (file_fd < 0) { perror("mkstemp"); return 1; }
    unlink(path);
    if (ftruncate(file_fd, PAGE)) { perror("ftruncate"); return 1; }
    pressure = mmap(NULL, PRESSURE, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pressure == MAP_FAILED) { perror("pressure mmap"); return 1; }
    for (size_t pos = 0; pos < PRESSURE; pos += PAGE)
        pressure[pos] = 1;

    /* Populate the file page LAST on creator CPU A.  Its freshly populated
     * LRU batch cannot be drained by a later lru_add_drain() on CPU B.  A
     * single worker faults from B while A sleeps in pthread_join(). */
    file_view = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, file_fd, 0);
    if (file_view == MAP_FAILED) { perror("file mmap"); return 1; }
    file_view[0] = 0x5a;
    alarm(30);
    if (pthread_create(&first, NULL, faults, 0)) return 1;
    clock_gettime(CLOCK_MONOTONIC, &before);
    atomic_store_explicit(&start, 1, memory_order_release);
    pthread_join(first, NULL);
    clock_gettime(CLOCK_MONOTONIC, &middle);

    /* Second phase: eight simultaneous rehomes of the same source page,
     * with independent anonymous faults and actual MADV_PAGEOUT churn. */
    atomic_store(&start, 0);
    if (pthread_create(&pressure_thread, NULL, churn, NULL)) return 1;
    for (size_t id = 0; id < WORKERS; id++)
        if (pthread_create(&thread[id], NULL, faults, (void *)(uintptr_t)id)) return 1;
    atomic_store_explicit(&start, 1, memory_order_release);
    for (size_t id = 0; id < WORKERS; id++) pthread_join(thread[id], NULL);
    atomic_store(&stop, 1);
    pthread_join(pressure_thread, NULL);
    clock_gettime(CLOCK_MONOTONIC, &after);
    alarm(0);

    result = atomic_load(&failed) || file_view[0] != 0x5a ||
             pread(file_fd, &byte, 1, 0) != 1 || byte != 0x5a;
    printf("quartet_dirty_rehome: %s cross_cpu_ms=%lld concurrent_ms=%lld workers=%d rounds=%d\n",
           result ? "FAIL" : "PASS",
           (long long)(middle.tv_sec - before.tv_sec) * 1000 +
           (middle.tv_nsec - before.tv_nsec) / 1000000,
           (long long)(after.tv_sec - middle.tv_sec) * 1000 +
           (after.tv_nsec - middle.tv_nsec) / 1000000, WORKERS, ROUNDS);
    munmap(file_view, PAGE);
    munmap(pressure, PRESSURE);
    close(file_fd);
    return result ? 1 : 0;
}
