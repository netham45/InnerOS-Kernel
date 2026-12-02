/* SPDX-License-Identifier: MIT */
/* A blocked pselect must refault reclaimed and COW fd_sets before copy-out. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct probe {
    atomic_int ready;
    int pipefd[2];
    int result, error, bit;
    void *page;
};

static int swapped(void *page)
{
    unsigned long long entry = 0;
    const long pagesize = sysconf(_SC_PAGESIZE);
    const off_t offset = ((uintptr_t)page / (uintptr_t)pagesize) * sizeof(entry);
    const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || pread(fd, &entry, sizeof(entry), offset) != sizeof(entry)) {
        perror("read pagemap");
        exit(1);
    }
    close(fd);
    return (entry >> 62) & 1;
}

static void *waiter(void *arg)
{
    struct probe *p = arg;
    struct {
        fd_set in __attribute__((aligned(4096)));
        fd_set except __attribute__((aligned(4096)));
    } sets;
    FD_ZERO(&sets.in);
    FD_ZERO(&sets.except);
    FD_SET(p->pipefd[0], &sets.in);
    p->page = &sets;
    atomic_store_explicit(&p->ready, 1, memory_order_release);
    p->result = pselect(p->pipefd[0] + 1, &sets.in, NULL, &sets.except, NULL, NULL);
    p->error = errno;
    p->bit = FD_ISSET(p->pipefd[0], &sets.in);
    return NULL;
}

enum { RACE_ROUNDS = 128 };

struct race_probe {
    atomic_int ready, done, failed, stop;
    int pipefd[2], result, error, forced;
    uintptr_t page_addr;
};

static void *race_waiter(void *arg)
{
    struct race_probe *r = arg;
    struct {
        fd_set in __attribute__((aligned(4096)));
        fd_set except __attribute__((aligned(4096)));
    } sets;
    r->page_addr = (uintptr_t)&sets.in;
    for (int i = 0; i < RACE_ROUNDS; i++) {
        if (atomic_load(&r->failed))
            return NULL;
        FD_ZERO(&sets.in);
        FD_ZERO(&sets.except);
        FD_SET(r->pipefd[0], &sets.in);
        atomic_store_explicit(&r->ready, i + 1, memory_order_release);
        r->result = pselect(r->pipefd[0] + 1, &sets.in, NULL,
                            &sets.except, NULL, NULL);
        r->error = errno;
        if (r->result != 1 || !FD_ISSET(r->pipefd[0], &sets.in)) {
            atomic_store(&r->failed, i + 1);
            return NULL;
        }
        char byte;
        if (read(r->pipefd[0], &byte, 1) != 1) {
            atomic_store(&r->failed, i + 1);
            return NULL;
        }
        atomic_store_explicit(&r->done, i + 1, memory_order_release);
    }
    return NULL;
}

static void *mapping_churn(void *arg)
{
    struct race_probe *r = arg;
    while (!atomic_load(&r->stop)) {
        char *area = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (area == MAP_FAILED)
            continue;
        area[0] = 1;
        area[(1 << 20) - 1] = 2;
        if (mprotect(area, 1 << 20, PROT_READ) ||
            mprotect(area, 1 << 20, PROT_READ | PROT_WRITE) ||
            madvise(area, 1 << 20, MADV_DONTNEED))
            atomic_store(&r->failed, -1);
        munmap(area, 1 << 20);
    }
    return NULL;
}

static int race_copyout(void)
{
    struct race_probe r = {0};
    pthread_t waiter_thread, churn_thread;
    struct timespec pause = { .tv_nsec = 1000000 };
    if (pipe(r.pipefd) || pthread_create(&waiter_thread, NULL, race_waiter, &r) ||
        pthread_create(&churn_thread, NULL, mapping_churn, &r)) {
        perror("race setup");
        return 1;
    }
    for (int i = 0; i < RACE_ROUNDS && !atomic_load(&r.failed); i++) {
        while (atomic_load_explicit(&r.ready, memory_order_acquire) < i + 1 &&
               !atomic_load(&r.failed))
            nanosleep(&pause, NULL);
        if (atomic_load(&r.failed))
            break;
        pause.tv_nsec = 2000000;
        nanosleep(&pause, NULL);
        pause.tv_nsec = 1000000;
        int swapped_now = 0;
        for (int j = 0; j < 32 && !swapped_now; j++) {
            if (madvise((void *)r.page_addr, 4096, MADV_PAGEOUT)) {
                perror("race MADV_PAGEOUT");
                atomic_store(&r.failed, -1);
                break;
            }
            swapped_now = swapped((void *)r.page_addr);
        }
        r.forced += swapped_now;
        if (write(r.pipefd[1], "x", 1) != 1) {
            perror("race wake");
            atomic_store(&r.failed, -1);
            break;
        }
        for (int j = 0; j < 8 &&
             atomic_load_explicit(&r.done, memory_order_acquire) < i + 1 &&
             !atomic_load(&r.failed); j++)
            madvise((void *)r.page_addr, 4096, MADV_PAGEOUT);
        while (atomic_load_explicit(&r.done, memory_order_acquire) < i + 1 &&
               !atomic_load(&r.failed))
            nanosleep(&pause, NULL);
    }
    atomic_store(&r.stop, 1);
    if (atomic_load(&r.failed) && write(r.pipefd[1], "x", 1) != 1)
        perror("race cleanup wake");
    pthread_join(churn_thread, NULL);
    pthread_join(waiter_thread, NULL);
    printf("pselect-race rounds=%d swapped=%d failed=%d result=%d errno=%d\n",
           RACE_ROUNDS, r.forced, atomic_load(&r.failed), r.result, r.error);
    close(r.pipefd[0]);
    close(r.pipefd[1]);
    return atomic_load(&r.failed) ? 1 : r.forced == 0 ? 2 : 0;
}

struct cow_probe {
    atomic_int ready;
    int pipefd[2], result, error, bit;
    uintptr_t in_addr, except_addr;
};

static void *cow_waiter(void *arg)
{
    struct cow_probe *p = arg;
    struct {
        fd_set in, except;
    } sets __attribute__((aligned(4096)));
    FD_ZERO(&sets.in);
    FD_ZERO(&sets.except);
    FD_SET(p->pipefd[0], &sets.in);
    p->in_addr = (uintptr_t)&sets.in;
    p->except_addr = (uintptr_t)&sets.except;
    atomic_store_explicit(&p->ready, 1, memory_order_release);
    p->result = pselect(p->pipefd[0] + 1, &sets.in, NULL, &sets.except, NULL, NULL);
    p->error = errno;
    p->bit = FD_ISSET(p->pipefd[0], &sets.in);
    return NULL;
}

static int cow_copyout(void)
{
    struct cow_probe p = {0};
    pthread_t thread;
    int child_gate[2];
    struct timespec pause = { .tv_nsec = 1000000 };
    if (pipe(p.pipefd) || pipe(child_gate) ||
        pthread_create(&thread, NULL, cow_waiter, &p)) {
        perror("COW setup");
        return 1;
    }
    while (!atomic_load_explicit(&p.ready, memory_order_acquire))
        nanosleep(&pause, NULL);
    if ((p.in_addr & ~(uintptr_t)4095) != (p.except_addr & ~(uintptr_t)4095) ||
        p.except_addr - p.in_addr != sizeof(fd_set)) {
        fputs("COW fixture did not place both fd_sets on the same stack page\n", stderr);
        return 1;
    }
    pause.tv_nsec = 100000000;
    nanosleep(&pause, NULL);
    pid_t child = fork();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (child == 0) {
        char byte;
        close(child_gate[1]);
        _exit(read(child_gate[0], &byte, 1) == 1 ? 0 : 1);
    }
    close(child_gate[0]);
    if (write(p.pipefd[1], "x", 1) != 1) {
        perror("COW wake");
        return 1;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    int joined = pthread_timedjoin_np(thread, NULL, &until);
    int gate_status = write(child_gate[1], "x", 1);
    close(child_gate[1]);
    int status = 0;
    if (waitpid(child, &status, 0) != child)
        return 1;
    printf("pselect-cow same_page=1 n=%d result=%d errno=%d bit=%d\n",
           p.pipefd[0] + 1, p.result, p.error, p.bit);
    close(p.pipefd[0]);
    close(p.pipefd[1]);
    return joined || gate_status != 1 || !WIFEXITED(status) ||
           WEXITSTATUS(status) != 0 || p.result != 1 || !p.bit;
}

int main(void)
{
    struct probe p = {0};
    pthread_t thread;
    struct timespec pause = { .tv_nsec = 1000000 };
    const long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize != 4096 || pipe(p.pipefd) || pthread_create(&thread, NULL, waiter, &p)) {
        perror("setup");
        return 1;
    }
    while (!atomic_load_explicit(&p.ready, memory_order_acquire))
        nanosleep(&pause, NULL);
    /* The input and exception fd_sets live on separate aligned stack pages:
     * pselect pins its last input page while sleeping, but not the first. */
    pause.tv_nsec = 100000000;
    nanosleep(&pause, NULL);
    if (swapped(p.page)) {
        fputs("stack page unexpectedly absent before PAGEOUT\n", stderr);
        return 1;
    }
    int forced = 0;
    for (int i = 0; i < 32 && !forced; i++) {
        if (madvise(p.page, (size_t)pagesize, MADV_PAGEOUT)) {
            perror("MADV_PAGEOUT");
            return 1;
        }
        forced = swapped(p.page);
        if (!forced) {
            pause.tv_nsec = 1000000;
            nanosleep(&pause, NULL);
        }
    }
    if (write(p.pipefd[1], "x", 1) != 1) {
        perror("wake");
        return 1;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    if (pthread_timedjoin_np(thread, NULL, &until)) {
        fputs("pselect did not wake within five seconds\n", stderr);
        return 1;
    }
    printf("pselect-stack-pageout forced=%d n=%d result=%d errno=%d bit=%d\n",
           forced, p.pipefd[0] + 1, p.result, p.error, p.bit);
    close(p.pipefd[0]);
    close(p.pipefd[1]);
    if (p.result != 1 || !p.bit) {
        fputs("FAIL: user fd_set copy-out did not survive select wake\n", stderr);
        return 1;
    }
    if (forced)
        puts("PASS: swapped user fd_set faulted in before pselect copy-out");
    else
        puts("INFO: one-shot page remained pinned; race phase requires physical swap-out");
    if (cow_copyout()) {
        fputs("FAIL: same-page fd_set COW after fork broke pselect copy-out\n", stderr);
        return 1;
    }
    puts("PASS: same-page fd_sets survived fork COW across pselect sleep");
    int race = race_copyout();
    if (race) {
        fputs(race == 2
              ? "INCONCLUSIVE: no input stack page reached physical swap\n"
              : "FAIL: pselect lost a user fd_set during concurrent pageout and mmap churn\n",
              stderr);
        return 1;
    }
    puts("PASS: concurrent pageout and mmap churn retained pselect copy-out");
    return 0;
}
