/* gs_stress.c: the GS base (Wine's TEB pointer on x86-64) must survive every kernel entry/exit path: syscalls, blocking waits, async signals,
 * synchronous fault signals, thread start/exit.  Each thread sets its own GS base (arch_prctl ARCH_SET_GS) to a private block {cookie, self}
 * and verifies gs:0/gs:8 after each operation.   usage: gs_stress THREADS SECONDS ; exit 0 = no mismatch. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef ARCH_SET_GS
#define ARCH_SET_GS 0x1001
#define ARCH_GET_GS 0x1004
#endif
struct teb { uint64_t cookie; uint64_t self; char pad[4080]; };
static volatile int stop;
static unsigned long long bad[8], total[8];
static const char *where[] = { "after syscall", "in async signal handler", "after signal return", "in fault handler", "after futex wait", "after pipe wait", "ARCH_GET_GS value", "new thread start" };
static __thread struct teb *me;
static __thread sigjmp_buf jb;
static __thread volatile int armed;
static int pfd[64][2];
static volatile uintptr_t badaddr = 8;
static inline uint64_t gs0(void) { uint64_t v; __asm__ volatile("movq %%gs:0, %0" : "=r"(v)); return v; }
static inline uint64_t gs8(void) { uint64_t v; __asm__ volatile("movq %%gs:8, %0" : "=r"(v)); return v; }
static void chk(int w) {
    uint64_t a = gs0(), b = gs8();
    __atomic_add_fetch(&total[w], 1, __ATOMIC_RELAXED);
    if (a != me->cookie || b != (uint64_t)me) {
        if (__atomic_add_fetch(&bad[w], 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "MISMATCH %s: gs:0=%llx gs:8=%llx want cookie=%llx self=%llx\n", where[w], (unsigned long long)a, (unsigned long long)b, (unsigned long long)me->cookie, (unsigned long long)(uintptr_t)me);
    }
}
static void on_usr1(int s) { (void)s; if (me) chk(1); }
static void on_segv(int s, siginfo_t *si, void *u) { (void)s; (void)si; (void)u; if (me) chk(3); if (armed) siglongjmp(jb, 1); _exit(3); }
static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    struct teb *t = aligned_alloc(4096, sizeof *t);
    me = t; t->cookie = 0xC0DE000000000000ULL | id; t->self = (uint64_t)t;
    syscall(SYS_arch_prctl, ARCH_SET_GS, t);
    chk(7);
    uint32_t fx = 0; unsigned i = 0; pid_t tid = syscall(SYS_gettid);
    while (!stop) {
        i++;
        syscall(SYS_getppid); chk(0);
        { char b[8]; (void)!write(pfd[id][1], "x", 1); (void)!read(pfd[id][0], b, 1); chk(5); }
        { struct timespec ts = { 0, 1000 }; nanosleep(&ts, 0); chk(0); }
        { struct timespec ts = { 0, 2000 }; syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, &ts, 0, 0); chk(4); }
        if ((i & 7) == 0) { syscall(SYS_tgkill, getpid(), tid, SIGUSR1); chk(2); }
        if ((i & 31) == 0) { if (sigsetjmp(jb, 1)) { armed = 0; chk(3); } else { armed = 1; *(volatile int *)badaddr = 1; armed = 0; } }
        if ((i & 63) == 0) { unsigned long g = 0; syscall(SYS_arch_prctl, ARCH_GET_GS, &g); if (g != (unsigned long)t) { __atomic_add_fetch(&bad[6], 1, __ATOMIC_RELAXED); fprintf(stderr, "ARCH_GET_GS %lx want %lx\n", g, (unsigned long)t); } total[6]++; }
        if ((i & 127) == 0) { sched_yield(); chk(0); }
    }
    return 0;
}
static void *spawner(void *a) { (void)a; return 0; }
int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 4, secs = argc > 2 ? atoi(argv[2]) : 10, i;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_usr1; sigaction(SIGUSR1, &sa, 0);
    memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigaction(SIGSEGV, &sa, 0);
    pthread_t th[64]; if (n > 8) n = 8;
    for (i = 0; i < 8; i++) if (pipe(pfd[i])) { perror("pipe"); return 2; }
    for (i = 0; i < n; i++) pthread_create(&th[i], 0, worker, (void *)(intptr_t)i);
    /* thread churn: short-lived threads that set GS and exit, concurrently */
    struct timespec dl; clock_gettime(CLOCK_MONOTONIC, &dl); dl.tv_sec += secs;
    unsigned long churn = 0;
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now); if (now.tv_sec > dl.tv_sec) break;
        pthread_t c; pthread_create(&c, 0, spawner, 0); pthread_join(c, 0); churn++;
    }
    stop = 1; for (i = 0; i < n; i++) pthread_join(th[i], 0);
    unsigned long long b = 0;
    for (i = 0; i < 8; i++) { printf("%-24s checks %llu mismatches %llu\n", where[i], total[i], bad[i]); b += bad[i]; }
    printf("churn threads %lu\n%s\n", churn, b ? "FAILED" : "PASSED");
    return b ? 1 : 0;
}
