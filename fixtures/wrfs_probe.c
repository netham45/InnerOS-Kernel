/* wrfs_probe: does a base set from user mode with wrfsbase/wrgsbase survive a syscall?
 *
 * Native Linux: yes.  The kernel entry/exit must treat the LIVE FSBASE/KGSBASE MSRs as authoritative when user mode may have used the FSGSBASE
 * instructions (FreeBSD: set_pcb_flags(PCB_FULL_IRET) saves them into the pcb first; the LKL core's lkl_vec_regs_from_tf must do the same, else the
 * exit-path reload overwrites the user's base with the stale pcb value).  Each of THREADS threads does N times
 *     wrfsbase X ; getpid (syscall) ; rdfsbase  -> must read X          (and the same for the %gs base: wrgsbase / rdgsbase)
 * with a per-thread X alternating between two blocks, in raw asm (no libc/TLS access while the thread's own %fs is replaced; the original base is
 * restored before returning).  Exit 0 when every read-back matches; 3 if the FSGSBASE instructions trap (CR4.FSGSBASE off; not a failure of the
 * core - reported as SKIP, exit 77); 1 on any mismatch.
 *
 * Usage: wrfs_probe [-t THREADS=2] [-n CALLS=20000]        Build: gcc -O2 -fno-stack-protector -static -pthread wrfs_probe.c -o wrfs_probe
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>

/* loop(n, blk, bad_fs, bad_gs): blk[0], blk[8] are two 64-byte-spaced blocks used as base values. */
void wrfs_loop(long n, uint64_t *blk, long *bad_fs, long *bad_gs);
__asm__(
    ".text\n.globl wrfs_loop\n.type wrfs_loop,@function\nwrfs_loop:\n"
    "  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  mov %rdi,%r12\n  mov %rsi,%r13\n  mov %rdx,%r14\n  mov %rcx,%r15\n"
    "  rdfsbase %rax\n  push %rax\n  rdgsbase %rax\n  push %rax\n"           /* originals */
    "1:\n"
    "  mov %r12,%rbx\n  and $1,%rbx\n  shl $6,%rbx\n  add %r13,%rbx\n"       /* rbx = &blk[(i&1)*8] */
    "  wrfsbase %rbx\n  lea 0x20(%rbx),%rax\n  wrgsbase %rax\n"
    "  mov $39,%eax\n  syscall\n"                                           /* getpid */
    "  rdfsbase %rax\n  cmp %rbx,%rax\n  je 2f\n  lock incq (%r14)\n"
    "2:\n  rdgsbase %rax\n  lea 0x20(%rbx),%rdx\n  cmp %rdx,%rax\n  je 3f\n  lock incq (%r15)\n"
    "3:\n  dec %r12\n  jnz 1b\n"
    "  pop %rax\n  wrgsbase %rax\n  pop %rax\n  wrfsbase %rax\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbx\n  ret\n"
    ".size wrfs_loop,.-wrfs_loop\n");

static sigjmp_buf jb;
static void ontrap(int s) { (void)s; siglongjmp(jb, 1); }

static long g_n = 20000;
static _Atomic long g_bad_fs, g_bad_gs;

static void *thr(void *a)
{
    (void)a;
    uint64_t blk[16] __attribute__((aligned(64)));
    long bfs = 0, bgs = 0;
    memset(blk, 0, sizeof blk);
    wrfs_loop(g_n, blk, &bfs, &bgs);
    g_bad_fs += bfs; g_bad_gs += bgs;
    return NULL;
}

int main(int argc, char **argv)
{
    volatile int threads = 2;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-t")) threads = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-n")) g_n = atol(argv[i + 1]);
        else { fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }
    signal(SIGILL, ontrap);
    if (sigsetjmp(jb, 1) == 0) {
        uint64_t v;
        __asm__ volatile("rdfsbase %0" : "=r"(v));
    } else {
        printf("wrfs_probe: SKIP (FSGSBASE instructions trap) AT_HWCAP2=%#lx\n", getauxval(AT_HWCAP2));
        return 77;
    }
    signal(SIGILL, SIG_DFL);
    pthread_t t[64];
    if (threads > 64) threads = 64;
    for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, thr, NULL);
    for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
    printf("wrfs_probe: threads=%d calls/thread=%ld bad_fs=%ld bad_gs=%ld AT_HWCAP2=%#lx\n", threads, g_n, (long)g_bad_fs, (long)g_bad_gs, getauxval(AT_HWCAP2));
    int bad = g_bad_fs || g_bad_gs;
    puts(bad ? "FAIL" : "OK");
    return bad ? 1 : 0;
}
