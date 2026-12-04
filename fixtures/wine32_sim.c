/* Stock Wine 11.0 selector/transition proof, no Wine modifications required.
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o /tmp/wine32_sim fixtures/wine32_sim.c -pthread
 * The .code32 and return blobs are copied below 4 GiB. No LDT replacement
 * or selector translation is used. Exit 77 means an unavailable capability.
 * Signals run on an alternate stack; raw arch_prctl restores libc TLS before
 * any libc use. Busy threads inherit a blocked SIGALRM mask so the interval
 * timer targets the compat runner. Each worker uses a distinct low TEB/stack.
 * all also runs the two-second competition storm; compat SECONDS selects it.
 * Negative tests use siglongjmp, never instruction decoding or RIP adjustment.
 * w11* modes run the BYTE-EXACT Wine 11.0 sequences on a Wine-shaped TEB / CPU area (docs/KERNEL_LKL_SEGMENT_ABI.md section 14): the dispatcher-return
 * and callback %fs loads (dlls/ntdll/unix/signal_x86_64.c:3176-3180, :1805-1809) and the wow64cpu return far jump (dlls/wow64cpu/cpu.c:208-214), so the
 * kernel's lkl_wine_patch templates match them exactly as they match stock Wine.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

struct state {
    uint32_t marker, pad;
    uint32_t entry; uint16_t cs, pad2;
    uint32_t ret; uint16_t cs64, pad3;
    uint64_t rsp, tls;
    volatile uint32_t loops, bad, stop;
    uint32_t iterations;
    unsigned char reserved[88];
    uint16_t fs;
};
_Static_assert(offsetof(struct state, fs) == 144, "assembly layout");
static uint16_t fs_sel, cs64, ss64;
static uint64_t main_tls;
static int failed, skipped;
static volatile sig_atomic_t armed, caught;
static sigjmp_buf escape;
static volatile unsigned long signals_seen, compat_signals, frame_bad;
static unsigned signal_cs;
static uint64_t deadline;
static unsigned char *code;
extern char w32[], w32_end[], back64[], back64_end[], enter_begin[], enter_end[];
extern char w11_begin[], w11_end[], w11_transition[], w11_transition_end[], w11_transition_neg[];
extern int alloc_fs(int, void *);
extern int tls_clear(int, void *);
extern unsigned transition(struct state *, int, int);
extern unsigned w11_selread(struct state *, unsigned);
extern unsigned w11_probe(struct state *, unsigned);

__asm__(
".text\n.globl alloc_fs\nalloc_fs:\n"
" push %rbx\n push %r12\n mov %rsp,%r12\n movl 4(%rsi),%esp\n"
" subl $0x20,%esp\n movl %edi,(%rsp)\n movl %esi,4(%rsp)\n"
" movl $-1,8(%rsp)\n movl $0x41,12(%rsp)\n movl %esp,%ebx\n movl $0xf3,%eax\n int $0x80\n"
" test %eax,%eax\n js 1f\n movl (%rsp),%eax\n leal 3(,%eax,8),%eax\n"
"1: mov %r12,%rsp\n pop %r12\n pop %rbx\n ret\n"
".globl transition\ntransition:\n push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n"
" mov %rdi,%r12\n mov %rdi,%r13\n mov %rdi,%rbp\n mov %rsp,24(%r12)\n"
".globl enter_begin\nenter_begin:\n"
" movw %ss,%ax\n mov %ax,%ds\n mov %ax,%es\n"
" cmpl $1,%edx\n je 2f\n cmpl $2,%edx\n je 3f\n"
" movw 144(%r13),%ax\n testw %ax,%ax\n jz 4f\n movw %ax,%fs\n jmp 4f\n"
"2: movw 144(%r13),%dx\n testw %dx,%dx\n jz 4f\n movw %dx,%fs\n jmp 4f\n"
"3: .byte 0x41,0x8e,0xa5,0x90,0,0,0\n"
"4: cmpl $2,%esi\n je 7f\n cmpl $1,%esi\n je 5f\n"
" movq 8(%r12),%rax\n push %rax\n leaq 65520(%r12),%r14\n xchgq %r14,%rsp\n .byte 0x41,0xff,0x2e\n"
"5: xor %eax,%eax\n movw %ss,%ax\n push %rax\n leaq 65520(%r12),%rax\n push %rax\n pushfq\n"
" movzwq 12(%r12),%rax\n push %rax\n movl 8(%r12),%eax\n push %rax\n iretq\n"
"7: movl %fs:0,%ebx\n jmp 8f\n"
".globl transition_return\ntransition_return:\n movl 40(%r12),%ebx\n"
"8: movl $158,%eax\n movl $0x1002,%edi\n movq 32(%r12),%rsi\n syscall\n mov %ebx,%eax\n"
".globl enter_end\nenter_end:\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbx\n pop %rbp\n ret\n"
".code32\n.globl w32\nw32:\n xor %ecx,%ecx\n"
"1: movl %fs:0,%eax\n cmpl 0(%ebp),%eax\n je 2f\n incl 44(%ebp)\n"
"2: add $7,%eax\n sub $7,%eax\n inc %ecx\n cmpl $0,48(%ebp)\n jne 3f\n cmpl $0,52(%ebp)\n je 1b\n cmpl 52(%ebp),%ecx\n jne 1b\n"
"3: movl %ecx,40(%ebp)\n ljmp *16(%ebp)\n.globl w32_end\nw32_end:\n"
".code64\n.globl back64\nback64:\n movq 24(%r12),%rsp\n movabs $transition_return,%rax\n jmp *%rax\n"
".globl back64_end\nback64_end:\n");

/* Wine 11.0, byte for byte.  rdi = state (its marker is what the 32-bit loop must read at %fs:0), rsi = the TEB, edx = 0: the dispatcher-return %fs load
 * (signal_x86_64.c:3176-3180, %dx), 1: the callback one (:1805-1809, %ax).  Then r13 = TlsSlots[WOW64_TLS_CPURESERVED] + 4 as in BTCpuSimulate (cpu.c:293-294)
 * and the far jump tail of syscall_32to64 / unix_call_32to64 (cpu.c:208-214).  The prologue matches `transition` so back64 -> transition_return unwinds it. */
__asm__(
".text\n.globl w11_transition\nw11_transition:\n push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n"
" mov %rdi,%r12\n"
".globl w11_begin\nw11_begin:\n"      /* from here on r12 = state (the signal handler's `special` range) */
" mov %rdi,%rbp\n mov %rsp,24(%r12)\n mov %rsi,%r13\n"
" movw %ss,%ax\n mov %ax,%ds\n mov %ax,%es\n"
" cmpl $1,%edx\n je 2f\n"
" movw 0x338(%r13),%dx\n testw %dx,%dx\n jz 1f\n movw %dx,%fs\n"
"1: jmp 3f\n"
"2: movw 0x338(%r13),%ax\n testw %ax,%ax\n jz 1f\n movw %ax,%fs\n"
"1:\n"
"3: movq 0x1488(%r13),%r13\n leaq 4(%r13),%r13\n subq $16,%rsp\n"
" movl 0xb8(%r13),%edx\n movl %edx,(%rsp)\n movl 0xbc(%r13),%edx\n movl %edx,4(%rsp)\n movl 0xc4(%r13),%r14d\n xchgq %r14,%rsp\n .byte 0x41,0xff,0x2e\n"
".globl w11_transition_end\nw11_transition_end:\n"
/* The same with one byte inserted into each template (a nop before testw, a nop before the r14d load): never matches, always emulated. */
".globl w11_transition_neg\nw11_transition_neg:\n push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n"
" mov %rdi,%r12\n mov %rdi,%rbp\n mov %rsp,24(%r12)\n mov %rsi,%r13\n"
" movw %ss,%ax\n mov %ax,%ds\n mov %ax,%es\n"
" movw 0x338(%r13),%dx\n nop\n testw %dx,%dx\n jz 1f\n movw %dx,%fs\n"
"1: movq 0x1488(%r13),%r13\n leaq 4(%r13),%r13\n subq $16,%rsp\n"
" movl 0xb8(%r13),%edx\n movl %edx,(%rsp)\n movl 0xbc(%r13),%edx\n movl %edx,4(%rsp)\n nop\n movl 0xc4(%r13),%r14d\n xchgq %r14,%rsp\n .byte 0x41,0xff,0x2e\n"
/* r12 = state for the signal handler; load `esi` into %fs, return the selector the CPU then holds / the dword at %fs:0; restore libc's FS base. */
".globl w11_selread\nw11_selread:\n push %r12\n mov %rdi,%r12\n movw %si,%fs\n xor %eax,%eax\n movw %fs,%ax\n push %rax\n"
" movl $158,%eax\n movl $0x1002,%edi\n movq 32(%r12),%rsi\n syscall\n pop %rax\n pop %r12\n ret\n"
".globl w11_probe\nw11_probe:\n push %r12\n mov %rdi,%r12\n movw %si,%fs\n movl %fs:0,%eax\n push %rax\n"
" movl $158,%eax\n movl $0x1002,%edi\n movq 32(%r12),%rsi\n syscall\n pop %rax\n pop %r12\n ret\n"
".globl w11_end\nw11_end:\n"
/* i386 set_thread_area(entry) with Linux's "empty" descriptor (read_exec_only | seg_not_present): clears the slot. */
".globl tls_clear\ntls_clear:\n push %rbx\n push %r12\n mov %rsp,%r12\n movl 4(%rsi),%esp\n"
" subl $0x20,%esp\n movl %edi,(%rsp)\n movl $0,4(%rsp)\n movl $0,8(%rsp)\n movl $0x28,12(%rsp)\n movl %esp,%ebx\n movl $0xf3,%eax\n int $0x80\n"
" mov %r12,%rsp\n pop %r12\n pop %rbx\n ret\n");

static long raw(long n, long a, long b)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}
static void result(const char *label, int ok, uint64_t loops, uint64_t bad)
{
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"%s\",\"ok\":%s,\"loops\":%"PRIu64",\"signals_in_compat\":%lu,\"signals\":%lu,\"signal_cs\":%u,\"frame_mismatches\":%lu,\"mismatches\":%"PRIu64",\"signal\":%d,\"fs_sel\":%u,\"cs_sel\":35}\n", label, ok ? "true" : "false", loops, compat_signals, signals_seen, signal_cs, frame_bad, bad, caught, fs_sel);
    if (!ok) failed = 1;
    signals_seen=compat_signals=frame_bad=signal_cs=0;
}
static uint64_t now(void)
{
    struct timespec ts;
    raw(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static void handler(int sig, siginfo_t *info, void *v)
{
    ucontext_t *u = v;
    uintptr_t ip = u->uc_mcontext.gregs[REG_RIP];
    uint16_t oldfs;
    __asm__ volatile("movw %%fs,%0" : "=r"(oldfs));
    int special = (ip >= (uintptr_t)enter_begin && ip < (uintptr_t)enter_end) ||
                  (ip >= (uintptr_t)w11_begin && ip < (uintptr_t)w11_end) ||
                  (ip >= (uintptr_t)code && ip < (uintptr_t)code + 8192);
    struct state *s = special ? (void *)(uintptr_t)u->uc_mcontext.gregs[REG_R12] : NULL;
    raw(SYS_arch_prctl, 0x1002, s ? s->tls : main_tls);
    (void)info;
    if (sig != SIGALRM) {
        if (armed) { caught = sig; siglongjmp(escape, 1); }
        _exit(128 + sig);
    }
    signals_seen++;
    if ((u->uc_mcontext.gregs[REG_CSGSFS] & 0xffff) == 0x23) {
        compat_signals++;
        signal_cs = u->uc_mcontext.gregs[REG_CSGSFS] & 0xffff;
        oldfs = fs_sel;
        if (!s || ip < (uintptr_t)code || ip >= (uintptr_t)code + (w32_end-w32)) frame_bad++;
        if (s && now() >= deadline) s->stop = 1;
    } else if (ip >= (uintptr_t)code && ip < (uintptr_t)code + (w32_end-w32)) frame_bad++;
    if (special && oldfs) __asm__ volatile("movw %0,%%fs" :: "r"(oldfs));
}
static struct state *new_state(unsigned marker)
{
    struct state *s = mmap(NULL, 65536, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT, -1, 0);
    if (s == MAP_FAILED) { perror("mmap state"); exit(1); }
    s->marker = marker;
    s->pad = (uintptr_t)s + 65520; /* Wine TEB StackBase at +4 */
    s->entry = (uintptr_t)code; s->cs = 0x23;
    s->ret = (uintptr_t)code + 4096; s->cs64 = cs64;
    raw(SYS_arch_prctl, 0x1003, (long)&s->tls);
    s->iterations = 1000000; s->fs = fs_sel;
    return s;
}
static int allocate(struct state *s, int entry)
{
    return alloc_fs(entry, s);
}
static int guarded(struct state *s, int mode, int form)
{
    caught = 0;
    if (!sigsetjmp(escape, 1)) { armed = 1; transition(s, mode, form); }
    armed = 0;
    return caught;
}
static void *busy(void *unused)
{
    (void)unused;
    for (;;) { pthread_testcancel(); for (unsigned i=0;i<10000;i++) __asm__ volatile(""); }
    return NULL;
}
static pthread_t *competition(unsigned *n)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    *n = cpus > 0 ? (unsigned)cpus * 2 : 2;
    pthread_t *t = calloc(*n, sizeof(*t));
    if (!t) { perror("calloc"); exit(1); }
    unsigned made = 0;
    sigset_t blocked, previous;
    sigemptyset(&blocked); sigaddset(&blocked, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    for (; made < *n; made++) if (pthread_create(t+made,NULL,busy,NULL)) break;
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (made != *n) failed = 1;
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"competition\",\"requested\":%u,\"started\":%u}\n", *n, made);
    *n = made;
    return t;
}
static void stop_competition(pthread_t *t, unsigned n)
{
    for (unsigned i=0;i<n;i++) pthread_cancel(t[i]);
    for (unsigned i=0;i<n;i++) pthread_join(t[i],NULL);
    free(t);
}
struct thread_result { uint64_t loops, bad; int alloc; };
static void *worker(void *arg)
{
    struct thread_result *r = arg;
    struct state *s = new_state(0x57490000u ^ (uint32_t)(uintptr_t)r);
    r->alloc = allocate(s, fs_sel >> 3);
    if (r->alloc == fs_sel) for (unsigned i=0;i<100;i++) {
        s->loops = s->bad = 0; s->iterations = 20000;
        transition(s, i & 1, i % 3);
        r->loops += s->loops; r->bad += s->bad;
        sched_yield();
    }
    munmap(s,65536);
    return NULL;
}
static void threads(void)
{
    pthread_t t[4]; struct thread_result r[4] = {{0}};
    unsigned n; pthread_t *load = competition(&n);
    unsigned made = 0;
    for (;made<4;made++) if (pthread_create(t+made,NULL,worker,r+made)) break;
    uint64_t loops=0,bad=0; int ok=made==4;
    for (unsigned i=0;i<made;i++) { pthread_join(t[i],NULL); loops+=r[i].loops; bad+=r[i].bad; if(r[i].alloc!=fs_sel)ok=0; }
    stop_competition(load,n);
    result("threads",ok && !bad && loops==8000000,loops,bad);
}
static void storm(struct state *s, unsigned seconds, int compete)
{
    unsigned n=0; pthread_t *load = compete ? competition(&n) : NULL;
    struct itimerval on={{0,1000},{0,1000}}, off={{0,0},{0,0}};
    s->stop=s->loops=s->bad=0; s->iterations=0;
    signals_seen=compat_signals=frame_bad=0;
    deadline=now()+(uint64_t)seconds*1000000000;
    setitimer(ITIMER_REAL,&on,NULL);
    int fault=guarded(s,0,2);
    setitimer(ITIMER_REAL,&off,NULL);
    if(load)stop_competition(load,n);
    result(compete ? "compat" : "signals",!fault && s->loops && !s->bad && compat_signals && !frame_bad,s->loops,s->bad);
}

/* ---- Wine 11.0 byte-exact sequences on a Wine-shaped TEB (docs/KERNEL_LKL_SEGMENT_ABI.md section 14) ------------------------------------------------------ */
#define W11_TEB_SIZE 0x2000u
struct w11 { unsigned char *teb, *cpu; };
typedef unsigned (*w11_fn)(struct state *, void *, int);
static const char *self_path;
static void w11_reset(struct w11 *w, uint32_t fs)
{
    memset(w->teb, 0, W11_TEB_SIZE);                               /* virtual_alloc_teb zeroes a reused TEB (dlls/ntdll/unix/virtual.c:4080-4084) */
    *(uint64_t *)(void *)(w->teb + 0x30) = (uintptr_t)w->teb;     /* NT_TIB.Self */
    *(uint64_t *)(void *)(w->teb + 0x1488) = (uintptr_t)w->cpu;   /* TlsSlots[WOW64_TLS_CPURESERVED] */
    *(volatile uint32_t *)(void *)(w->teb + 0x338) = fs;          /* amd64_thread_data()->fs = fs32_sel (signal_x86_64.c:2792) */
}
static void w11_init(struct w11 *w, uint32_t fs)
{
    w->teb = mmap(NULL, W11_TEB_SIZE, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    w->cpu = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (w->teb == MAP_FAILED || w->cpu == MAP_FAILED) { perror("mmap teb"); exit(1); }
    w11_reset(w, fs);
}
static void w11_free(struct w11 *w) { munmap(w->teb, W11_TEB_SIZE); munmap(w->cpu, 4096); }
static void w11_bind(const struct w11 *w) { raw(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, (long)w->teb); }  /* init_syscall_frame: GS base = TEB (signal_x86_64.c:2908) */
static uint32_t w11_teb_fs(const struct w11 *w) { return *(volatile uint32_t *)(void *)(w->teb + 0x338); }
static w11_fn w11_main(void) { return (w11_fn)(void *)w11_transition; }
static w11_fn w11_neg(void) { return (w11_fn)(void *)w11_transition_neg; }
static void w11_round(w11_fn fn, struct state *s, const struct w11 *w, int form)
{
    volatile uint32_t *ctx = (volatile uint32_t *)(void *)(w->cpu + 4);
    ctx[0xb8 / 4] = (uint32_t)(uintptr_t)code;                    /* context->Eip */
    ctx[0xbc / 4] = 0x23;                                          /* context->SegCs <- wow64cpu's cs32_sel at every entry (cpu.c:189-190) */
    ctx[0xc4 / 4] = (uint32_t)((uintptr_t)s + 65520);              /* context->Esp */
    s->loops = s->bad = 0;
    fn(s, w->teb, form);
}
static int w11_run(w11_fn fn, struct state *s, const struct w11 *w, unsigned rounds, uint64_t *loops, uint64_t *bad)
{
    caught = 0;
    s->iterations = 1;
    if (!sigsetjmp(escape, 1)) {
        armed = 1;
        for (unsigned i = 0; i < rounds; i++) { w11_round(fn, s, w, i & 1); *loops += s->loops; *bad += s->bad; }
    }
    armed = 0;
    return caught;
}
/* The movl 0xbc(%r13),%edx of a far-jump tail ending at `end`: 0 original bytes, 1 the kernel's `mov $imm32,%edx; nop` (imm in *imm), -1 anything else. */
static int w11_text_state(const unsigned char *end, unsigned *imm)
{
    static const unsigned char orig[7] = {0x41, 0x8b, 0x95, 0xbc, 0, 0, 0};
    const unsigned char *p = end - 24;

    *imm = 0;
    if (!memcmp(p, orig, sizeof(orig))) return 0;
    if (p[0] == 0xba && p[5] == 0x66 && p[6] == 0x90) { memcpy(imm, p + 1, 4); return 1; }
    return -1;
}
static uint64_t exe_hash(void)
{
    static unsigned char buf[65536];
    uint64_t h = 1469598103934665603ull;
    ssize_t n;
    int fd = self_path ? open(self_path, O_RDONLY) : -1;

    if (fd < 0) return 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) for (ssize_t i = 0; i < n; i++) h = (h ^ buf[i]) * 1099511628211ull;
    close(fd);
    return h;
}
static void w11_print(const char *label, int ok, unsigned rounds, uint64_t loops, uint64_t bad, uint32_t teb_fs, int text, unsigned imm, const char *extra)
{
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"w11\",\"label\":\"%s\",\"ok\":%s,\"rounds\":%u,\"loops\":%"PRIu64",\"bad\":%"PRIu64",\"teb_fs\":%u,\"text\":%d,\"imm\":%u,\"signal\":%d%s}\n",
           label, ok ? "true" : "false", rounds, loops, bad, teb_fs, text, imm, caught, extra ? extra : "");
    if (!ok) failed = 1;
}
static void mode_w11(struct state *s)
{
    struct w11 w;
    uint64_t h0 = exe_hash(), loops = 0, bad = 0, h1;
    unsigned rounds = 100000, imm;
    char extra[96];
    int sig, text;

    w11_init(&w, fs_sel); w11_bind(&w);
    sig = w11_run(w11_main(), s, &w, rounds, &loops, &bad);
    h1 = exe_hash();
    text = w11_text_state((const unsigned char *)w11_transition_end, &imm);
    snprintf(extra, sizeof(extra), ",\"exe_hash_known\":%s,\"exe_unchanged\":%s", h0 ? "true" : "false", h0 == h1 ? "true" : "false");
    w11_print("w11", !sig && loops == rounds && !bad && h0 == h1 && text >= 0, rounds, loops, bad, w11_teb_fs(&w), text, imm, extra);
    w11_free(&w);
}
struct w11_worker { pthread_barrier_t *bar; struct w11 *shared; unsigned rounds; uint64_t loops, bad; uint32_t teb_fs; int alloc, sig; };
static void *w11_thread(void *arg)
{
    struct w11_worker *r = arg;
    struct w11 own, *w = r->shared ? r->shared : &own;
    struct state *s = new_state(0x57310000u ^ (uint32_t)(uintptr_t)r);

    r->alloc = allocate(s, fs_sel >> 3);
    if (!r->shared) w11_init(&own, fs_sel);
    w11_bind(w);
    if (r->bar) pthread_barrier_wait(r->bar);
    s->iterations = 1;
    if (r->alloc == (int)fs_sel)
        for (unsigned i = 0; i < r->rounds; i++) { w11_round(w11_main(), s, w, i & 1); r->loops += s->loops; r->bad += s->bad; }
    r->teb_fs = w11_teb_fs(w);
    if (!r->shared) w11_free(&own);
    munmap(s, 65536);
    return NULL;
}
static void mode_w11threads(void)
{
    enum { N = 8, ROUNDS = 20000, CHURN = 32, CHURN_ROUNDS = 200 };
    pthread_t t[N];
    struct w11_worker r[N];
    pthread_barrier_t bar;
    struct w11 shared;
    uint64_t loops = 0, bad = 0, churn_loops = 0, churn_bad = 0;
    unsigned distinct = 0;
    int ok = 1;
    char extra[160];

    memset(r, 0, sizeof(r));
    pthread_barrier_init(&bar, NULL, N);
    for (unsigned i = 0; i < N; i++) {
        r[i].bar = &bar; r[i].rounds = ROUNDS;
        if (pthread_create(t + i, NULL, w11_thread, r + i)) { printf("{\"fixture\":\"wine32_sim\",\"event\":\"w11\",\"label\":\"w11threads\",\"ok\":false,\"reason\":\"pthread_create\"}\n"); _exit(1); }
    }
    for (unsigned i = 0; i < N; i++) {
        unsigned j;
        pthread_join(t[i], NULL);
        loops += r[i].loops; bad += r[i].bad;
        if (r[i].alloc != (int)fs_sel) ok = 0;
        for (j = 0; j < i && r[j].teb_fs != r[i].teb_fs; j++) ;
        if (j == i) distinct++;
    }
    /* Wine's TEB reuse: the creator zeroes a freed TEB and sets fs = fs32_sel (virtual_alloc_teb + signal_alloc_thread) before the new thread runs. */
    w11_init(&shared, fs_sel);
    for (unsigned i = 0; i < CHURN; i++) {
        struct w11_worker c;
        pthread_t th;

        memset(&c, 0, sizeof(c));
        c.shared = &shared; c.rounds = CHURN_ROUNDS;
        w11_reset(&shared, fs_sel);
        if (pthread_create(&th, NULL, w11_thread, &c)) { ok = 0; break; }
        pthread_join(th, NULL);
        churn_loops += c.loops; churn_bad += c.bad;
        if (c.alloc != (int)fs_sel) ok = 0;
    }
    w11_free(&shared);
    snprintf(extra, sizeof(extra), ",\"threads\":%u,\"distinct_teb_fs\":%u,\"churn_threads\":%u,\"churn_loops\":%"PRIu64",\"churn_bad\":%"PRIu64, (unsigned)N, distinct, (unsigned)CHURN, churn_loops, churn_bad);
    w11_print("w11threads", ok && loops == (uint64_t)N * ROUNDS && !bad && churn_loops == (uint64_t)CHURN * CHURN_ROUNDS && !churn_bad,
              N * ROUNDS, loops, bad, r[0].teb_fs, -1, 0, extra);
}
static void mode_w11fork(struct state *s)
{
    struct w11 w;
    uint64_t loops = 0, bad = 0;
    int sig, status = -1;
    pid_t pid;
    char extra[64];

    w11_init(&w, fs_sel); w11_bind(&w);
    sig = w11_run(w11_main(), s, &w, 1000, &loops, &bad);
    pid = fork();
    if (pid == 0) {
        uint64_t child_loops = 0, child_bad = 0;
        int child_sig = w11_run(w11_main(), s, &w, 2000, &child_loops, &child_bad);
        _exit(child_sig ? 3 : child_loops != 2000 ? 2 : child_bad ? 1 : 0);
    }
    if (pid > 0) waitpid(pid, &status, 0);
    snprintf(extra, sizeof(extra), ",\"child_status\":%d", status);
    w11_print("w11fork", !sig && loops == 1000 && !bad && pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1000, loops, bad, w11_teb_fs(&w), -1, 0, extra);
    w11_free(&w);
}
/* w11neg tmpl|shared|private|roteb: the cases the kernel must NOT patch (or may, for `private`), each in its own process so the driver's counters see it alone. */
static void mode_w11neg(struct state *s, const char *which)
{
    size_t len = (size_t)(w11_transition_end - w11_transition);
    unsigned rounds = 20000, imm = 0;
    uint64_t loops = 0, bad = 0;
    unsigned char *copy = NULL, saved[256];
    struct w11 w;
    w11_fn fn = w11_main();
    const unsigned char *end = (const unsigned char *)w11_transition_end;
    int sig, text, unchanged = 1;
    char extra[64];

    w11_init(&w, fs_sel); w11_bind(&w);
    if (!strcmp(which, "tmpl")) {
        fn = w11_neg();
        end = NULL;
        memcpy(saved, w11_transition_neg, sizeof(saved));
    } else if (!strcmp(which, "shared") || !strcmp(which, "private")) {
        copy = mmap(NULL, 4096, PROT_READ|PROT_WRITE|PROT_EXEC, (!strcmp(which, "shared") ? MAP_SHARED : MAP_PRIVATE)|MAP_ANONYMOUS, -1, 0);
        if (copy == MAP_FAILED || len > sizeof(saved)) { perror("mmap copy"); exit(1); }
        memcpy(copy, w11_transition, len); memcpy(saved, copy, len);
        fn = (w11_fn)(void *)copy;
        end = copy + len;
    } else if (!strcmp(which, "roteb")) {
        mprotect(w.teb, W11_TEB_SIZE, PROT_READ);
    } else {
        exit(2);
    }
    sig = w11_run(fn, s, &w, rounds, &loops, &bad);
    text = end ? w11_text_state(end, &imm) : -1;
    if (!strcmp(which, "tmpl")) unchanged = !memcmp(saved, w11_transition_neg, sizeof(saved));
    if (!strcmp(which, "shared")) unchanged = !memcmp(saved, copy, len);
    snprintf(extra, sizeof(extra), ",\"case\":\"%s\",\"code_unchanged\":%s", which, unchanged ? "true" : "false");
    w11_print("w11neg", !sig && loops == rounds && !bad && unchanged, rounds, loops, bad, w11_teb_fs(&w), text, imm, extra);
}
/* Signals taken inside compat code entered through the (possibly patched) Wine far jump: the frame must still say cs 0x23. */
static void mode_w11sig(struct state *s, unsigned seconds)
{
    struct w11 w;
    struct itimerval on = {{0, 1000}, {0, 1000}}, off = {{0, 0}, {0, 0}};
    uint64_t loops = 0, bad = 0;
    int sig;

    w11_init(&w, fs_sel); w11_bind(&w);
    sig = w11_run(w11_main(), s, &w, 10, &loops, &bad);
    s->stop = s->loops = s->bad = 0; s->iterations = 0;
    signals_seen = compat_signals = frame_bad = 0;
    deadline = now() + (uint64_t)seconds * 1000000000;
    setitimer(ITIMER_REAL, &on, NULL);
    caught = 0;
    if (!sigsetjmp(escape, 1)) { armed = 1; w11_round(w11_main(), s, &w, 0); }
    armed = 0;
    setitimer(ITIMER_REAL, &off, NULL);
    result("w11sig", !sig && !caught && loops == 10 && !bad && s->loops && !s->bad && compat_signals && !frame_bad, s->loops, s->bad);
    w11_free(&w);
}
/* The hazard the patch must not create: a thread that cleared its TLS slot and then loads the selector it had (a stale TEB value) must fault, never silently
 * get another thread's TEB32.  outcome: fault / aliased (the other thread's base) / own / other. */
struct w11_stale { pthread_mutex_t m; pthread_cond_t c; int phase; uint32_t xa, xb; int clear_rc, alloc_a, alloc_b; const char *outcome; };
static void w11_stale_wait(struct w11_stale *x, int phase) { pthread_mutex_lock(&x->m); while (x->phase < phase) pthread_cond_wait(&x->c, &x->m); pthread_mutex_unlock(&x->m); }
static void w11_stale_set(struct w11_stale *x, int phase) { pthread_mutex_lock(&x->m); x->phase = phase; pthread_cond_broadcast(&x->c); pthread_mutex_unlock(&x->m); }
static void *w11_stale_b(void *arg)
{
    struct w11_stale *x = arg;
    struct state *s = new_state(0x5742bbbbu);
    struct w11 w;
    uint64_t loops = 0, bad = 0;

    w11_stale_wait(x, 1);
    x->alloc_b = allocate(s, fs_sel >> 3);
    w11_init(&w, fs_sel); w11_bind(&w);
    w11_run(w11_main(), s, &w, 10, &loops, &bad);
    x->xb = w11_selread(s, w11_teb_fs(&w));
    w11_stale_set(x, 2);
    w11_stale_wait(x, 3);                                          /* keep the alias live until A has probed */
    return NULL;
}
static void *w11_stale_a(void *arg)
{
    struct w11_stale *x = arg;
    struct state *s = new_state(0x5741aaaau);
    struct w11 w;
    uint64_t loops = 0, bad = 0;
    unsigned v;

    x->alloc_a = allocate(s, fs_sel >> 3);
    w11_init(&w, fs_sel); w11_bind(&w);
    w11_run(w11_main(), s, &w, 10, &loops, &bad);
    x->xa = w11_selread(s, w11_teb_fs(&w));
    x->clear_rc = tls_clear(fs_sel >> 3, s);
    w11_stale_set(x, 1);
    w11_stale_wait(x, 2);
    caught = 0;
    if (!sigsetjmp(escape, 1)) {
        armed = 1;
        v = w11_probe(s, x->xa);
        armed = 0;
        x->outcome = v == 0x5742bbbbu ? "aliased" : v == 0x5741aaaau ? "own" : "other";
    } else {
        armed = 0;
        x->outcome = "fault";
    }
    w11_stale_set(x, 3);
    return NULL;
}
static void mode_w11stale(void)
{
    struct w11_stale x = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, 0, 0, 0, "none"};
    pthread_t a, b;

    pthread_create(&b, NULL, w11_stale_b, &x);
    pthread_create(&a, NULL, w11_stale_a, &x);
    pthread_join(a, NULL); pthread_join(b, NULL);
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"w11stale\",\"ok\":%s,\"xa\":%u,\"xb\":%u,\"clear_rc\":%d,\"alloc_a\":%d,\"alloc_b\":%d,\"outcome\":\"%s\"}\n",
           x.clear_rc == 0 && x.alloc_a == (int)fs_sel && x.alloc_b == (int)fs_sel ? "true" : "false", x.xa, x.xb, x.clear_rc, x.alloc_a, x.alloc_b, x.outcome);
    if (x.clear_rc != 0 || x.alloc_a != (int)fs_sel || x.alloc_b != (int)fs_sel) failed = 1;
}
/* bench [form|all] [n]: ns per round trip, 64-bit -> compat -> 64-bit + one raw arch_prctl (what Wine's dispatcher entry does without FSGSBASE).
 * ljmp / iretq / fsload: this fixture's own (never patched) sequences, 2 / 2 / 1 emulated #GP each; w11: Wine's byte-exact %fs load + far jump (the
 * patchable templates); w11neg: the same with one byte off (never patched). */
static void bench(struct state *s, const char *which, unsigned n)
{
    static const char *names[] = {"ljmp", "iretq", "fsload", "w11", "w11neg"};
    struct w11 w, wn;

    w11_init(&w, fs_sel); w11_init(&wn, fs_sel); w11_bind(&w);
    for (int m = 0; m < 5; m++) {
        uint64_t t0 = 0, t1;

        if (which && strcmp(which, "all") && strcmp(which, names[m])) continue;
        s->iterations = 1;
        for (unsigned k = 0; k < 200 + n; k++) {
            if (k == 200) t0 = now();
            if (m < 3) transition(s, m, m == 2 ? 0 : (m == 1 ? 2 : 0));
            else if (m == 3) w11_round(w11_main(), s, &w, k & 1);
            else w11_round(w11_neg(), s, &wn, 0);
        }
        t1 = now();
        printf("{\"fixture\":\"wine32_sim\",\"event\":\"bench\",\"form\":\"%s\",\"calls\":%u,\"ns_per_call\":%llu,\"teb_fs\":%u}\n", names[m], n,
               (unsigned long long)((t1 - t0) / n), m == 4 ? w11_teb_fs(&wn) : w11_teb_fs(&w));
    }
    w11_free(&w); w11_free(&wn);
}
/* Lease load for `benchload`: a separate process whose threads enter Linux back to back (uname is never served by the core's fast table). */
static void *uname_loop(void *unused)
{
    struct utsname u;

    (void)unused;
    for (;;) raw(SYS_uname, (long)&u, 0);
    return NULL;
}
static pid_t start_load(unsigned threads)
{
    pid_t pid = fork();

    if (pid == 0) {
        pthread_t t;
        for (unsigned i = 1; i < threads; i++) pthread_create(&t, NULL, uname_loop, NULL);
        uname_loop(NULL);
    }
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"load\",\"pid\":%d,\"threads\":%u}\n", (int)pid, threads);
    usleep(200000);
    return pid;
}
int main(int argc,char **argv)
{
    const char *mode=argc>1?argv[1]:"all";
    int all=!strcmp(mode,"all");
    static const char *const modes[]={"alloc","ljmp","iretq","fsload","signals","threads","negative","compat","bench","benchload",
                                      "w11","w11threads","w11fork","w11neg","w11sig","w11stale",NULL};
    int known=all;
    for(int i=0;modes[i];i++) if(!strcmp(mode,modes[i])) known=1;
    if(!known) return 2;
    self_path=argv[0];
    setvbuf(stdout,NULL,_IOLBF,0);
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"ready\",\"pid\":%d}\n",getpid());
    raw(SYS_arch_prctl,0x1003,(long)&main_tls);
    __asm__ volatile("movw %%cs,%0; movw %%ss,%1":"=m"(cs64),"=m"(ss64));
    code=mmap(NULL,8192,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    if(code==MAP_FAILED) { perror("mmap code"); return 1; }
    memcpy(code,w32,w32_end-w32); memcpy(code+4096,back64,back64_end-back64);
    stack_t alt={.ss_sp=mmap(NULL,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0),.ss_size=65536};
    if(alt.ss_sp==MAP_FAILED || sigaltstack(&alt,NULL)) { perror("sigaltstack"); return 1; }
    struct sigaction sa={.sa_sigaction=handler,.sa_flags=SA_SIGINFO|SA_ONSTACK};
    sigemptyset(&sa.sa_mask); sigaction(SIGSEGV,&sa,NULL); sigaction(SIGBUS,&sa,NULL); sigaction(SIGILL,&sa,NULL); sigaction(SIGALRM,&sa,NULL);
    struct state *s=new_state(0x57494e45);
    int sel=allocate(s,-1);
    if(sel<0) {
        printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"alloc\",\"ok\":false,\"skipped\":true,\"reason\":\"int80 set_thread_area unavailable\",\"errno\":%d}\n",-sel);
        skipped=1; goto done;
    }
    fs_sel=sel; s->fs=sel;
    if(all || !strcmp(mode,"alloc")) {
        int again=allocate(s,fs_sel>>3);
        result("alloc",sel==0x63 && again==sel,0,0);
    }
    if(all || !strcmp(mode,"fsload")) for(int f=0;f<3;f++) {
        static const char *labels[]={"fsload-ax","fsload-dx","fsload-memory"};
        caught=0; unsigned marker=0;
        if(!sigsetjmp(escape,1)) { armed=1; marker=transition(s,2,f); }
        armed=0; result(labels[f],!caught && marker==s->marker,1,marker!=s->marker);
    }
    if(!strcmp(mode,"w11")) mode_w11(s);
    if(!strcmp(mode,"w11threads")) mode_w11threads();
    if(!strcmp(mode,"w11fork")) mode_w11fork(s);
    if(!strcmp(mode,"w11neg")) mode_w11neg(s,argc>2?argv[2]:"tmpl");
    if(!strcmp(mode,"w11sig")) mode_w11sig(s,argc>2?(unsigned)strtoul(argv[2],NULL,10):2);
    if(!strcmp(mode,"w11stale")) mode_w11stale();
    if(all || !strcmp(mode,"ljmp") || !strcmp(mode,"iretq") || !strcmp(mode,"signals") || !strcmp(mode,"threads") || !strcmp(mode,"compat") || !strcmp(mode,"bench") || !strcmp(mode,"benchload")) {
        int fault=guarded(s,0,0);
        if(fault) {
            printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"compat-capability\",\"ok\":false,\"skipped\":true,\"reason\":\"0x23 transition fault\",\"signal\":%d}\n",fault);
            skipped=1; goto negative;
        }
        if(all || !strcmp(mode,"ljmp")) result("ljmp",s->loops==s->iterations && !s->bad,s->loops,s->bad);
        if(all || !strcmp(mode,"iretq")) { s->loops=s->bad=0; fault=guarded(s,1,2); result("iretq",!fault && s->loops==s->iterations && !s->bad,s->loops,s->bad); }
        if(all || !strcmp(mode,"signals")) storm(s,1,0);
        if(all || !strcmp(mode,"threads")) threads();
        if(all || !strcmp(mode,"compat")) storm(s,argc>2?(unsigned)strtoul(argv[2],NULL,10):2,1);
        if(!strcmp(mode,"bench"))      /* bench [form|all] [n] */
            bench(s,argc>2?argv[2]:"all",argc>3?(unsigned)strtoul(argv[3],NULL,10):20000);
        if(!strcmp(mode,"benchload")) {   /* benchload THREADS [form|all] [n]: the same with a lease load in another process */
            pid_t load=start_load(argc>2?(unsigned)strtoul(argv[2],NULL,10):4);
            bench(s,argc>3?argv[3]:"all",argc>4?(unsigned)strtoul(argv[4],NULL,10):20000);
            if(load>0) { kill(load,SIGKILL); waitpid(load,NULL,0); }
        }
    }
negative:
    if(all || !strcmp(mode,"negative")) {
        s->fs=0x1f8; int f=guarded(s,2,0); result("negative-fs",f==SIGSEGV,0,0); s->fs=fs_sel;
        s->cs=0x1b; f=guarded(s,0,0); result("negative-ljmp",f==SIGSEGV,0,0);
        f=guarded(s,1,2); result("negative-iretq",f==SIGSEGV,0,0); s->cs=0x23;
    }
done:
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"done\",\"ok\":%s,\"skipped\":%s}\n",failed||skipped?"false":"true",skipped?"true":"false");
    return failed?1:skipped?77:0;
}
