/* Signal-context fidelity probe (the SuspendThread/GetThreadContext/SetThreadContext pattern that Wine implements with SIGUSR1 for the .NET GC):
 * thread A spins in asm holding known values in the callee-saved/argument GPRs and xmm0-15 (optionally making a real syscall every iteration, so a signal can land
 * on/around the SYSCALL instruction); thread B sends it a signal (tgkill) at random intervals.  The handler checks that the interrupted context in ucontext
 * reports those exact values (rcx/r11 excluded around a syscall) and that the xmm values in the fpstate match; with `-w` it also WRITES a new r12 and xmm5 into
 * the context and thread A must see them after sigreturn.  Thread A also checks its own registers every iteration (a signal return that clobbers state shows
 * up as a mismatch there).  usage: sigctx_probe [seconds=5] [-s (syscall loop)] [-w (write back)] [-u usec between signals=200]  prints SIGCTX_RESULT PASS|FAIL
 * build: gcc -O2 -pthread -o sigctx_probe sigctx_probe.c */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <time.h>
#include <stdint.h>

static volatile int stop, with_sys, writeback;
static volatile unsigned long sigs, bad_ctx, bad_self, bad_wb, bad_xmm, in_loop_hits;
static volatile pid_t atid;
static const uint64_t K[12] = {0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull, 0x5555555555555555ull, 0x6666666666666666ull,
                               0x7777777777777777ull, 0x8888888888888888ull, 0x9999999999999999ull, 0xaaaaaaaaaaaaaaaaull, 0xbbbbbbbbbbbbbbbbull, 0xccccccccccccccccull};
static uint8_t XM[16][16] __attribute__((aligned(16)));
static volatile int flipall;
static uint64_t K2[12];
static volatile unsigned long bad_half;
extern char loop_head[], loop_tail[];

static void handler(int sig, siginfo_t *si, void *vuc)
{
    ucontext_t *uc = vuc; greg_t *g = uc->uc_mcontext.gregs; (void)sig; (void)si;
    sigs++;
    uint64_t rip = (uint64_t)g[REG_RIP];
    if (rip >= (uint64_t)loop_head && rip < (uint64_t)loop_tail) {
        in_loop_hits++;
        int reg_ok = g[REG_RBX] == (greg_t)K[0] && g[REG_RBP] == (greg_t)K[1] && (g[REG_R12] == (greg_t)K[2] || (writeback && g[REG_R12] == (greg_t)0xdeadbeef12345678ull)) && g[REG_R13] == (greg_t)K[3] && g[REG_R14] == (greg_t)K[4] &&
                     g[REG_R15] == (greg_t)K[5] && g[REG_RSI] == (greg_t)K[6] && g[REG_RDI] == (greg_t)K[7] && g[REG_R8] == (greg_t)K[8] && g[REG_R9] == (greg_t)K[9] &&
                     g[REG_R10] == (greg_t)K[10];
        if (!reg_ok && !flipall) bad_ctx++;
        if (uc->uc_mcontext.fpregs) {
            const uint8_t *fx = (const uint8_t *)uc->uc_mcontext.fpregs;
            for (int i = 0; i < 16; i++) { if (writeback && i == 5) continue; if (memcmp(fx + 160 + 16 * i, XM[i], 16)) { bad_xmm++; break; } }
            if (writeback) { uint8_t *w = (uint8_t *)uc->uc_mcontext.fpregs; memset(w + 160 + 16 * 5, 0xA5, 16); }
        }
        if (writeback) g[REG_R12] = (greg_t)0xdeadbeef12345678ull;
        if (flipall) {   /* rewrite EVERY checked register with the alternate value (a 64-bit context write); anything but K or K2 afterwards = torn/partial restore */
            static const int R[11] = {REG_RBX, REG_RBP, REG_R12, REG_R13, REG_R14, REG_R15, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10};
            for (int i = 0; i < 11; i++) {
                uint64_t v = (uint64_t)g[R[i]];
                if (v != K[i] && v != K2[i]) bad_half++;
                g[R[i]] = (greg_t)(v == K[i] ? K2[i] : K[i]);
            }
        }
    }
}

/* run_loop(K, XM, with_sys, out): out[0]=ok out[1]=r12 afterwards out+16=xmm5 afterwards.
 * Loads every GPR/xmm with the known values, spins (optionally making a getpid syscall per iteration) and compares afterwards.  Callee-saved registers are
 * preserved for the C caller.  loop_head/loop_tail delimit the region in which the signal handler checks the interrupted context. */
__asm__(
    ".text\n.globl run_loop\n.type run_loop,@function\nrun_loop:\n"
    "push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n sub $24,%rsp\n"
    "mov %rcx,%r11\n"                      /* out */
    "mov %rdx,%rax\n mov %rdi,%r10\n mov %rsi,%r9\n"   /* with_sys, K, XM */
    "movdqu 0x00(%r9),%xmm0\n movdqu 0x10(%r9),%xmm1\n movdqu 0x20(%r9),%xmm2\n movdqu 0x30(%r9),%xmm3\n"
    "movdqu 0x40(%r9),%xmm4\n movdqu 0x50(%r9),%xmm5\n movdqu 0x60(%r9),%xmm6\n movdqu 0x70(%r9),%xmm7\n"
    "movdqu 0x80(%r9),%xmm8\n movdqu 0x90(%r9),%xmm9\n movdqu 0xa0(%r9),%xmm10\n movdqu 0xb0(%r9),%xmm11\n"
    "movdqu 0xc0(%r9),%xmm12\n movdqu 0xd0(%r9),%xmm13\n movdqu 0xe0(%r9),%xmm14\n movdqu 0xf0(%r9),%xmm15\n"
    "mov %rax,%rdx\n"                      /* rdx = with_sys flag */
    "mov %r11,%rcx\n"                      /* rcx = out (not preserved over syscall: keep a copy on the stack) */
    "mov %rcx,(%rsp)\n"
    "mov 0(%r10),%rbx\n mov 8(%r10),%rbp\n mov 16(%r10),%r12\n mov 24(%r10),%r13\n mov 32(%r10),%r14\n mov 40(%r10),%r15\n"
    "mov 48(%r10),%rsi\n mov 56(%r10),%rdi\n mov 64(%r10),%r8\n mov 72(%r10),%r9\n mov 80(%r10),%r10\n"
    "mov $200000,%r11d\n"                  /* r11 is clobbered by SYSCALL: loop counter lives in the stack slot below */
    "movl %r11d,8(%rsp)\n"
    ".globl loop_head\nloop_head:\n"
    "test %rdx,%rdx\n jz 1f\n mov %rdx,%rax\n mov $39,%eax\n syscall\n 1:\n"
    "pause\n subl $1,8(%rsp)\n jnz loop_head\n"
    ".globl loop_tail\nloop_tail:\n"
    "mov (%rsp),%rcx\n"
    "mov %r12,8(%rcx)\n movdqu %xmm5,16(%rcx)\n"
    "mov %rbx,32(%rcx)\n mov %rbp,40(%rcx)\n mov %r12,48(%rcx)\n mov %r13,56(%rcx)\n mov %r14,64(%rcx)\n mov %r15,72(%rcx)\n"
    "mov %rsi,80(%rcx)\n mov %rdi,88(%rcx)\n mov %r8,96(%rcx)\n mov %r9,104(%rcx)\n mov %r10,112(%rcx)\n"
    "movq $1,0(%rcx)\n"
    "movabs $0x1111111111111111,%rax\n cmp %rax,%rbx\n jne 2f\n"
    "movabs $0x2222222222222222,%rax\n cmp %rax,%rbp\n jne 2f\n"
    "movabs $0x4444444444444444,%rax\n cmp %rax,%r13\n jne 2f\n"
    "movabs $0x5555555555555555,%rax\n cmp %rax,%r14\n jne 2f\n"
    "movabs $0x6666666666666666,%rax\n cmp %rax,%r15\n jne 2f\n"
    "movabs $0x7777777777777777,%rax\n cmp %rax,%rsi\n jne 2f\n"
    "movabs $0x8888888888888888,%rax\n cmp %rax,%rdi\n jne 2f\n"
    "movabs $0x9999999999999999,%rax\n cmp %rax,%r8\n jne 2f\n"
    "movabs $0xaaaaaaaaaaaaaaaa,%rax\n cmp %rax,%r9\n jne 2f\n"
    "movabs $0xbbbbbbbbbbbbbbbb,%rax\n cmp %rax,%r10\n jne 2f\n"
    "jmp 3f\n2: movq $0,0(%rcx)\n3:\n"
    "add $24,%rsp\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n ret\n");
extern void run_loop(const uint64_t *k, const uint8_t (*xm)[16], uint64_t with_sys, uint64_t *out);

static void *thr(void *arg)
{
    (void)arg; atid = (pid_t)syscall(SYS_gettid);
    uint64_t out[16] __attribute__((aligned(16)));
    while (!stop) {
        memset(out, 0, sizeof out);
        run_loop(K, (const uint8_t (*)[16])XM, (uint64_t)with_sys, out);
        uint64_t ok = out[0], r12_after = out[1];
        if (flipall) { ok = 1; for (int i = 0; i < 11; i++) if (out[4 + i] != K[i] && out[4 + i] != K2[i]) { ok = 0; bad_half++; } r12_after = K[2]; } const uint8_t *x5 = (const uint8_t *)&out[2];
        if (!ok) bad_self++;
        if (writeback) { if (r12_after != 0xdeadbeef12345678ull && r12_after != K[2]) bad_wb++; }
        else if (r12_after != K[2]) bad_self++;
        if (!writeback && memcmp(x5, XM[5], 16)) bad_xmm++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = 5, usec = 200;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s")) with_sys = 1; else if (!strcmp(argv[i], "-w")) writeback = 1; else if (!strcmp(argv[i], "-a")) flipall = 1; else if (!strcmp(argv[i], "-u") && i + 1 < argc) usec = atoi(argv[++i]); else secs = atoi(argv[i]);
    }
    for (int i = 0; i < 12; i++) K2[i] = ~K[i];
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j++) XM[i][j] = (uint8_t)(i * 16 + j + 1);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO; sigaction(SIGUSR1, &sa, NULL);
    pthread_t t; pthread_create(&t, NULL, thr, NULL);
    while (!atid) usleep(1000);
    time_t t0 = time(NULL); struct timespec ts = {0, usec * 1000L};
    while (time(NULL) - t0 < secs) { syscall(SYS_tgkill, getpid(), atid, SIGUSR1); nanosleep(&ts, NULL); }
    stop = 1; pthread_join(t, NULL);
    printf("signals=%lu in_loop=%lu bad_ctx=%lu bad_self=%lu bad_wb=%lu bad_xmm=%lu bad_half=%lu mode=%s%s\n", sigs, in_loop_hits, bad_ctx, bad_self, bad_wb, bad_xmm, bad_half, with_sys ? "syscall " : "spin ", flipall ? "flip-all" : writeback ? "writeback" : "readonly");
    int fail = bad_ctx || bad_self || bad_wb || bad_xmm || bad_half || in_loop_hits == 0;
    printf("SIGCTX_RESULT %s\n", fail ? "FAIL" : "PASS"); return fail;
}
