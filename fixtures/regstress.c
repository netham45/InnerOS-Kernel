/*
 * regstress.c - register-integrity stress for the in-kernel LKL endpoint path (R2 guest corruption: a double 1.0 = 0x3ff0000000000000 found in an object pointer slot).
 *
 * N worker threads each load UNIQUE patterns into every GPR (rax rcx rdx rbx rbp rsi rdi r8-r15), XMM0-15 / YMM0-15 (all 32 bytes), the 8 x87 registers (as doubles),
 * MXCSR and the x87 control word, run ONE event with that state live, store the whole state back and compare it register by register.  Events:
 *   getpid gettid getuid (the identity fast path), sched_yield, clock_gettime, nanosleep, futex wait (timeout), pipe write/read, a blocked pipe read that is
 *   interrupted by a signal and restarted (SA_RESTART, rip rewound), a spin loop (pure user code, preempted and interrupted by asynchronous signals), a page-touch
 *   (demand fault on a fresh anonymous page), a deliberate SIGSEGV (NULL store; the handler skips the instruction), SIGILL (ud2), SIGTRAP (int3), int $0x80.
 * A kicker thread sends SIGUSR1 (tgkill) to random workers at random moments.  Every handler (a) compares the signal frame (gregs and the fxsave/xsave area) with the
 * values the thread loaded, where they must be exactly the loaded ones (spin and synchronous events), (b) CLOBBERS every GPR, XMM/YMM, x87 and MXCSR, so a wrong
 * sigreturn restore shows up as a mismatch in the interrupted code.  The FS base is checked every iteration (%fs:0 self pointer).
 * Output: "REGSTRESS MISMATCH tid=.. iter=.. event=.. reg=.. expected=0x.. got=0x.. [note]" and a final "REGSTRESS RESULT pass|fail ...".  Exit 0 = no mismatch.
 *
 *   regstress [threads=12 | threads:events] [seconds=30] [seed=1] [events=all | comma list of names/groups: syscall,spin,touch,segv,ud,trap,int80,restart,futex,sleep]
 *
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o regstress fixtures/regstress.c -pthread
 * Native control: the same binary on stock Linux.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;
typedef uint16_t u16;

/* ---- context shared with the assembly (offsets are hard-coded there) ------------------------------------------------------------------------------------- */
struct rs_ctx {
    u64 in_gp[16];          /*    0: x86 encoding order: rax rcx rdx rbx rsp(unused) rbp rsi rdi r8..r15 */
    u64 out_gp[16];         /*  128 */
    u8 in_ymm[16][32];      /*  256 */
    u8 out_ymm[16][32];     /*  768 */
    double in_st[8];        /* 1280: st0..st7 */
    double out_st[8];       /* 1344 */
    u32 in_mxcsr, out_mxcsr;/* 1408 */
    u16 in_cw, out_cw;      /* 1416 */
    u32 pad;
    u64 event_fn;           /* 1424 */
    u64 counter;            /* 1432: spin iterations */
    u64 has_avx;            /* 1440 */
};
_Static_assert(offsetof(struct rs_ctx, out_gp) == 128 && offsetof(struct rs_ctx, in_ymm) == 256 && offsetof(struct rs_ctx, out_ymm) == 768 &&
               offsetof(struct rs_ctx, in_st) == 1280 && offsetof(struct rs_ctx, in_mxcsr) == 1408 && offsetof(struct rs_ctx, event_fn) == 1424 &&
               offsetof(struct rs_ctx, has_avx) == 1440, "asm offsets");

void rs_run(struct rs_ctx *c);
void rs_ev_syscall(void);
void rs_ev_spin(void);
void rs_ev_spin_end(void);
void rs_ev_touch(void);
void rs_ev_ud(void);
void rs_ev_trap(void);
void rs_ev_int80(void);
void rs_ev_xsave(void);
void rs_ev_xsaveopt(void);
void rs_ev_xsavec(void);

unsigned rs_xs_mask = 7;                         /* RFBM of the xsave events: x87|SSE|AVX, plus PKRU (bit 9) when the OS enabled it */
#define XS_EVENT(name, save) \
    ".globl " name "\n" name ":\n\t" \
    "sub $8192, %rsp\n\t" \
    "mov %rax, 4200(%rsp)\n\tmov %rdx, 4208(%rsp)\n\tmov %rcx, 4224(%rsp)\n\t" \
    "movq $0, 520(%rsp)\n\tmovq $0, 528(%rsp)\n\tmovq $0, 536(%rsp)\n\tmovq $0, 544(%rsp)\n\t" \
    "movq $0, 552(%rsp)\n\tmovq $0, 560(%rsp)\n\tmovq $0, 568(%rsp)\n\tmovq $0, 576(%rsp)\n\t"       /* the xsave header must be clean: stale bytes make XRSTOR #GP */ \
    "mov rs_xs_mask(%rip), %eax\n\txor %edx, %edx\n\t" \
    save " 8(%rsp)\n\t"                                       /* the area: rsp+8 = 0 mod 64 */ \
    "vzeroall\n\tfninit\n\tpxor %xmm0, %xmm0\n\t"                    /* destroy vector + x87 state */ \
    "movl $0x1f80, 4220(%rsp)\n\tldmxcsr 4220(%rsp)\n\t"                /* above rsp: memory below it belongs to a signal frame */ \
    "mov $0xc, %eax\n\txor %ecx, %ecx\n\txor %edx, %edx\n\tcmpl $0x207, rs_xs_mask(%rip)\n\tjne 9f\n\twrpkru\n\t"         /* trash PKRU too */ \
    "9:\n\tmov rs_xs_mask(%rip), %eax\n\txor %edx, %edx\n\t" \
    "xrstor64 8(%rsp)\n\t"                                    /* the roundtrip must give back every register */ \
    "mov 4200(%rsp), %rax\n\tmov 4208(%rsp), %rdx\n\tmov 4224(%rsp), %rcx\n\t" \
    "add $8192, %rsp\n\tret\n"
__asm__(
    ".text\n"
    ".globl rs_run\n.type rs_run,@function\n"
    "rs_run:\n\t"
    "push %rbp\n\tpush %rbx\n\tpush %r12\n\tpush %r13\n\tpush %r14\n\tpush %r15\n\t"
    "mov %rsp, %r12\n\tand $-64, %rsp\n\tsub $64, %rsp\n\t"          /* rsp = 0 mod 64 at the event call (xsave events need aligned areas) */
    "mov %r12, 24(%rsp)\n\t"                           /* [24] original rsp */
    "mov 1432(%rdi), %rax\n\tmov %rax, 16(%rsp)\n\t"   /* [16] counter */
    "mov %rdi, 8(%rsp)\n\t"                            /* [8]  ctx     */
    "mov 1424(%rdi), %rax\n\tmov %rax, (%rsp)\n\t"      /* [0]  event   */
    "mov %rdi, %rax\n\t"
    "cmpq $0, 1440(%rax)\n\tje 1f\n\t"
    "vmovdqu 256(%rax), %ymm0\n\tvmovdqu 288(%rax), %ymm1\n\tvmovdqu 320(%rax), %ymm2\n\tvmovdqu 352(%rax), %ymm3\n\t"
    "vmovdqu 384(%rax), %ymm4\n\tvmovdqu 416(%rax), %ymm5\n\tvmovdqu 448(%rax), %ymm6\n\tvmovdqu 480(%rax), %ymm7\n\t"
    "vmovdqu 512(%rax), %ymm8\n\tvmovdqu 544(%rax), %ymm9\n\tvmovdqu 576(%rax), %ymm10\n\tvmovdqu 608(%rax), %ymm11\n\t"
    "vmovdqu 640(%rax), %ymm12\n\tvmovdqu 672(%rax), %ymm13\n\tvmovdqu 704(%rax), %ymm14\n\tvmovdqu 736(%rax), %ymm15\n\t"
    "jmp 2f\n"
    "1:\n\t"
    "movdqu 256(%rax), %xmm0\n\tmovdqu 288(%rax), %xmm1\n\tmovdqu 320(%rax), %xmm2\n\tmovdqu 352(%rax), %xmm3\n\t"
    "movdqu 384(%rax), %xmm4\n\tmovdqu 416(%rax), %xmm5\n\tmovdqu 448(%rax), %xmm6\n\tmovdqu 480(%rax), %xmm7\n\t"
    "movdqu 512(%rax), %xmm8\n\tmovdqu 544(%rax), %xmm9\n\tmovdqu 576(%rax), %xmm10\n\tmovdqu 608(%rax), %xmm11\n\t"
    "movdqu 640(%rax), %xmm12\n\tmovdqu 672(%rax), %xmm13\n\tmovdqu 704(%rax), %xmm14\n\tmovdqu 736(%rax), %xmm15\n"
    "2:\n\t"
    "ldmxcsr 1408(%rax)\n\tfldcw 1416(%rax)\n\t"
    "fldl 1336(%rax)\n\tfldl 1328(%rax)\n\tfldl 1320(%rax)\n\tfldl 1312(%rax)\n\tfldl 1304(%rax)\n\tfldl 1296(%rax)\n\tfldl 1288(%rax)\n\tfldl 1280(%rax)\n\t"
    "mov 8(%rax), %rcx\n\tmov 16(%rax), %rdx\n\tmov 24(%rax), %rbx\n\tmov 40(%rax), %rbp\n\tmov 48(%rax), %rsi\n\tmov 56(%rax), %rdi\n\t"
    "mov 64(%rax), %r8\n\tmov 72(%rax), %r9\n\tmov 80(%rax), %r10\n\tmov 88(%rax), %r11\n\tmov 96(%rax), %r12\n\tmov 104(%rax), %r13\n\t"
    "mov 112(%rax), %r14\n\tmov 120(%rax), %r15\n\tmov 0(%rax), %rax\n\t"
    "call *(%rsp)\n\t"                                  /* the event: every register is live */
    "push %rax\n\t"                                     /* [0] rax, [8] event, [16] ctx, [24] counter */
    "mov 16(%rsp), %rax\n\t"
    "mov %rcx, 136(%rax)\n\tmov %rdx, 144(%rax)\n\tmov %rbx, 152(%rax)\n\tmov %rbp, 168(%rax)\n\tmov %rsi, 176(%rax)\n\tmov %rdi, 184(%rax)\n\t"
    "mov %r8, 192(%rax)\n\tmov %r9, 200(%rax)\n\tmov %r10, 208(%rax)\n\tmov %r11, 216(%rax)\n\tmov %r12, 224(%rax)\n\tmov %r13, 232(%rax)\n\t"
    "mov %r14, 240(%rax)\n\tmov %r15, 248(%rax)\n\t"
    "mov (%rsp), %rcx\n\tmov %rcx, 128(%rax)\n\t"
    "fstpl 1344(%rax)\n\tfstpl 1352(%rax)\n\tfstpl 1360(%rax)\n\tfstpl 1368(%rax)\n\tfstpl 1376(%rax)\n\tfstpl 1384(%rax)\n\tfstpl 1392(%rax)\n\tfstpl 1400(%rax)\n\t"
    "stmxcsr 1412(%rax)\n\tfnstcw 1418(%rax)\n\t"
    "cmpq $0, 1440(%rax)\n\tje 3f\n\t"
    "vmovdqu %ymm0, 768(%rax)\n\tvmovdqu %ymm1, 800(%rax)\n\tvmovdqu %ymm2, 832(%rax)\n\tvmovdqu %ymm3, 864(%rax)\n\t"
    "vmovdqu %ymm4, 896(%rax)\n\tvmovdqu %ymm5, 928(%rax)\n\tvmovdqu %ymm6, 960(%rax)\n\tvmovdqu %ymm7, 992(%rax)\n\t"
    "vmovdqu %ymm8, 1024(%rax)\n\tvmovdqu %ymm9, 1056(%rax)\n\tvmovdqu %ymm10, 1088(%rax)\n\tvmovdqu %ymm11, 1120(%rax)\n\t"
    "vmovdqu %ymm12, 1152(%rax)\n\tvmovdqu %ymm13, 1184(%rax)\n\tvmovdqu %ymm14, 1216(%rax)\n\tvmovdqu %ymm15, 1248(%rax)\n\t"
    "vzeroupper\n\tjmp 4f\n"
    "3:\n\t"
    "movdqu %xmm0, 768(%rax)\n\tmovdqu %xmm1, 800(%rax)\n\tmovdqu %xmm2, 832(%rax)\n\tmovdqu %xmm3, 864(%rax)\n\t"
    "movdqu %xmm4, 896(%rax)\n\tmovdqu %xmm5, 928(%rax)\n\tmovdqu %xmm6, 960(%rax)\n\tmovdqu %xmm7, 992(%rax)\n\t"
    "movdqu %xmm8, 1024(%rax)\n\tmovdqu %xmm9, 1056(%rax)\n\tmovdqu %xmm10, 1088(%rax)\n\tmovdqu %xmm11, 1120(%rax)\n\t"
    "movdqu %xmm12, 1152(%rax)\n\tmovdqu %xmm13, 1184(%rax)\n\tmovdqu %xmm14, 1216(%rax)\n\tmovdqu %xmm15, 1248(%rax)\n"
    "4:\n\t"
    "mov 32(%rsp), %rsp\n\t"                           /* [0] rax pushed, [8] event, [16] ctx, [24] counter, [32] original rsp */
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rbx\n\tpop %rbp\n\tret\n"
    ".size rs_run,.-rs_run\n"
    /* events: leaf routines, [rsp] = return address, [rsp+24] = the spin counter */
    ".globl rs_ev_syscall\nrs_ev_syscall:\n\tsyscall\n\tret\n"
    ".globl rs_ev_spin\nrs_ev_spin:\n1:\tsubq $1, 24(%rsp)\n\tjnz 1b\n\t.globl rs_ev_spin_end\nrs_ev_spin_end:\n\tret\n"
    ".globl rs_ev_touch\nrs_ev_touch:\n\tmovb $1, (%rdi)\n\tret\n"        /* 3 bytes: the SIGSEGV handler skips it when si_addr == 0 */
    ".globl rs_ev_ud\nrs_ev_ud:\n\tud2\n\tret\n"                            /* 2 bytes */
    ".globl rs_ev_trap\nrs_ev_trap:\n\tint3\n\tret\n"
    ".globl rs_ev_int80\nrs_ev_int80:\n\tint $0x80\n\tret\n"
    XS_EVENT("rs_ev_xsave", "xsave64")
    XS_EVENT("rs_ev_xsaveopt", "xsaveopt64")
    XS_EVENT("rs_ev_xsavec", "xsavec64")
);

/* ---- patterns --------------------------------------------------------------------------------------------------------------------------------------------- */
static u64 mix(u64 x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

enum ev { EV_GETPID, EV_GETTID, EV_GETUID, EV_YIELD, EV_CLOCK, EV_NANOSLEEP, EV_FUTEX, EV_PIPE, EV_RESTART, EV_SPIN, EV_TOUCH, EV_SEGV, EV_UD, EV_TRAP, EV_INT80, EV_XSAVE, EV_XSAVEOPT, EV_XSAVEC, EV_MEMZ, EV_PPOLL, EV_SOCK, EV_SENDFD, EV_EPOLL, EV_MPROT, EV_READV, EV_N };
static const char *const ev_name[EV_N] = { "getpid", "gettid", "getuid", "yield", "clock", "nanosleep", "futex", "pipe", "restart", "spin", "touch", "segv", "ud", "trap", "int80", "xsave", "xsaveopt", "xsavec", "memz", "ppoll", "sock", "sendfd", "epoll", "mprotect", "readv" };
static const char *const ev_group[EV_N] = { "syscall", "syscall", "syscall", "syscall", "syscall", "sleep", "futex", "syscall", "restart", "spin", "touch", "segv", "ud", "trap", "int80", "xsave", "xsaveopt", "xsavec", "memz", "wine", "wine", "wine", "wine", "wine", "wine" };
static const int ev_weight[EV_N] = { 8, 4, 4, 6, 6, 4, 6, 8, 4, 22, 8, 6, 3, 3, 4, 6, 6, 6, 8, 5, 5, 5, 5, 5, 5 };
static const char *const gpr_name[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };

struct worker {
    int tid;
    pthread_t th;
    pid_t ltid;
    struct rs_ctx *ctx;                 /* the context the signal handlers compare with */
    volatile int phase;                 /* 0 none, 1 spin (async signals must see exactly the loaded state), 2 synchronous event (exact), 3 other */
    volatile int in_event;
    volatile int cur_event;
    volatile unsigned mut;               /* frame modifications made by handlers that interrupted the spin (a handler edits the saved context, like Wine's suspend/set-context) */
    volatile u64 last_iter_ns;
    int pipefd[2], pipefd2[2];
    volatile int restart_req;           /* the kicker: interrupt this worker's blocked read with a signal, then write a byte */
    int pipe_full;
    u64 iter;
    atomic_ulong events[EV_N];
    char herr[8][200];                  /* handler findings, printed by the worker */
    volatile int nherr;
    unsigned char *region;
    unsigned long region_pages, region_next;
    volatile uint32_t futex_word;
    u8 byte;
    /* Wine-style syscalls: ppoll, socket read/write, SCM_RIGHTS, epoll, mprotect, readv */
    int sock[2], fdsock[2], ppipe[2], epfd, sock_full, fd_sent, got_fd;
    struct pollfd pfd;
    struct msghdr smh, rmh;
    struct iovec siov, riov, vio;
    char sctl[CMSG_SPACE(sizeof(int))], rctl[CMSG_SPACE(sizeof(int))];
    char xbuf[16], vbuf[16];
};

static struct worker *g_w;
static int g_nthreads, g_seconds, g_has_avx, g_pku;
static unsigned g_event_mask = ~((1u << EV_XSAVEOPT) | (1u << EV_XSAVEC));   /* xsaveopt/xsavec are opt-in: their modified/init optimisations made the NATIVE control flaky in mixed runs */
static atomic_int g_stop;
static atomic_ulong g_int80_enosys, g_progress, g_mismatches, g_signals, g_sync_signals, g_hmismatch;
static __thread struct worker *t_self;
static pthread_mutex_t g_print = PTHREAD_MUTEX_INITIALIZER;

static void report(struct worker *w, const char *event, const char *reg, u64 exp, u64 got, const char *note)
{
    unsigned long n = atomic_fetch_add(&g_mismatches, 1);

    if (n >= 300)
        return;
    pthread_mutex_lock(&g_print);
    printf("REGSTRESS MISMATCH tid=%d iter=%llu event=%s reg=%s expected=0x%016llx got=0x%016llx%s%s\n", w->tid, (unsigned long long)w->iter, event, reg,
           (unsigned long long)exp, (unsigned long long)got, note ? " " : "", note ? note : "");
    fflush(stdout);
    pthread_mutex_unlock(&g_print);
}

static const char *classify(u64 v, struct rs_ctx *c)
{
    int i, j;

    if (v == 0x3ff0000000000000ull)
        return "NOTE=double-1.0";
    for (i = 0; i < 16; i++)
        if (i != 4 && v == c->in_gp[i])
            return "NOTE=equals-another-gpr-pattern";
    for (i = 0; i < 16; i++)
        for (j = 0; j < 4; j++)
            if (v == ((u64 *)c->in_ymm[i])[j])
                return "NOTE=equals-a-vector-lane-pattern";
    for (i = 0; i < 8; i++) {
        u64 b;

        memcpy(&b, &c->in_st[i], 8);
        if (v == b)
            return "NOTE=equals-an-x87-pattern";
    }
    return NULL;
}

/* ---- signal handlers --------------------------------------------------------------------------------------------------------------------------------------- */
static void herr(struct worker *w, const char *fmt, int reg, u64 exp, u64 got, const char *sig)
{
    if (w->nherr < 8) {
        snprintf(w->herr[w->nherr], sizeof(w->herr[0]), fmt, sig, reg, (unsigned long long)exp, (unsigned long long)got);
        w->nherr++;
    }
}

static const int greg_of[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };

static void check_frame(struct worker *w, ucontext_t *uc, const char *sig)
{
    struct rs_ctx cc = *w->ctx, *c = &cc;           /* a copy with the edits earlier handlers made to this context (odd count) applied */
    int i;
    struct _libc_fpstate *fp = (struct _libc_fpstate *)uc->uc_mcontext.fpregs;

    if (w->mut & 1) {
        const u64 K = 0x5a5a1234a5a54321ull;

        c->in_gp[9] ^= K;
        ((u64 *)c->in_ymm[3])[0] ^= K;
        if (g_has_avx)
            ((u64 *)c->in_ymm[7])[2] ^= K;
    }
    for (i = 0; i < 16; i++) {
        u64 got = (u64)uc->uc_mcontext.gregs[greg_of[i]];

        if (i == 4)
            continue;
        if (got != c->in_gp[i])
            herr(w, "HANDLER-FRAME sig=%s gpr=%d expected=0x%llx got=0x%llx", i, c->in_gp[i], got, sig);
    }
    if (fp) {
        u8 *base = (u8 *)fp;
        u32 magic1 = *(u32 *)(base + 464);          /* fxsave sw_reserved: magic1 = FP_XSTATE_MAGIC1 0x46505853 */
        int have_hi = magic1 == 0x46505853u;
        u32 mx = *(u32 *)(base + 24);

        if (mx != c->in_mxcsr)
            herr(w, "HANDLER-FRAME sig=%s mxcsr(%d) expected=0x%llx got=0x%llx", 0, c->in_mxcsr, mx, sig);
        for (i = 0; i < 16; i++) {
            u64 lo[2], hi[2];
            u64 want_lo[2], want_hi[2];

            memcpy(lo, base + 160 + 16 * i, 16);
            memcpy(want_lo, c->in_ymm[i], 16);
            if (lo[0] != want_lo[0] || lo[1] != want_lo[1]) {
                herr(w, "HANDLER-FRAME sig=%s xmm%d expected=0x%llx got=0x%llx", i, want_lo[lo[0] == want_lo[0]], lo[lo[0] == want_lo[0]], sig);
                continue;
            }
            if (have_hi && g_has_avx) {
                memcpy(hi, base + 576 + 16 * i, 16);
                memcpy(want_hi, c->in_ymm[i] + 16, 16);
                if (hi[0] != want_hi[0] || hi[1] != want_hi[1])
                    herr(w, "HANDLER-FRAME sig=%s ymmhi%d expected=0x%llx got=0x%llx", i, want_hi[hi[0] == want_hi[0]], hi[hi[0] == want_hi[0]], sig);
            }
        }
    }
}

/* Clobber EVERYTHING: a sigreturn that does not restore the interrupted state shows in the worker's compare. */
static void clobber_all(void)
{
    static const u64 junk[8] __attribute__((aligned(32))) = { 0x3ff0000000000000ull, 0x4000000000000000ull, 0xdeadbeefdeadbeefull, 0x0123456789abcdefull,
                                                              0x3ff0000000000000ull, 0x3ff0000000000000ull, 0xfedcba9876543210ull, 0xa5a5a5a5a5a5a5a5ull };
    u32 mx = 0x1f80 | (3u << 13) | 0x8040;      /* round-toward-zero, FTZ, DAZ */
    u16 cw = 0x0c7f;

    if (g_has_avx)
        __asm__ volatile("vmovdqu (%0), %%ymm0\n\tvmovdqu (%0), %%ymm1\n\tvmovdqu (%0), %%ymm2\n\tvmovdqu (%0), %%ymm3\n\tvmovdqu (%0), %%ymm4\n\tvmovdqu (%0), %%ymm5\n\t"
                         "vmovdqu (%0), %%ymm6\n\tvmovdqu (%0), %%ymm7\n\tvmovdqu (%0), %%ymm8\n\tvmovdqu (%0), %%ymm9\n\tvmovdqu (%0), %%ymm10\n\tvmovdqu (%0), %%ymm11\n\t"
                         "vmovdqu (%0), %%ymm12\n\tvmovdqu (%0), %%ymm13\n\tvmovdqu (%0), %%ymm14\n\tvmovdqu (%0), %%ymm15\n\tvzeroall"
                         : : "r"(junk) : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory");
    __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%0), %%xmm1\n\tmovdqu (%0), %%xmm2\n\tmovdqu (%0), %%xmm3\n\tmovdqu (%0), %%xmm4\n\tmovdqu (%0), %%xmm5\n\t"
                     "movdqu (%0), %%xmm6\n\tmovdqu (%0), %%xmm7\n\tmovdqu (%0), %%xmm8\n\tmovdqu (%0), %%xmm9\n\tmovdqu (%0), %%xmm10\n\tmovdqu (%0), %%xmm11\n\t"
                     "movdqu (%0), %%xmm12\n\tmovdqu (%0), %%xmm13\n\tmovdqu (%0), %%xmm14\n\tmovdqu (%0), %%xmm15\n\t"
                     "ldmxcsr %1\n\tfldcw %2\n\tfld1\n\tfld1\n\tfld1\n\tfldpi\n\tfstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)"
                     : : "r"(junk), "m"(mx), "m"(cw)
                     : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory", "st", "st(1)", "st(2)",
                       "st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
    __asm__ volatile("mov $0x1111111111111111, %%rax\n\tmov $0x2222222222222222, %%rcx\n\tmov $0x3333333333333333, %%rdx\n\tmov $0x3ff0000000000000, %%rsi\n\t"
                     "mov $0x5555555555555555, %%rdi\n\tmov $0x3ff0000000000000, %%r8\n\tmov $0x7777777777777777, %%r9\n\tmov $0x8888888888888888, %%r10\n\t"
                     "mov $0x9999999999999999, %%r11"
                     : : : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "cc");
    __asm__ volatile("mov $0xbbbbbbbbbbbbbbbb, %%rbx\n\tmov $0xcccccccccccccccc, %%r12\n\tmov $0xdddddddddddddddd, %%r13\n\tmov $0x3ff0000000000000, %%r14\n\t"
                     "mov $0xffffffffffffffff, %%r15" : : : "rbx", "r12", "r13", "r14", "r15", "cc");
}

static void on_sig(int sig, siginfo_t *si, void *ucv)
{
    struct worker *w = t_self;
    ucontext_t *uc = ucv;
    int save_errno = errno;
    const char *name = sig == SIGUSR1 ? "SIGUSR1" : sig == SIGSEGV ? "SIGSEGV" : sig == SIGILL ? "SIGILL" : "SIGTRAP";

    if (sig == SIGUSR1)
        atomic_fetch_add(&g_signals, 1);
    else
        atomic_fetch_add(&g_sync_signals, 1);
    if (w && w->ctx && w->in_event) {
        if (sig != SIGUSR1 || ((uintptr_t)uc->uc_mcontext.gregs[REG_RIP] >= (uintptr_t)rs_ev_spin && (uintptr_t)uc->uc_mcontext.gregs[REG_RIP] <= (uintptr_t)rs_ev_spin_end))
            check_frame(w, uc, name);       /* spin: the interrupted state is exactly the loaded one; synchronous: so is the faulting state */
        if (sig == SIGUSR1 && (uintptr_t)uc->uc_mcontext.gregs[REG_RIP] >= (uintptr_t)rs_ev_spin && (uintptr_t)uc->uc_mcontext.gregs[REG_RIP] <= (uintptr_t)rs_ev_spin_end) {
            /* edit the interrupted context: sigreturn must install the EDITED values (r9, xmm3 q0, ymm7 high q0) */
            const u64 K = 0x5a5a1234a5a54321ull;
            u8 *fp = (u8 *)uc->uc_mcontext.fpregs;

            uc->uc_mcontext.gregs[REG_R9] ^= (greg_t)K;
            if (fp) {
                *(u64 *)(fp + 160 + 16 * 3) ^= K;
                if (*(u32 *)(fp + 464) == 0x46505853u && g_has_avx) {
                    *(u64 *)(fp + 576 + 16 * 7) ^= K;
                    *(u64 *)(fp + 512) |= 4;        /* XSTATE_BV[AVX]: a component in its init state is ignored by xrstor unless the handler marks it in use */
                }
            }
            w->mut++;
        } else if (sig == SIGSEGV && si->si_addr == NULL)
            uc->uc_mcontext.gregs[REG_RIP] += 3;
        else if (sig == SIGILL)
            uc->uc_mcontext.gregs[REG_RIP] += 2;
    } else if (sig != SIGUSR1) {
        _exit(77);                          /* an unexpected synchronous signal */
    }
    clobber_all();
    errno = save_errno;
}

/* ---- the worker ----------------------------------------------------------------------------------------------------------------------------------------------- */
static void fill_pattern(struct worker *w, struct rs_ctx *c, u64 seed, int variant)
{
    int i, j;

    for (i = 0; i < 16; i++)
        c->in_gp[i] = mix(seed ^ ((u64)(i + 1) << 56));
    for (i = 0; i < 16; i++)
        for (j = 0; j < 4; j++)
            ((u64 *)c->in_ymm[i])[j] = variant == 1 ? 0x3ff0000000000000ull : mix(seed ^ 0x5555ull ^ ((u64)(i * 4 + j + 100) << 32));
    /* INIT-state variants (the xsave init optimisation leaves STALE bytes in an area for a component that is in its init state, and a register that is ZERO right after a
     * non-zero one is exactly what a compiler's 'xorps xmm6,xmm6' zero register looks like): 2/3 = xmm6 and xmm7 zero in an otherwise live SSE state, upper YMM halves zero
     * (legacy-SSE code after vzeroupper); 4 = every vector register zero (SSE and AVX components in INIT); 5 = only the upper halves zero. */
    if (variant == 2 || variant == 3) {
        for (j = 0; j < 4; j++) { ((u64 *)c->in_ymm[6])[j] = 0; ((u64 *)c->in_ymm[7])[j] = 0; }
        for (i = 0; i < 16; i++) { ((u64 *)c->in_ymm[i])[2] = 0; ((u64 *)c->in_ymm[i])[3] = 0; }
    } else if (variant == 4) {
        for (i = 0; i < 16; i++) for (j = 0; j < 4; j++) ((u64 *)c->in_ymm[i])[j] = 0;
    } else if (variant == 5) {
        for (i = 0; i < 16; i++) { ((u64 *)c->in_ymm[i])[2] = 0; ((u64 *)c->in_ymm[i])[3] = 0; }
    }
    for (i = 0; i < 8; i++) {
        u64 b = variant == 1 && i == 0 ? 0x3ff0000000000000ull
                                       : ((mix(seed ^ 0xabcdull ^ ((u64)(i + 1) << 40)) & 0x800fffffffffffffull) | ((u64)(0x3f0 + (mix(seed + i) & 0x1f)) << 52));
        memcpy(&c->in_st[i], &b, 8);
    }
    c->in_mxcsr = 0x1f80u | ((u32)(mix(seed ^ 1) & 3) << 13) | ((u32)(mix(seed ^ 2) & 1) << 15) | ((u32)(mix(seed ^ 3) & 1) << 6);
    if (variant == 4)
        c->in_mxcsr = 0x1f80u;           /* default MXCSR + all-zero vector registers: the SSE and AVX components are in their INIT state (XINUSE clear) */
    {
        static const u16 pcs[3] = { 0x0000, 0x0200, 0x0300 };

        c->in_cw = (u16)(0x003f | pcs[mix(seed ^ 4) % 3] | ((mix(seed ^ 5) & 3) << 10));
    }
    (void)w;
}

static int pick_event(unsigned *rng)
{
    int total = 0, i, r;

    for (i = 0; i < EV_N; i++)
        if (g_event_mask & (1u << i))
            total += ev_weight[i];
    if (!total)
        return EV_SPIN;
    *rng = (unsigned)mix(*rng);
    r = (int)(*rng % (unsigned)total);
    for (i = 0; i < EV_N; i++)
        if (g_event_mask & (1u << i)) {
            if (r < ev_weight[i])
                return i;
            r -= ev_weight[i];
        }
    return EV_SPIN;
}


/* Fresh anonymous memory must read as ZERO, whatever the page was used for before (a double 1.0 where a NULL pointer belongs = a stale page); written data must survive. */
static void memz_report(struct worker *w, const char *what, unsigned char *base, size_t off, u64 got)
{
    char note[80];

    snprintf(note, sizeof(note), "%s%s", got == 0x3ff0000000000000ull ? "NOTE=double-1.0 " : "", "STALE-PAGE");
    report(w, what, "mem", 0, got, note);
    (void)base; (void)off;
}

static int memz_check_zero(struct worker *w, const char *what, unsigned char *base, size_t len)
{
    size_t i;

    for (i = 0; i < len; i += 8) {
        u64 v = *(volatile u64 *)(base + i);

        if (v) {
            memz_report(w, what, base, i, v);
            return 1;
        }
    }
    return 0;
}

static void memz_fill(unsigned char *base, size_t len, u64 seed)
{
    size_t i;

    for (i = 0; i < len; i += 8)
        *(volatile u64 *)(base + i) = i % 64 == 0 ? 0x3ff0000000000000ull : mix(seed + i);
}

static int memz_verify(struct worker *w, const char *what, unsigned char *base, size_t len, u64 seed)
{
    size_t i;

    for (i = 0; i < len; i += 8) {
        u64 want = i % 64 == 0 ? 0x3ff0000000000000ull : mix(seed + i), v = *(volatile u64 *)(base + i);

        if (v != want) {
            report(w, what, "mem", want, v, "NOTE=DATA-LOST-OR-CORRUPT");
            return 1;
        }
    }
    return 0;
}

static void do_memz(struct worker *w, u64 seed)
{
    unsigned op = (unsigned)(mix(seed) % 5);
    size_t pages = 1 + (size_t)(mix(seed ^ 7) % 48), len = pages * 4096;
    unsigned char *m;

    if (op == 0) {                                      /* fresh mapping: zero, then write, verify, unmap */
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            return;
        if (!memz_check_zero(w, "memz-fresh", m, len)) {
            memz_fill(m, len, seed);
            memz_verify(w, "memz-fresh-verify", m, len, seed);
        }
        munmap(m, len);
    } else if (op == 1) {                               /* the per-thread region: dirty it, drop it, it must be zero again */
        size_t first = (size_t)(mix(seed ^ 9) % (w->region_pages - pages)) * 4096;

        memz_fill(w->region + first, len, seed);
        memz_verify(w, "memz-region-verify", w->region + first, len, seed);
        madvise(w->region + first, len, MADV_DONTNEED);
        memz_check_zero(w, "memz-dontneed", w->region + first, len);
    } else if (op == 2) {                               /* MAP_FIXED over a dirty mapping must give zero pages */
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            return;
        memz_fill(m, len, seed);
        if (mmap(m, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m)
            memz_check_zero(w, "memz-fixed", m, len);
        munmap(m, len);
    } else if (op == 3) {                               /* mprotect cycle keeps the data */
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            return;
        memz_fill(m, len, seed);
        mprotect(m, len, PROT_READ);
        memz_verify(w, "memz-mprotect-ro", m, len, seed);
        mprotect(m, len, PROT_READ | PROT_WRITE);
        memz_verify(w, "memz-mprotect-rw", m, len, seed);
        munmap(m, len);
    } else {                                            /* mremap growth: old data kept, new tail zero */
        unsigned char *n;

        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            return;
        memz_fill(m, len, seed);
        n = mremap(m, len, len * 2, MREMAP_MAYMOVE);
        if (n != MAP_FAILED) {
            if (!memz_verify(w, "memz-mremap-keep", n, len, seed))
                memz_check_zero(w, "memz-mremap-tail", n + len, len);
            munmap(n, len * 2);
        } else {
            munmap(m, len);
        }
    }
}

static void *worker_main(void *arg)
{
    struct worker *w = arg;
    struct rs_ctx *c = aligned_alloc(64, sizeof(*c));
    unsigned rng = (unsigned)mix(w->tid + 1);
    u64 seed0 = mix(0x1234ull * (u64)(w->tid + 1)) ^ (u64)time(NULL);
    struct timespec ts_sleep = { 0, 50000 }, ts_wait = { 0, 1000000 }, ts_clock;
    int i;

    t_self = w;
    w->ltid = (pid_t)syscall(SYS_gettid);
    w->ctx = c;
    memset(c, 0, sizeof(*c));
    c->has_avx = (u64)g_has_avx;
    if (pipe(w->pipefd) || pipe(w->pipefd2))
        abort();
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, w->sock) || socketpair(AF_UNIX, SOCK_STREAM, 0, w->fdsock))
        abort();
    w->epfd = epoll_create1(0);
    if (pipe(w->ppipe))
        abort();
    w->pfd.fd = w->ppipe[0]; w->pfd.events = POLLIN;         /* a pipe nobody writes: ppoll always times out */
    {
        struct cmsghdr *cm;

        w->siov.iov_base = w->xbuf; w->siov.iov_len = 1;
        w->smh.msg_iov = &w->siov; w->smh.msg_iovlen = 1; w->smh.msg_control = w->sctl; w->smh.msg_controllen = sizeof(w->sctl);
        cm = CMSG_FIRSTHDR(&w->smh); cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &w->pipefd[0], sizeof(int));
        w->riov.iov_base = w->xbuf + 8; w->riov.iov_len = 1;
        w->rmh.msg_iov = &w->riov; w->rmh.msg_iovlen = 1; w->rmh.msg_control = w->rctl; w->rmh.msg_controllen = sizeof(w->rctl);
        w->vio.iov_base = w->vbuf; w->vio.iov_len = 8;
    }
    w->region_pages = 256;
    w->region = mmap(NULL, w->region_pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (w->region == MAP_FAILED)
        abort();
    while (!atomic_load(&g_stop)) {
        enum ev e = (enum ev)pick_event(&rng);
        u64 seed = seed0 + w->iter * 977 + (u64)w->tid * 0x10000;
        int variant = (int)(mix(seed) % 8 == 0 ? 1 : mix(seed ^ 0x77) % 8 < 3 ? 2 + (int)(mix(seed ^ 0x99) % 4) : 0);
        u64 exp_rax = 0, alt_rax = (u64)-4 /* -EINTR: a signal ended a timed sleep (not restarted) */;
        int check_rax = 0, skip_mask = 0;     /* bit i: do not compare gpr i */
        void *fn = (void *)rs_ev_syscall;
        u64 tls_self_before, tls_self_after;
        u32 pkru_want;
        char buf[32];

        w->iter++;
        fill_pattern(w, c, seed, variant);
        c->counter = 0;
        w->mut = 0;
        w->phase = 3;
        switch (e) {
        case EV_GETPID: c->in_gp[0] = 39; exp_rax = (u64)getpid(); check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_GETTID: c->in_gp[0] = 186; exp_rax = (u64)w->ltid; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_GETUID: c->in_gp[0] = 102; exp_rax = (u64)getuid(); check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_YIELD: c->in_gp[0] = 24; exp_rax = 0; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_CLOCK:
            c->in_gp[0] = 228; c->in_gp[7] = 1; c->in_gp[6] = (u64)(uintptr_t)&ts_clock; exp_rax = 0; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_NANOSLEEP:
            c->in_gp[0] = 35; c->in_gp[7] = (u64)(uintptr_t)&ts_sleep; c->in_gp[6] = 0; exp_rax = 0; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_FUTEX:
            w->futex_word = 0;
            c->in_gp[0] = 202; c->in_gp[7] = (u64)(uintptr_t)&w->futex_word; c->in_gp[6] = 128 /* FUTEX_WAIT|PRIVATE */; c->in_gp[2] = 0;
            c->in_gp[10] = (u64)(uintptr_t)&ts_wait; c->in_gp[8] = 0; c->in_gp[9] = 0; exp_rax = (u64)-110; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_PIPE:
            if (!w->pipe_full) { c->in_gp[0] = 1; c->in_gp[7] = (u64)w->pipefd[1]; c->in_gp[6] = (u64)(uintptr_t)&w->byte; c->in_gp[2] = 1; w->pipe_full = 1; }
            else { c->in_gp[0] = 0; c->in_gp[7] = (u64)w->pipefd[0]; c->in_gp[6] = (u64)(uintptr_t)&w->byte; c->in_gp[2] = 1; w->pipe_full = 0; }
            exp_rax = 1; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_RESTART:
            c->in_gp[0] = 0; c->in_gp[7] = (u64)w->pipefd2[0]; c->in_gp[6] = (u64)(uintptr_t)&w->byte; c->in_gp[2] = 1; exp_rax = 1; check_rax = 1;
            skip_mask = (1 << 0) | (1 << 1) | (1 << 11); w->restart_req = 1; break;
        case EV_SPIN: fn = (void *)rs_ev_spin; c->counter = 200000 + (mix(seed) % 800000); w->phase = 1; break;
        case EV_TOUCH:
            fn = (void *)rs_ev_touch; c->in_gp[7] = (u64)(uintptr_t)(w->region + 4096 * (w->region_next++ % w->region_pages)); break;
        case EV_SEGV: fn = (void *)rs_ev_touch; c->in_gp[7] = 0; w->phase = 2; break;
        case EV_UD: fn = (void *)rs_ev_ud; w->phase = 2; break;
        case EV_TRAP: fn = (void *)rs_ev_trap; w->phase = 2; break;
        case EV_PPOLL:
            c->in_gp[0] = 271; c->in_gp[7] = (u64)(uintptr_t)&w->pfd; c->in_gp[6] = 1; c->in_gp[2] = (u64)(uintptr_t)&ts_sleep; c->in_gp[10] = 0; c->in_gp[8] = 0; exp_rax = 0; check_rax = 1;
            skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_SOCK:
            if (!w->sock_full) { c->in_gp[0] = 1; c->in_gp[7] = (u64)w->sock[0]; c->in_gp[6] = (u64)(uintptr_t)w->xbuf; c->in_gp[2] = 8; w->sock_full = 1; }
            else { c->in_gp[0] = 0; c->in_gp[7] = (u64)w->sock[1]; c->in_gp[6] = (u64)(uintptr_t)w->xbuf; c->in_gp[2] = 8; w->sock_full = 0; }
            exp_rax = 8; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_SENDFD:
            if (!w->fd_sent) { c->in_gp[0] = 46; c->in_gp[7] = (u64)w->fdsock[0]; c->in_gp[6] = (u64)(uintptr_t)&w->smh; c->in_gp[2] = 0; w->fd_sent = 1; }
            else { c->in_gp[0] = 47; c->in_gp[7] = (u64)w->fdsock[1]; c->in_gp[6] = (u64)(uintptr_t)&w->rmh; c->in_gp[2] = 0; w->fd_sent = 0; w->rmh.msg_controllen = sizeof(w->rctl); w->got_fd = 1; }
            exp_rax = 1; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_EPOLL:
            c->in_gp[0] = 232; c->in_gp[7] = (u64)w->epfd; c->in_gp[6] = (u64)(uintptr_t)w->vbuf; c->in_gp[2] = 0 /* maxevents must be > 0 */; c->in_gp[2] = 1; c->in_gp[10] = 0; exp_rax = 0; check_rax = 1;
            skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_MPROT:
            c->in_gp[0] = 10; c->in_gp[7] = (u64)(uintptr_t)(w->region + 4096 * (w->region_next++ % w->region_pages)); c->in_gp[6] = 4096; c->in_gp[2] = 3; exp_rax = 0; check_rax = 1;
            skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_READV:
            if (!w->sock_full) { c->in_gp[0] = 1; c->in_gp[7] = (u64)w->sock[0]; c->in_gp[6] = (u64)(uintptr_t)w->xbuf; c->in_gp[2] = 8; w->sock_full = 1; }
            else { c->in_gp[0] = 19; c->in_gp[7] = (u64)w->sock[1]; c->in_gp[6] = (u64)(uintptr_t)&w->vio; c->in_gp[2] = 1; w->sock_full = 0; }
            exp_rax = 8; check_rax = 1; skip_mask = (1 << 0) | (1 << 1) | (1 << 11); break;
        case EV_MEMZ: do_memz(w, seed); atomic_fetch_add(&w->events[e], 1); atomic_fetch_add(&g_progress, 1); continue;
        case EV_XSAVE: fn = (void *)rs_ev_xsave; break;
        case EV_XSAVEOPT: fn = (void *)rs_ev_xsaveopt; break;
        case EV_XSAVEC: fn = (void *)rs_ev_xsavec; break;
        case EV_INT80:
            fn = (void *)rs_ev_int80; c->in_gp[0] = 20 /* ia32 getpid */; exp_rax = (u64)getpid(); check_rax = 1;
            skip_mask = 0xffff & ~((1 << 8) | (1 << 9) | (1 << 10) | (1 << 11) | (1 << 12) | (1 << 13) | (1 << 14) | (1 << 15)); skip_mask |= (1 << 4); break;
        default: break;
        }
        if (e == EV_INT80)
            skip_mask |= 0xff00;                /* r8-r15: the 32-bit entry may clear them; judged by the native control, not here */
        c->event_fn = (u64)(uintptr_t)fn;
        __asm__ volatile("mov %%fs:0, %0" : "=r"(tls_self_before));
        pkru_want = 0;
        if (g_pku) {
            pkru_want = (u32)(mix(seed ^ 0x77) & 0xfffffffcu);       /* key 0 stays open: every page uses it */
            __asm__ volatile("wrpkru" : : "a"(pkru_want), "c"(0), "d"(0) : "memory");
        }
        w->cur_event = (int)e;
        w->in_event = 1;
        rs_run(c);
        w->in_event = 0;
        if (g_pku) {
            u32 got, hi;

            __asm__ volatile("rdpkru" : "=a"(got), "=d"(hi) : "c"(0));
            if (got != pkru_want)
                report(w, ev_name[e], "pkru", pkru_want, got, NULL);
            __asm__ volatile("wrpkru" : : "a"(0), "c"(0), "d"(0) : "memory");
        }
        w->phase = 0;
        if (w->got_fd) {                       /* the descriptor that arrived with SCM_RIGHTS: close it (the event itself never issues a close) */
            struct cmsghdr *cm = CMSG_FIRSTHDR(&w->rmh);

            if (cm && cm->cmsg_type == SCM_RIGHTS) { int fd; memcpy(&fd, CMSG_DATA(cm), sizeof(fd)); close(fd); }
            w->got_fd = 0;
        }
        __asm__ volatile("mov %%fs:0, %0" : "=r"(tls_self_after));
        atomic_fetch_add(&w->events[e], 1);

        if (e == EV_SPIN && (w->mut & 1)) {         /* the edit the handler made to the interrupted context is the expected state */
            const u64 K = 0x5a5a1234a5a54321ull;

            c->in_gp[9] ^= K;
            ((u64 *)c->in_ymm[3])[0] ^= K;
            if (g_has_avx)
                ((u64 *)c->in_ymm[7])[2] ^= K;
        }
        /* ---- verify */
        if (tls_self_after != tls_self_before)
            report(w, ev_name[e], "fs:0", tls_self_before, tls_self_after, "NOTE=FS-base-changed");
        for (i = 0; i < 16; i++) {
            if (i == 4)
                continue;
            if (skip_mask & (1 << i))
                continue;
            if (c->out_gp[i] != c->in_gp[i])
                report(w, ev_name[e], gpr_name[i], c->in_gp[i], c->out_gp[i], classify(c->out_gp[i], c));
        }
        if (e == EV_INT80 && c->out_gp[0] == (u64)-38)
            atomic_fetch_add(&g_int80_enosys, 1);       /* the guest kernel has no 32-bit syscall table for this process: reported in the summary, not a register mismatch */
        else if (check_rax && c->out_gp[0] != exp_rax && !((e == EV_NANOSLEEP || e == EV_FUTEX || e == EV_PPOLL) && c->out_gp[0] == alt_rax))
            report(w, ev_name[e], "rax(result)", exp_rax, c->out_gp[0], NULL);
        for (i = 0; i < 16; i++) {
            if (memcmp(c->in_ymm[i], c->out_ymm[i], g_has_avx ? 32 : 16)) {
                int j;

                for (j = 0; j < (g_has_avx ? 4 : 2); j++)
                    if (((u64 *)c->in_ymm[i])[j] != ((u64 *)c->out_ymm[i])[j]) {
                        snprintf(buf, sizeof(buf), "%s%d.q%d", j < 2 ? "xmm" : "ymmhi", i, j);
                        report(w, ev_name[e], buf, ((u64 *)c->in_ymm[i])[j], ((u64 *)c->out_ymm[i])[j], classify(((u64 *)c->out_ymm[i])[j], c));
                        break;
                    }
            }
        }
        for (i = 0; i < 8; i++)
            if (memcmp(&c->in_st[i], &c->out_st[i], 8)) {
                u64 a, b;

                memcpy(&a, &c->in_st[i], 8);
                memcpy(&b, &c->out_st[i], 8);
                snprintf(buf, sizeof(buf), "st%d", i);
                report(w, ev_name[e], buf, a, b, classify(b, c));
            }
        if (c->out_mxcsr != c->in_mxcsr)
            report(w, ev_name[e], "mxcsr", c->in_mxcsr, c->out_mxcsr, NULL);
        if ((c->out_cw & 0x0f3f) != (c->in_cw & 0x0f3f))
            report(w, ev_name[e], "fpucw", c->in_cw, c->out_cw, NULL);
        for (i = 0; i < w->nherr; i++) {
            atomic_fetch_add(&g_hmismatch, 1);
            pthread_mutex_lock(&g_print);
            printf("REGSTRESS HANDLER tid=%d iter=%llu event=%s %s\n", w->tid, (unsigned long long)w->iter, ev_name[e], w->herr[i]);
            fflush(stdout);
            pthread_mutex_unlock(&g_print);
        }
        w->nherr = 0;
        atomic_fetch_add(&g_progress, 1);
    }
    return NULL;
}

/* ---- kicker, watchdog, main ------------------------------------------------------------------------------------------------------------------------------- */
static void *kicker_main(void *arg)
{
    unsigned rng = 12345 + (unsigned)(uintptr_t)arg;

    while (!atomic_load(&g_stop)) {
        struct worker *w;
        struct timespec ts = { 0, 0 };
        int i;

        rng = (unsigned)mix(rng);
        w = &g_w[rng % (unsigned)g_nthreads];
        if (w->restart_req) {                   /* a blocked read: interrupt it with a signal (SA_RESTART restarts it), then let it complete */
            ts.tv_nsec = 150000;
            nanosleep(&ts, NULL);
            syscall(SYS_tgkill, getpid(), w->ltid, SIGUSR1);
            ts.tv_nsec = 150000;
            nanosleep(&ts, NULL);
            syscall(SYS_tgkill, getpid(), w->ltid, SIGUSR1);
            ts.tv_nsec = 150000;
            nanosleep(&ts, NULL);
            if (write(w->pipefd2[1], "x", 1) != 1)
                abort();
            w->restart_req = 0;
            continue;
        }
        for (i = 0; i < g_nthreads; i++)
            if (g_w[i].restart_req)
                break;
        if (i < g_nthreads) {
            ts.tv_nsec = 20000;
            nanosleep(&ts, NULL);
            continue;
        }
        if (w->ltid && w->in_event)
            syscall(SYS_tgkill, getpid(), w->ltid, SIGUSR1);
        ts.tv_nsec = 20000 + (long)(rng % 200000);
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static unsigned parse_events(const char *s)
{
    unsigned m = 0;
    int i;
    char buf[256], *p, *save = NULL;

    if (!strcmp(s, "all"))
        return ~((1u << EV_XSAVEOPT) | (1u << EV_XSAVEC));
    snprintf(buf, sizeof(buf), "%s", s);
    for (p = strtok_r(buf, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        if (!strcmp(p, "all")) {
            m |= ~((1u << EV_XSAVEOPT) | (1u << EV_XSAVEC));
            continue;
        }
        for (i = 0; i < EV_N; i++)
            if (!strcmp(p, ev_name[i]) || !strcmp(p, ev_group[i]))
                m |= 1u << i;
    }
    return m;
}

int main(int argc, char **argv)
{
    int i;
    unsigned a, b, c, d;
    struct sigaction sa;
    pthread_t kick[2];
    unsigned long last = 0;
    int stalled = 0;

    g_nthreads = argc > 1 ? atoi(argv[1]) : 12;
    if (argc > 1 && strchr(argv[1], ':'))       /* "N:event,event" in one argument (lklctl spawn passes one mode + the duration) */
        g_event_mask = parse_events(strchr(argv[1], ':') + 1);
    g_seconds = argc > 2 ? atoi(argv[2]) : 30;
    if (argc > 3)
        srand((unsigned)atoi(argv[3]));
    if (argc > 4)
        g_event_mask = parse_events(argv[4]);
    if (g_nthreads < 1)
        g_nthreads = 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if ((c & (1u << 28)) && (c & (1u << 27))) {
        unsigned xl, xh;

        __asm__ volatile("xgetbv" : "=a"(xl), "=d"(xh) : "c"(0));
        g_has_avx = (xl & 6) == 6;
    }
    {
        unsigned a7, b7, c7, d7, xl, xh;

        __asm__ volatile("cpuid" : "=a"(a7), "=b"(b7), "=c"(c7), "=d"(d7) : "a"(7), "c"(0));
        if ((c7 & (1u << 4)) && g_has_avx) {                /* OSPKE */
            __asm__ volatile("xgetbv" : "=a"(xl), "=d"(xh) : "c"(0));
            if (xl & (1u << 9)) {
                g_pku = 1;
                rs_xs_mask = 0x207;
            }
        }
        if (b7 & (1u << 16))
            printf("REGSTRESS NOTE: CPU has AVX-512F; ZMM/k/ZMM_Hi256 are not exercised by this fixture\n");
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
    g_w = calloc((size_t)g_nthreads, sizeof(*g_w));
    printf("REGSTRESS START threads=%d seconds=%d avx=%d pku=%d events=0x%x pid=%d\n", g_nthreads, g_seconds, g_has_avx, g_pku, g_event_mask, (int)getpid());
    for (i = 0; i < g_nthreads; i++) {
        g_w[i].tid = i;
        pthread_create(&g_w[i].th, NULL, worker_main, &g_w[i]);
    }
    for (i = 0; i < 2; i++)
        pthread_create(&kick[i], NULL, kicker_main, (void *)(uintptr_t)i);
    for (i = 0; i < g_seconds * 2 && !stalled; i++) {
        struct timespec ts = { 0, 500000000 };

        nanosleep(&ts, NULL);
        if (i % 10 == 9) {
            unsigned long p = atomic_load(&g_progress);

            if (p == last) {
                int k;

                printf("REGSTRESS STALL: no progress for 5 s\n");
                for (k = 0; k < g_nthreads; k++)
                    printf("REGSTRESS STALL-STATE tid=%d ltid=%d in_event=%d event=%s restart_req=%d pipe_full=%d iter=%llu\n", k, (int)g_w[k].ltid, g_w[k].in_event,
                           ev_name[g_w[k].cur_event], g_w[k].restart_req, g_w[k].pipe_full, (unsigned long long)g_w[k].iter);
                stalled = 1;
            }
            last = p;
        }
    }
    atomic_store(&g_stop, 1);
    for (i = 0; i < g_nthreads; i++)
        if (write(g_w[i].pipefd2[1], "x", 1) < 0)     /* release a worker blocked in the restart read */
            (void)0;
    for (i = 0; i < g_nthreads; i++)
        if (!stalled)
            pthread_join(g_w[i].th, NULL);
    for (i = 0; i < 2; i++)
        if (!stalled)
            pthread_join(kick[i], NULL);
    {
        unsigned long ev[EV_N];
        int j;

        for (j = 0; j < EV_N; j++) {
            ev[j] = 0;
            for (i = 0; i < g_nthreads; i++)
                ev[j] += atomic_load(&g_w[i].events[j]);
        }
        printf("REGSTRESS EVENTS");
        for (j = 0; j < EV_N; j++)
            printf(" %s=%lu", ev_name[j], ev[j]);
        printf("\n");
    }
    printf("REGSTRESS RESULT %s int80_enosys=%lu iterations=%lu mismatches=%lu handler_mismatches=%lu async_signals=%lu sync_signals=%lu stalled=%d\n",
           atomic_load(&g_mismatches) || atomic_load(&g_hmismatch) || stalled ? "fail" : "pass", atomic_load(&g_int80_enosys), atomic_load(&g_progress), atomic_load(&g_mismatches),
           atomic_load(&g_hmismatch), atomic_load(&g_signals), atomic_load(&g_sync_signals), stalled);
    fflush(stdout);
    return atomic_load(&g_mismatches) || atomic_load(&g_hmismatch) || stalled ? 1 : 0;
}
