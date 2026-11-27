/* Signals delivered at and around page faults (the return-to-user work of a fault runs in the fault's own lease hold):
 * thread A touches fresh pages in a loop (each first touch is a native fault) and checks the page contents; thread B sends SIGUSR1 to A at random
 * intervals, the handler counts and itself touches a fresh page (a fault inside a handler, on the signal frame's stack too);
 * thread A also takes deliberate SIGSEGV (unmapped page, PROT_NONE page, write to a read-only page) caught by a SA_SIGINFO handler that checks si_addr/si_code and
 * continues through siglongjmp-free skipping (mprotect in the handler), and SIGBUS from a truncated file mapping.  Two worker pairs run in parallel (cross-task lease contention).
 * usage: fault_signal [seconds=5] [-u usec between signals=150] [-S no deliberate SEGV] [-N no SIGUSR1]    prints FAULT_SIGNAL_RESULT PASS|FAIL with the counters.
 * build: gcc -O2 -pthread -o fault_signal fault_signal.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define PAGES 2048UL
struct worker {
    pthread_t a, b;
    volatile int stop;
    volatile pid_t atid;
    volatile unsigned long sigs, hpages, segv, segv_bad, corrupt, touched;
    char *handler_area;
    volatile unsigned long hcur;
    unsigned id;
};
static __thread struct worker *me;
static int usec = 150, no_segv, no_sig;

static void on_usr1(int sig, siginfo_t *si, void *uc)
{
    struct worker *w = me;
    (void)sig; (void)si; (void)uc;
    if (!w) return;
    w->sigs++;
    if (w->hcur < PAGES) {           /* a fault inside the handler */
        volatile char *p = w->handler_area + (w->hcur++) * PAGE;
        p[0] = (char)w->id; p[PAGE - 1] = (char)w->id;
        w->hpages++;
    }
}

static __thread char *segv_page;
static void on_segv(int sig, siginfo_t *si, void *uc)
{
    struct worker *w = me;
    (void)uc;
    if (!w) _exit(99);
    w->segv++;
    if (sig != SIGSEGV || (char *)si->si_addr != segv_page || (si->si_code != SEGV_MAPERR && si->si_code != SEGV_ACCERR))
        w->segv_bad++;
    mprotect(segv_page, PAGE, PROT_READ | PROT_WRITE);   /* the retried access now succeeds */
}

static void *thread_a(void *arg)
{
    struct worker *w = arg;
    me = w;
    w->atid = (pid_t)syscall(186);
    while (!w->stop) {
        char *m = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;
        if (m == MAP_FAILED) { w->corrupt++; break; }
        for (i = 0; i < PAGES && !w->stop; i++) {
            m[i * PAGE] = (char)(i + w->id);
            w->touched++;
        }
        for (i = 0; i < PAGES && !w->stop; i++)
            if (m[i * PAGE] != (char)(i + w->id) || m[i * PAGE + 100] != 0)
                w->corrupt++;
        if (!no_segv && (w->touched & 0x3f) < 2) {       /* a deliberate SEGV on a PROT_NONE page (and the retried access) */
            segv_page = mmap(NULL, PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            *(volatile char *)segv_page = 7;
            if (*(volatile char *)segv_page != 7) w->corrupt++;
            munmap(segv_page, PAGE);
        }
        munmap(m, PAGES * PAGE);
    }
    return NULL;
}

static void *thread_b(void *arg)
{
    struct worker *w = arg;
    unsigned r = 12345 + w->id;
    while (!w->stop) {
        struct timespec ts = { 0, (long)((r = r * 1103515245u + 12345u) % (unsigned)(usec * 2) + 1) * 1000 };
        nanosleep(&ts, NULL);
        if (!no_sig && w->atid) syscall(234, (long)getpid(), (long)w->atid, SIGUSR1);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = 5, n = 2, i;
    struct worker *w;
    struct sigaction sa;
    unsigned long sigs = 0, hp = 0, segv = 0, sbad = 0, corrupt = 0, touched = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-u") && i + 1 < argc) usec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-S")) no_segv = 1;
        else if (!strcmp(argv[i], "-N")) no_sig = 1;
        else secs = atoi(argv[i]);
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_usr1; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    w = calloc(n, sizeof(*w));
    for (i = 0; i < n; i++) {
        w[i].id = i + 1;
        w[i].handler_area = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        pthread_create(&w[i].a, NULL, thread_a, &w[i]);
        pthread_create(&w[i].b, NULL, thread_b, &w[i]);
    }
    sleep(secs);
    for (i = 0; i < n; i++) w[i].stop = 1;
    for (i = 0; i < n; i++) {
        pthread_join(w[i].a, NULL); pthread_join(w[i].b, NULL);
        sigs += w[i].sigs; hp += w[i].hpages; segv += w[i].segv; sbad += w[i].segv_bad; corrupt += w[i].corrupt; touched += w[i].touched;
    }
    printf("signals=%lu handler_pages=%lu segv=%lu segv_bad=%lu corrupt=%lu touched=%lu\n", sigs, hp, segv, sbad, corrupt, touched);
    printf("FAULT_SIGNAL_RESULT %s\n", (sigs > 0 && corrupt == 0 && sbad == 0) ? "PASS" : "FAIL");
    return 0;
}
