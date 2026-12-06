/* A shared fsync page must stay coherent when a sibling cache page is
 * punched and reallocated while another process maps the quartet. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096
#define ROUNDS 128

struct shared {
    atomic_int sequence;
    atomic_int acknowledged;
};

static void wake(atomic_int *word)
{
    if (syscall(SYS_futex, word, FUTEX_WAKE, 1, NULL, NULL, 0) < 0)
        abort();
}

static void await(atomic_int *word, int value)
{
    int seen;
    while ((seen = atomic_load_explicit(word, memory_order_acquire)) < value) {
        if (syscall(SYS_futex, word, FUTEX_WAIT, seen, NULL, NULL, 0) < 0 &&
            errno != EINTR && errno != EAGAIN)
            abort();
    }
}

int main(void)
{
    struct shared *shared;
    volatile uint32_t *payload;
    char *view;
    int fd, status, fail = 0;
    pid_t child;
    pid_t parent = getpid();
    struct timespec start, end;
    long elapsed_ms;

    alarm(10);
    fd = memfd_create("quartet-shared-hole", 0);
    if (fd < 0 || ftruncate(fd, 4 * PAGE)) {
        perror("memfd/ftruncate");
        return 1;
    }
    view = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    shared = (struct shared *)view;
    payload = (volatile uint32_t *)(view + 2 * PAGE);
    view[PAGE] = 1;
    *payload = 0;
    view[3 * PAGE] = 1;
    if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                  2 * PAGE, PAGE)) {
        perror("punch hole");
        return 1;
    }
    *payload = 0;
    clock_gettime(CLOCK_MONOTONIC, &start);
    child = fork();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (!child) {
        char *other = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fd, 0);
        struct shared *remote;
        volatile uint32_t *data;
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(2);
        if (other == MAP_FAILED)
            _exit(2);
        remote = (struct shared *)other;
        data = (volatile uint32_t *)(other + 2 * PAGE);
        for (int i = 1; i <= ROUNDS; i++) {
            await(&remote->sequence, i);
            if (*data != (uint32_t)i)
                _exit(3);
            atomic_store_explicit(&remote->acknowledged, i,
                                  memory_order_release);
            wake(&remote->acknowledged);
            if (!(i % 8))
                madvise(other, 4 * PAGE, MADV_DONTNEED);
        }
        _exit(0);
    }
    for (int i = 1; i <= ROUNDS; i++) {
        *payload = (uint32_t)i;
        atomic_store_explicit(&shared->sequence, i, memory_order_release);
        wake(&shared->sequence);
        await(&shared->acknowledged, i);
        if (!(i % 8))
            madvise(view, 4 * PAGE, MADV_DONTNEED);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status))
        fail = 1;
    clock_gettime(CLOCK_MONOTONIC, &end);
    elapsed_ms = (end.tv_sec - start.tv_sec) * 1000 +
                 (end.tv_nsec - start.tv_nsec) / 1000000;
    printf("quartet_shared_hole: %s elapsed_ms=%ld rounds=%d\n",
           fail ? "FAIL" : "PASS", elapsed_ms, ROUNDS);
    munmap(view, 4 * PAGE);
    close(fd);
    return fail;
}
