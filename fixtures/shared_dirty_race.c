/* Concurrent MAP_SHARED writes, unrelated munmap, msync and fsync; verify disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE 4096
#define WRITERS 3
#define ROUNDS 8000
static int fd;
static uint64_t *shared;
static volatile int failed;

static void *writer(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg;
    volatile uint64_t *slot = shared + id * PAGE / sizeof(uint64_t);
    for (uint64_t n = 1; n <= ROUNDS && !failed; n++)
        *slot = (id + 1) * 0x100000000ULL + n;
    return NULL;
}

static void *mapper(void *arg)
{
    (void)arg;
    for (unsigned n = 0; n < ROUNDS && !failed; n++) {
        void *p = mmap(NULL, WRITERS * PAGE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { failed = 1; break; }
        if (msync(p, WRITERS * PAGE, MS_SYNC) || munmap(p, WRITERS * PAGE) ||
            fsync(fd)) { failed = 1; break; }
    }
    return NULL;
}

int main(void)
{
    char path[] = "/tmp/shared-dirty-race-XXXXXX";
    pthread_t writers[WRITERS], cleaner;
    uint64_t value;
    int result = 0;
    fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    unlink(path);
    if (ftruncate(fd, WRITERS * PAGE)) { perror("ftruncate"); close(fd); return 1; }
    shared = mmap(NULL, WRITERS * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED) { perror("mmap"); close(fd); return 1; }
    for (unsigned i = 0; i < WRITERS; i++)
        if (pthread_create(&writers[i], NULL, writer, (void *)(uintptr_t)i))
            abort();
    if (pthread_create(&cleaner, NULL, mapper, NULL)) abort();
    for (unsigned i = 0; i < WRITERS; i++) pthread_join(writers[i], NULL);
    pthread_join(cleaner, NULL);
    if (msync(shared, WRITERS * PAGE, MS_SYNC) || fsync(fd)) failed = 1;
    for (unsigned i = 0; i < WRITERS; i++) {
        if (pread(fd, &value, sizeof(value), (off_t)i * PAGE) != sizeof(value) ||
            value != (i + 1) * 0x100000000ULL + ROUNDS) {
            fprintf(stderr, "shared_dirty_race: lost write on page %u\n", i);
            result = 1;
        }
    }
    if (failed) result = 1;
    munmap(shared, WRITERS * PAGE);
    close(fd);
    if (!result) puts("shared_dirty_race: PASS");
    return result;
}
