/* A growing fsync-style shmem file is mapped by 13 processes and faulted
 * by 26 workers over 32 cache runs. Each run must retain a physical quartet
 * across EOF without migrating its multiply mapped first page; all workers
 * and the shared futex waiter must make progress. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define PROCESSES 13
#define WORKERS 2
#ifndef ROUNDS
#define ROUNDS 32
#endif

struct control {
    atomic_int ready;
    atomic_int start;
    atomic_int mapped;
    atomic_int phase;
    atomic_int done;
    atomic_int waiter;
    atomic_int failed;
};

static struct control *ctl;
static unsigned long long mapped_pfn(int pagemap, const void *address)
{
    uint64_t entry = 0;
    off_t offset = ((uintptr_t)address / PAGE) * sizeof(entry);

    if (pread(pagemap, &entry, sizeof(entry), offset) != sizeof(entry) ||
        !(entry & (1ULL << 63)))
        return 0;
    return entry & ((1ULL << 55) - 1);
}

static long swap_free_kb(void)
{
    FILE *meminfo = fopen("/proc/meminfo", "r");
    char line[256];
    long value = -1;

    if (!meminfo)
        return -1;
    while (fgets(line, sizeof(line), meminfo))
        if (sscanf(line, "SwapFree: %ld kB", &value) == 1)
            break;
    fclose(meminfo);
    return value;
}

static int swap_probe(void)
{
    int file = memfd_create("quartet-swap", 0);
    int pm = open("/proc/self/pagemap", O_RDONLY);
    int child_ready[2], parent_ready[2], status = 0;
    unsigned char *view;
    unsigned long long initial, restored, pfns[4];
    long free_before, free_after;
    pid_t child;
    char signal = 'x';
    int fail = 0;

    if (file < 0 || pm < 0 || pipe(child_ready) || pipe(parent_ready) ||
        ftruncate(file, 4 * PAGE)) {
        perror("swap setup");
        return 1;
    }
    view = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (view == MAP_FAILED) {
        perror("swap map");
        return 1;
    }
    for (int i = 0; i < 4; i++)
        view[i * PAGE + 128] = (unsigned char)(0x60 + i);
    initial = mapped_pfn(pm, view + PAGE);
    child = fork();
    if (child < 0) {
        perror("swap fork");
        return 1;
    }
    if (!child) {
        for (int i = 0; i < 4; i++)
            if (view[i * PAGE + 128] != (unsigned char)(0x60 + i))
                _exit(1);
        /* An inherited PTE would make the folio multiply mapped and Linux
         * legitimately skip MADV_PAGEOUT. Remap only after the swap probe. */
        if (munmap(view, 4 * PAGE))
            _exit(1);
        if (write(child_ready[1], &signal, 1) != 1 ||
            read(parent_ready[0], &signal, 1) != 1)
            _exit(2);
        view = mmap(NULL, 4 * PAGE, PROT_READ, MAP_SHARED, file, 0);
        if (view == MAP_FAILED)
            _exit(3);
        for (int i = 0; i < 4; i++)
            if (view[i * PAGE + 128] != (unsigned char)(0x60 + i))
                _exit(3);
        _exit(0);
    }
    if (read(child_ready[0], &signal, 1) != 1)
        fail = 1;
    free_before = swap_free_kb();
    if (madvise(view + PAGE, PAGE, MADV_PAGEOUT))
        fail = 1;
    free_after = swap_free_kb();
    if (free_before < 0 || free_after >= free_before)
        fail = 1;
    if (view[PAGE + 128] != 0x61)
        fail = 1;
    restored = mapped_pfn(pm, view + PAGE);
    if (initial && restored && initial != restored)
        fail = 1;
    free_before = swap_free_kb();
    if (madvise(view, 4 * PAGE, MADV_PAGEOUT))
        fail = 1;
    free_after = swap_free_kb();
    if (free_before < 0 || free_after >= free_before)
        fail = 1;
    for (int i = 0; i < 4; i++) {
        if (view[i * PAGE + 128] != (unsigned char)(0x60 + i))
            fail = 1;
        pfns[i] = mapped_pfn(pm, view + i * PAGE);
    }
    if (pfns[0] && (pfns[0] & 3))
        fail = 1;
    for (int i = 1; i < 4; i++)
        if (pfns[0] && pfns[i] && pfns[i] != pfns[0] + i)
            fail = 1;
    if (write(parent_ready[1], &signal, 1) != 1 ||
        waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status))
        fail = 1;
    printf("quartet_shared_swap: %s partial_pfn=%llx/%llx full_owner=%llx swap_free=%ld/%ld\n",
           fail ? "FAIL" : "PASS", initial, restored, pfns[0],
           free_before, free_after);
    munmap(view, 4 * PAGE);
    close(pm);
    close(file);
    return fail;
}

static int fd;
static void wake_futex(atomic_int *word, int count)
{
    if (syscall(SYS_futex, word, FUTEX_WAKE, count, NULL, NULL, 0) < 0)
        atomic_store(&ctl->failed, 1);
}

static void wait_until(atomic_int *word, int minimum)
{
    int observed;

    while (!atomic_load(&ctl->failed) &&
           (observed = atomic_load_explicit(word, memory_order_acquire)) < minimum)
        if (syscall(SYS_futex, word, FUTEX_WAIT, observed, NULL, NULL, 0) < 0 &&
            errno != EAGAIN && errno != EINTR) {
            atomic_store(&ctl->failed, 1);
            break;
        }
}


static void *fault_worker(void *unused)
{
    int fragmented = getenv("QUARTET_SHARED_HOLE") != NULL;
    (void)unused;
    atomic_fetch_add(&ctl->ready, 1);
    wake_futex(&ctl->ready, 1);
    for (int round = 0; round < ROUNDS; round++) {
        volatile unsigned char *view;
        if (fragmented) {
            wait_until(&ctl->start, round + 1);
            if (atomic_load(&ctl->failed))
                return NULL;
        } else {
            wait_until(&ctl->phase, round + 1);
            if (atomic_load(&ctl->failed))
                return NULL;
        }
        view = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED,
                    fd, round * 4 * PAGE);
        if (view == MAP_FAILED) {
            atomic_store(&ctl->failed, 1);
            return NULL;
        }
        if (fragmented) {
            for (size_t page = 0; page < 4; page++)
                if (view[page * PAGE + 128] != (unsigned char)(0x50 + page))
                    atomic_store(&ctl->failed, 1);
            atomic_fetch_add(&ctl->mapped, 1);
            wake_futex(&ctl->mapped, 1);
            wait_until(&ctl->phase, round + 1);
        }
        for (int pass = 0; pass < 4 && !atomic_load(&ctl->failed); pass++) {
            for (size_t page = 0; page < 4; page++)
                if (view[page * PAGE + 128] !=
                    (unsigned char)(fragmented && page == 1 ? 0xa1 : 0x50 + page))
                    atomic_store(&ctl->failed, 1);
            if (madvise((void *)view, 4 * PAGE, MADV_DONTNEED))
                atomic_store(&ctl->failed, 1);
        }
        munmap((void *)view, 4 * PAGE);
        atomic_fetch_add(&ctl->done, 1);
        wake_futex(&ctl->done, 1);
    }
    return NULL;
}


int main(void)
{
    atomic_uint *futex_word;
    unsigned char *head;
    pthread_t workers[WORKERS];
    pid_t children[PROCESSES - 1];
    pid_t parent = getpid();
    struct timespec begin, end;
    void *fillers[ROUNDS] = {};
    int rc = 0, status;
    unsigned char byte = 0x50;
    int fragmented = getenv("QUARTET_SHARED_HOLE") != NULL;
    int file_cache = getenv("QUARTET_FILE_CACHE") != NULL;
    int assert_pfn = getenv("QUARTET_ASSERT_PFN") != NULL;
    int pagemap = assert_pfn ? open("/proc/self/pagemap", O_RDONLY) : -1;
    int pfn_unavailable = 0, pfn_mismatch = 0;

    if (assert_pfn && pagemap < 0) {
        perror("pagemap");
        return 1;
    }
    long long elapsed_ms;

    if (getenv("QUARTET_SHARED_SWAP"))
        return swap_probe();
    if (file_cache) {
        char path[] = "/tmp/quartet-shared-cache.XXXXXX";

        fd = mkstemp(path);
        if (fd >= 0 && unlink(path))
            return 1;
    } else {
        fd = memfd_create("wine-fsync", 0);
    }
    if (fd < 0) { perror("cache fd"); return 1; }
    /* Leave the first cache run incomplete, then grow each subsequent run
     * one page at a time, as Wine grows its shared fsync object. */
    if (ftruncate(fd, PAGE) || pwrite(fd, &byte, 1, 128) != 1) {
        perror("initial page"); return 1;
    }
    if (file_cache) {
        /* Drop the clean first page so the next read builds the owner
         * through regular-file readahead instead of the write path. */
        if (fdatasync(fd) || posix_fadvise(fd, 0, PAGE, POSIX_FADV_DONTNEED) ||
            pread(fd, &byte, 1, 128) != 1 || byte != 0x50) {
            perror("file cache readahead");
            return 1;
        }
    }
    ctl = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ctl == MAP_FAILED) { perror("control mmap"); return 1; }
    head = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (head == MAP_FAILED) { perror("head mmap"); return 1; }
    futex_word = (atomic_uint *)head;
    alarm(20);
    clock_gettime(CLOCK_MONOTONIC, &begin);
    for (int id = 0; id < PROCESSES - 1; id++) {
        pid_t child = fork();
        if (child < 0) { perror("fork"); return 1; }
        if (!child) {
            /* The alarm can kill the controller while children wait on
             * its futex phases; leave no orphaned stress processes. */
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
                _exit(1);
            for (int i = 0; i < WORKERS; i++)
                if (pthread_create(&workers[i], NULL, fault_worker, NULL))
                    _exit(1);
            if (!id) {
                atomic_store(&ctl->waiter, 1);
                wake_futex(&ctl->waiter, 1);
                while (!atomic_load(futex_word))
                    if (syscall(SYS_futex, futex_word, FUTEX_WAIT, 0,
                                NULL, NULL, 0) && errno != EAGAIN && errno != EINTR)
                        _exit(2);
            }
            for (int i = 0; i < WORKERS; i++)
                pthread_join(workers[i], NULL);
            _exit(atomic_load(&ctl->failed) ? 1 : 0);
        }
        children[id] = child;
    }
    for (int i = 0; i < WORKERS; i++)
        if (pthread_create(&workers[i], NULL, fault_worker, NULL))
            return 1;
    wait_until(&ctl->ready, PROCESSES * WORKERS);
    wait_until(&ctl->waiter, 1);
    for (int round = 0; round < ROUNDS && !atomic_load(&ctl->failed); round++) {
        size_t base = (size_t)round * 4 * PAGE;
        if (round && (ftruncate(fd, base + PAGE) ||
                      pwrite(fd, &byte, 1, base + 128) != 1)) {
            atomic_store(&ctl->failed, 1);
            break;
        }
        if (ftruncate(fd, base + 4 * PAGE)) {
            atomic_store(&ctl->failed, 1);
            break;
        }
        for (size_t page = 1; page < 4; page++) {
            byte = (unsigned char)(0x50 + page);
            if (pwrite(fd, &byte, 1, base + page * PAGE + 128) != 1)
                atomic_store(&ctl->failed, 1);
        }
        if (fragmented) {
            atomic_store_explicit(&ctl->start, round + 1,
                                  memory_order_release);
            wake_futex(&ctl->start, INT_MAX);
            wait_until(&ctl->mapped, (round + 1) * PROCESSES * WORKERS);
        }
        /* Reclaim can discard a cold sibling while hot fsync pages remain
         * mapped by every process. Punching and repopulating that sibling
         * forces this condition without relying on memory pressure. */
        if (fragmented) {
            unsigned char *same = NULL;
            unsigned long long before = 0, after;

            if (assert_pfn) {
                same = mmap(NULL, 4 * PAGE, PROT_READ, MAP_SHARED,
                            fd, base);
                if (same == MAP_FAILED) {
                    atomic_store(&ctl->failed, 1);
                    break;
                }
                if (same[PAGE + 128] != 0x51)
                    atomic_store(&ctl->failed, 1);
                before = mapped_pfn(pagemap, same + PAGE);
            }
            byte = 0x51;
            if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                          base + PAGE, PAGE))
                atomic_store(&ctl->failed, 1);
            /* Hold an interloper on the freed page so the new cache entry
             * cannot trivially reuse its original quartet PFN. */
            fillers[round] = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (fillers[round] == MAP_FAILED)
                atomic_store(&ctl->failed, 1);
            else
                *(volatile unsigned char *)fillers[round] = 0x71;
            byte = 0xa1;
            if (pwrite(fd, &byte, 1, base + PAGE + 128) != 1)
                atomic_store(&ctl->failed, 1);
            if (assert_pfn) {
                if (same[PAGE + 128] != 0xa1)
                    atomic_store(&ctl->failed, 1);
                after = mapped_pfn(pagemap, same + PAGE);
                if (!before || !after) {
                    pfn_unavailable++;
                    atomic_store(&ctl->failed, 1);
                } else if (before != after) {
                    pfn_mismatch++;
                    atomic_store(&ctl->failed, 1);
                }
                munmap(same, 4 * PAGE);
            }
        }
        byte = 0x50;
        atomic_store_explicit(&ctl->phase, round + 1, memory_order_release);
        wake_futex(&ctl->phase, INT_MAX);
        if (!round) {
            atomic_store(futex_word, 1);
            syscall(SYS_futex, futex_word, FUTEX_WAKE, 1, NULL, NULL, 0);
        }
        wait_until(&ctl->done, (round + 1) * PROCESSES * WORKERS);
    }
    if (atomic_load(&ctl->failed)) {
        atomic_store(&ctl->start, ROUNDS + 1);
        wake_futex(&ctl->start, INT_MAX);
        atomic_store(&ctl->phase, ROUNDS + 1);
        wake_futex(&ctl->phase, INT_MAX);
        atomic_store(futex_word, 1);
        syscall(SYS_futex, futex_word, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    for (int i = 0; i < WORKERS; i++) pthread_join(workers[i], NULL);
    for (int i = 0; i < PROCESSES - 1; i++)
        if (waitpid(children[i], &status, 0) != children[i] ||
            !WIFEXITED(status) || WEXITSTATUS(status))
            rc = 1;
    rc |= atomic_load(&ctl->failed) || atomic_load(futex_word) != 1;
    clock_gettime(CLOCK_MONOTONIC, &end);
    alarm(0);
    if (pagemap >= 0)
        close(pagemap);
    elapsed_ms = (long long)(end.tv_sec - begin.tv_sec) * 1000 +
                 (end.tv_nsec - begin.tv_nsec) / 1000000;
    rc |= elapsed_ms > 5000;
    printf("quartet_shared_rehome: %s elapsed_ms=%lld processes=%d workers=%d rounds=%d data_failed=%d pfn_unavailable=%d pfn_mismatch=%d time_failed=%d file_cache=%d\n",
           rc ? "FAIL" : "PASS",
           elapsed_ms, PROCESSES, PROCESSES * WORKERS, ROUNDS,
           atomic_load(&ctl->failed), pfn_unavailable, pfn_mismatch,
           elapsed_ms > 5000, file_cache);
    for (int i = 0; i < ROUNDS; i++)
        if (fillers[i] && fillers[i] != MAP_FAILED)
            munmap(fillers[i], PAGE);
    munmap(head, PAGE);
    munmap(ctl, PAGE);
    close(fd);
    return rc;
}
