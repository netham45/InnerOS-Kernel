/* guard_grow.c: Wine-style stack growth.  Each thread runs on its OWN stack (a PROT_NONE reservation, only the top is RW) via makecontext/swapcontext;
 * deep recursion faults on the guard region, a SA_ONSTACK SIGSEGV handler commits the next chunk with mprotect(PROT_READ|PROT_WRITE) and RETURNS (the faulting
 * instruction is retried).  Fresh (never written) stack memory must read zero; data written in higher frames must stay intact; after the round the stack is
 * decommitted with mmap(MAP_FIXED|PROT_NONE) and the next round must again see zero.  usage: guard_grow THREADS SECONDS [chunk_pages=62] ; exit 0 = ok. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#define PG 4096UL
#define STK (4UL << 20)
static volatile int stop; static size_t chunk_pages = 62;
static unsigned long long faults, rounds, bad_zero, bad_data, grown;
struct tl { unsigned char *lo; unsigned char *committed_lo; ucontext_t main_uc, run_uc; stack_t alt; };
static __thread struct tl *T;
static void on_segv(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)uc;
    unsigned char *a = (unsigned char *)si->si_addr;
    if (!T || a < T->lo || a >= T->committed_lo) _exit(3);
    size_t n = chunk_pages * PG; unsigned char *nl = (unsigned char *)((uintptr_t)a & ~(PG - 1));
    if (nl + n > T->committed_lo) nl = T->committed_lo - n; else nl = (unsigned char *)((uintptr_t)nl & ~(PG - 1)) - 0;
    if (nl < T->lo) nl = T->lo;
    if (mprotect(nl, (size_t)(T->committed_lo - nl), PROT_READ | PROT_WRITE)) _exit(4);
    T->committed_lo = nl; __atomic_add_fetch(&faults, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&grown, 1, __ATOMIC_RELAXED);
}
static __attribute__((noinline)) void deep(int depth, int max)
{
    volatile unsigned char buf[6000];
    volatile uint64_t *q = (volatile uint64_t *)buf;
    for (size_t i = 8; i < 4000 / 8; i++) if (q[i]) { __atomic_add_fetch(&bad_zero, 1, __ATOMIC_RELAXED); if (bad_zero < 4) fprintf(stderr, "NONZERO fresh stack depth %d off %zu val %llx\n", depth, i * 8, (unsigned long long)q[i]); break; }
    for (size_t i = 0; i < 6000; i++) buf[i] = (unsigned char)(depth * 31 + 7);
    if (depth < max) deep(depth + 1, max);
    for (size_t i = 0; i < 6000; i += 97) if (buf[i] != (unsigned char)(depth * 31 + 7)) { __atomic_add_fetch(&bad_data, 1, __ATOMIC_RELAXED); if (bad_data < 4) fprintf(stderr, "DATA lost depth %d off %zu\n", depth, i); break; }
}
static void entry(unsigned lo, unsigned hi) { (void)lo; (void)hi; deep(0, 250); }
static void *worker(void *arg)
{
    struct tl t; memset(&t, 0, sizeof t); T = &t; unsigned seed = (unsigned)(uintptr_t)arg + 1;
    t.alt.ss_sp = malloc(64 * 1024); t.alt.ss_size = 64 * 1024; sigaltstack(&t.alt, 0);
    while (!stop) {
        t.lo = mmap(NULL, STK, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (t.lo == MAP_FAILED) { perror("mmap"); exit(2); }
        t.committed_lo = t.lo + STK - 4 * PG;
        mprotect(t.committed_lo, 4 * PG, PROT_READ | PROT_WRITE);
        getcontext(&t.run_uc); t.run_uc.uc_stack.ss_sp = t.lo; t.run_uc.uc_stack.ss_size = STK; t.run_uc.uc_link = &t.main_uc;
        makecontext(&t.run_uc, (void (*)(void))entry, 2, 0, 0);
        swapcontext(&t.main_uc, &t.run_uc);
        __atomic_add_fetch(&rounds, 1, __ATOMIC_RELAXED);
        if (rand_r(&seed) & 1) { mmap(t.lo, STK, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); /* decommit, then reuse the SAME VA */
            t.committed_lo = t.lo + STK - 4 * PG; mprotect(t.committed_lo, 4 * PG, PROT_READ | PROT_WRITE);
            getcontext(&t.run_uc); t.run_uc.uc_stack.ss_sp = t.lo; t.run_uc.uc_stack.ss_size = STK; t.run_uc.uc_link = &t.main_uc;
            makecontext(&t.run_uc, (void (*)(void))entry, 2, 0, 0); swapcontext(&t.main_uc, &t.run_uc); __atomic_add_fetch(&rounds, 1, __ATOMIC_RELAXED); }
        munmap(t.lo, STK);
    }
    return 0;
}
int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 4, secs = argc > 2 ? atoi(argv[2]) : 10; if (argc > 3) chunk_pages = atoi(argv[3]);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigaction(SIGSEGV, &sa, 0);
    pthread_t th[32]; for (int i = 0; i < n; i++) pthread_create(&th[i], 0, worker, (void *)(uintptr_t)i);
    struct timespec ts = { secs, 0 }; nanosleep(&ts, 0); stop = 1;
    for (int i = 0; i < n; i++) pthread_join(th[i], 0);
    printf("rounds %llu growth-faults %llu nonzero %llu datalost %llu\n%s\n", rounds, faults, bad_zero, bad_data, (bad_zero || bad_data) ? "FAILED" : "PASSED");
    return (bad_zero || bad_data) ? 1 : 0;
}
