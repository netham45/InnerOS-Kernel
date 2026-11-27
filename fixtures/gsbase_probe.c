/* GS-base fidelity probe (Wine/x86-64 keeps the TEB in %gs; CoreCLR reads it on every managed->native transition): N threads each ARCH_SET_GS to a private block
 * {id, ~id}, then loop reading %gs:0/%gs:8 interleaved with syscalls (sched_yield, futex timeout, nanosleep, getpid) while a signaller thread sends them SIGUSR1/SIGUSR2
 * (handler re-checks gs, and with -r re-sets it with arch_prctl the way Wine's handlers do).  Any thread seeing another thread's block, or a torn {id,~id}, fails.
 * usage: gsbase_probe [seconds=5] [threads=6] [-r]   build: gcc -O2 -pthread -o gsbase_probe gsbase_probe.c   prints GSBASE_RESULT PASS|FAIL */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <asm/prctl.h>
#define MAXT 32
struct blk { uint64_t id, nid; uint64_t pad[6]; } __attribute__((aligned(64)));
static struct blk B[MAXT];
static pthread_t TH[MAXT]; static volatile pid_t TID[MAXT];
static volatile int stop, reset_in_handler, nthr;
static volatile unsigned long bad[MAXT], iters[MAXT], sigcnt[MAXT], torn[MAXT];
static __thread int my;
static inline uint64_t gs0(void) { uint64_t v; __asm__ volatile("movq %%gs:0,%0" : "=r"(v)); return v; }
static inline uint64_t gs8(void) { uint64_t v; __asm__ volatile("movq %%gs:8,%0" : "=r"(v)); return v; }
static void handler(int s) { (void)s; int i = my; sigcnt[i]++; if (gs0() != B[i].id || gs8() != B[i].nid) bad[i]++; if (reset_in_handler) syscall(SYS_arch_prctl, ARCH_SET_GS, &B[i]); }
static void *worker(void *a)
{
    int i = (int)(intptr_t)a; my = i; B[i].id = 0x1000 + i; B[i].nid = ~B[i].id; TID[i] = (pid_t)syscall(SYS_gettid);
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, &B[i])) { fprintf(stderr, "arch_prctl SET_GS failed\n"); bad[i]++; return NULL; }
    uint32_t fx = 0; struct timespec ts1 = {0, 1000};
    while (!stop) {
        for (int k = 0; k < 50; k++) { uint64_t a0 = gs0(), a8 = gs8(); iters[i]++; if (a0 != B[i].id || a8 != B[i].nid) { if (a0 == (uint64_t)(0x1000 + 0) || a0 >= 0x1000) bad[i]++; else torn[i]++; } }
        switch (iters[i] & 7) {
        case 0: syscall(SYS_sched_yield); break;
        case 1: syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 1, &ts1, NULL, 0); break;
        case 2: nanosleep(&ts1, NULL); break;
        case 3: syscall(SYS_getpid); break;
        default: break;
        }
        if (gs0() != B[i].id) bad[i]++;
    }
    return NULL;
}
int main(int argc, char **argv)
{
    int secs = 5; nthr = 6;
    for (int i = 1, n = 0; i < argc; i++) { if (!strcmp(argv[i], "-r")) reset_in_handler = 1; else if (n++ == 0) secs = atoi(argv[i]); else nthr = atoi(argv[i]); }
    if (nthr > MAXT) nthr = MAXT;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = handler; sigaction(SIGUSR1, &sa, NULL); sigaction(SIGUSR2, &sa, NULL);
    for (int i = 0; i < nthr; i++) pthread_create(&TH[i], NULL, worker, (void *)(intptr_t)i);
    usleep(100000);
    time_t t0 = time(NULL); unsigned k = 0;
    while (time(NULL) - t0 < secs) { int i = (int)(k++ % (unsigned)nthr); if (TID[i]) syscall(SYS_tgkill, getpid(), TID[i], (k & 1) ? SIGUSR1 : SIGUSR2); usleep(100); }
    stop = 1; unsigned long tb = 0, tt = 0, ti = 0, ts = 0;
    for (int i = 0; i < nthr; i++) { pthread_join(TH[i], NULL); tb += bad[i]; tt += torn[i]; ti += iters[i]; ts += sigcnt[i]; }
    printf("threads=%d iterations=%lu signals=%lu wrong_gs=%lu torn=%lu reset_in_handler=%d\n", nthr, ti, ts, tb, tt, reset_in_handler);
    printf("GSBASE_RESULT %s\n", (tb || tt) ? "FAIL" : "PASS"); return (tb || tt) != 0;
}
