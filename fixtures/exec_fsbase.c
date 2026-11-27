/* exec_fsbase: does a freshly exec'd process keep the %fs base it sets with arch_prctl(ARCH_SET_FS)?
 *
 * Reproduces the "gpgv segfault at 0x10 in ld-linux ip+0x13eeb" (mov %fs:0x10,%rbx right after TLS_INIT_TP's arch_prctl) class:
 * the child (this same static binary, --child) sets fs base to a private block, then immediately reads %fs:0x10 (== block->self) in
 * a tight assembly sequence, checks %fs:0x10 again after a few more syscalls, and exits 0 (ok), 11 (first read saw base 0 / wrong
 * value), or 12 (later read wrong).  A user-mode fault (fs base 0 -> read of 0x10) shows up as the child dying of SIGSEGV.
 *
 * The parent runs WORKERS concurrent spawners, each spawning COUNT children (self --child, plus optionally a dynamically linked
 * /bin/true every Nth), under background CPU/fork/wake load threads, and reports totals: ok / bad-first / bad-later / SIGSEGV / other.
 *
 * "-s THREADS -n CALLS" instead hammers arch_prctl(ARCH_SET_FS)+%fs:0 check from THREADS threads (no exec) under the same load.
 * Usage: exec_fsbase [-w WORKERS=4] [-n COUNT=2000] [-l LOADERS=2] [-d DYNEVERY=4] [-t SECONDS]   (-t: run until time, ignore -n)
 * Exit 0 only if every child was ok.  Build: gcc -O2 -fno-stack-protector -static -pthread exec_fsbase.c -o exec_fsbase
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* setfs_loop(n, blk, bad, orig_fs): n times arch_prctl(ARCH_SET_FS, &blk[i&1]) then check %fs:0 == &blk[i&1] (blk[k].self preset); mismatches
 * bump *bad.  No libc and no TLS access inside (the thread's own %fs is replaced for the duration): the base is restored from orig_fs on exit. */
void setfs_loop(long n, uint64_t *blk, long *bad, uint64_t orig_fs);
__asm__(
    ".text\n.globl setfs_loop\n.type setfs_loop,@function\nsetfs_loop:\n"
    "  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  mov %rdi,%r12\n  mov %rsi,%r13\n  mov %rdx,%r14\n  mov %rcx,%r15\n"
    "1:\n"
    "  mov %r12,%rbx\n  and $1,%rbx\n  shl $6,%rbx\n  add %r13,%rbx\n"    /* rbx = &blk[(i&1)*8] */
    "  mov $158,%eax\n  mov $0x1002,%edi\n  mov %rbx,%rsi\n  syscall\n"
    "  mov %fs:0,%rax\n  cmp %rbx,%rax\n  je 2f\n  lock incq (%r14)\n"
    "2:\n  dec %r12\n  jnz 1b\n"
    "  mov $158,%eax\n  mov $0x1002,%edi\n  mov %r15,%rsi\n  syscall\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbx\n  ret\n"
    ".size setfs_loop,.-setfs_loop\n");

static _Atomic long n_setfs_bad, n_setfs_calls;
static long g_setfs_n = 200000;
static void *setfs_thread(void *a)
{
    (void)a;
    uint64_t blk[16] __attribute__((aligned(64)));
    uint64_t orig = 0;
    syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, &orig);
    blk[0] = (uint64_t)&blk[0]; blk[8] = (uint64_t)&blk[8];
    long bad = 0;
    setfs_loop(g_setfs_n, blk, &bad, orig);
    n_setfs_bad += bad; n_setfs_calls += g_setfs_n;
    return NULL;
}

static _Atomic long n_reapfail, n_ok, n_first, n_later, n_segv, n_other, n_spawnfail, n_dyn_ok, n_dyn_segv, n_dyn_other;
static _Atomic int stop;

static inline long rawsys1(long n, long a)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a) : "rcx", "r11", "memory");
    return r;
}

/* Child: raw syscalls, no libc TLS (the static libc's own TLS is irrelevant: we never return to libc). */
__attribute__((noinline)) static int child_main(void)
{
    static uint64_t block[64] __attribute__((aligned(64)));
    uint64_t self = (uint64_t)&block[0];
    uint64_t got1 = 0, got2 = 0;
    long r;
    block[2] = self;                    /* tcb->self at offset 0x10 */
    __asm__ volatile(
        "mov $158, %%eax\n\t"           /* arch_prctl */
        "mov $0x1002, %%edi\n\t"        /* ARCH_SET_FS */
        "mov %[blk], %%rsi\n\t"
        "syscall\n\t"
        "mov %%fs:0x10, %%rbx\n\t"      /* the faulting instruction of ld.so's __tls_init_tp */
        "mov %%rbx, %[g1]\n\t"
        "mov %%rax, %[r]\n\t"
        : [g1] "=m"(got1), [r] "=m"(r)
        : [blk] "r"(self)
        : "rax", "rbx", "rcx", "rdx", "rdi", "rsi", "r11", "memory");
    if (r != 0 || got1 != self)
        return 11;
    rawsys1(SYS_set_tid_address, (long)&block[8]);
    rawsys1(SYS_getpid, 0);
    __asm__ volatile("mov %%fs:0x10, %0" : "=r"(got2));
    if (got2 != self)
        return 12;
    return 0;
}

static void note(int st, int dyn)
{
    if (WIFEXITED(st)) {
        int c = WEXITSTATUS(st);
        if (c == 0) { if (dyn) n_dyn_ok++; else n_ok++; }
        else if (c == 11 && !dyn) n_first++;
        else if (c == 12 && !dyn) n_later++;
        else { if (dyn) n_dyn_other++; else n_other++; }
    } else if (WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV) {
        if (dyn) n_dyn_segv++; else n_segv++;
    } else {
        if (dyn) n_dyn_other++; else n_other++;
    }
}

struct wcfg { long count; int dynevery; long until; char *self; };

static void *worker(void *p)
{
    struct wcfg *c = p;
    for (long i = 0; (c->until ? (long)time(NULL) < c->until : i < c->count); i++) {
        int dyn = c->dynevery && (i % c->dynevery) == c->dynevery - 1;
        char *cargv_s[] = { c->self, "--child", NULL };
        char *cargv_d[] = { "/bin/true", NULL };
        pid_t pid;
        int rc = posix_spawn(&pid, dyn ? "/bin/true" : c->self, NULL, NULL, dyn ? cargv_d : cargv_s, environ);
        if (rc) { n_spawnfail++; continue; }
        int st;
        pid_t w;
        while ((w = waitpid(pid, &st, 0)) < 0 && errno == EINTR) ;
        if (w != pid) { n_reapfail++; continue; }          /* never classify an uninitialised status */
        note(st, dyn);
    }
    return NULL;
}

/* background load: spinners, forkers (fork+exit churn), wake pingers */
static void *spinner(void *a) { (void)a; volatile unsigned long x = 0; while (!atomic_load(&stop)) x++; return NULL; }
static void *forker(void *a)
{
    (void)a;
    while (!atomic_load(&stop)) {
        pid_t p = fork();
        if (p == 0) _exit(0);
        if (p > 0) waitpid(p, NULL, 0);
    }
    return NULL;
}
static void *waker(void *a)
{
    (void)a;
    int fd[2];
    if (pipe(fd)) return NULL;
    while (!atomic_load(&stop)) {
        struct timespec ts = { 0, 200000 };
        nanosleep(&ts, NULL);
        if (write(fd[1], "x", 1) == 1) { char b; if (read(fd[0], &b, 1) < 0) break; }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int workers = 4, loaders = 2, dyn = 4;
    long count = 2000, secs = 0; int setfs = 0;
    if (argc > 1 && !strcmp(argv[1], "--child"))
        rawsys1(SYS_exit_group, child_main());    /* never return into libc: its TLS is not this block */
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-w")) workers = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-n")) count = atol(argv[i + 1]);
        else if (!strcmp(argv[i], "-l")) loaders = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-d")) dyn = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-t")) secs = atol(argv[i + 1]);
        else if (!strcmp(argv[i], "-s")) setfs = atoi(argv[i + 1]);       /* setfs mode: that many threads hammer arch_prctl(SET_FS), -n calls each */
        else { fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }
    char self[4096];
    ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
    if (sl < 0) { perror("readlink"); return 2; }
    self[sl] = 0;

    pthread_t th[256]; int nth = 0;
    for (int i = 0; i < loaders; i++) {
        pthread_create(&th[nth++], NULL, i % 3 == 0 ? spinner : i % 3 == 1 ? forker : waker, NULL);
    }
    if (setfs) {
        g_setfs_n = count;
        pthread_t st[64];
        for (int i = 0; i < setfs; i++) pthread_create(&st[i], NULL, setfs_thread, NULL);
        for (int i = 0; i < setfs; i++) pthread_join(st[i], NULL);
        atomic_store(&stop, 1);
        for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);
        printf("exec_fsbase setfs: calls=%ld bad=%ld\n", (long)n_setfs_calls, (long)n_setfs_bad);
        puts(n_setfs_bad ? "FAIL" : "OK");
        return n_setfs_bad ? 1 : 0;
    }
    struct wcfg cfg = { count, dyn, secs ? (long)time(NULL) + secs : 0, self };
    pthread_t w[64];
    for (int i = 0; i < workers; i++) pthread_create(&w[i], NULL, worker, &cfg);
    for (int i = 0; i < workers; i++) pthread_join(w[i], NULL);
    atomic_store(&stop, 1);
    for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);

    printf("exec_fsbase: static ok=%ld first_bad=%ld later_bad=%ld segv=%ld other=%ld | dyn(/bin/true) ok=%ld segv=%ld other=%ld | spawnfail=%ld reapfail=%ld\n",
           (long)n_ok, (long)n_first, (long)n_later, (long)n_segv, (long)n_other, (long)n_dyn_ok, (long)n_dyn_segv, (long)n_dyn_other, (long)n_spawnfail, (long)n_reapfail);
    int bad = n_spawnfail || n_reapfail || n_first || n_later || n_segv || n_other || n_dyn_segv || n_dyn_other;
    puts(bad ? "FAIL" : "OK");
    return bad ? 1 : 0;
}
