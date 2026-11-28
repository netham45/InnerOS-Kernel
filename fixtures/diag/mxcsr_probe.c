/* Guest-visible x86-64 FPU state at syscall, scheduling and signal boundaries. */
#define _GNU_SOURCE
#include <stddef.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "mxcsr_probe requires Linux x86-64"
#ifndef MXP_CASE_C
#define MXP_CASE_C 0
#endif
#endif

struct state { unsigned mxcsr; unsigned short fcw; unsigned char xmm[16]; };

/* Snapshot the ELF entry state before the CRT/libc can use caller-saved XMM
 * registers, then give its _start the original stack and register values. */
static volatile struct state process_entry __attribute__((used));
_Static_assert(offsetof(struct state, mxcsr) == 0 &&
               offsetof(struct state, fcw) == 4 &&
               offsetof(struct state, xmm) == 6, "ELF entry snapshot layout");
__asm__(".pushsection .text\n"
        ".globl mxp_start\n"
        ".type mxp_start,@function\n"
        "mxp_start:\n"
        "endbr64\n"
        "stmxcsr process_entry(%rip)\n"
        "fnstcw process_entry+4(%rip)\n"
        "movdqu %xmm0, process_entry+6(%rip)\n"
        "jmp _start\n"
        ".size mxp_start, .-mxp_start\n"
        ".popsection");

static const unsigned char pattern[16] = {
    0x02, 0x13, 0x24, 0x35, 0x46, 0x57, 0x68, 0x79,
    0x8a, 0x9b, 0xac, 0xbd, 0xce, 0xdf, 0xe0, 0xf1
};
static const unsigned char ones[16] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
static const unsigned char zeros[16];
static _Alignas(16) char main_alt[65536];
static _Alignas(16) char worker_alt[65536];
static _Thread_local int base, signal_step, handler_hits;
static _Thread_local const char *signal_name;
static _Thread_local char *active_alt;
static _Thread_local unsigned long active_alt_size;
static unsigned ok, bad;

/* Compiled with -mgeneral-regs-only: the compiler never consumes XMM0 between
 * the instruction being measured and this contiguous three-register snapshot. */
static inline struct state snapshot(void)
{
    struct state s;
    __asm__ volatile("stmxcsr %0; fnstcw %1; movdqu %%xmm0, %2"
                     : "=m"(s.mxcsr), "=m"(s.fcw), "=m"(s.xmm) :: "memory");
    return s;
}

static inline void install_state(unsigned mxcsr, unsigned short fcw, const unsigned char *xmm)
{
    __asm__ volatile("ldmxcsr %0; fldcw %1; movdqu %2, %%xmm0"
                     :: "m"(mxcsr), "m"(fcw), "m"(*(const unsigned char (*)[16])xmm)
                     : "memory");
}

static char *literal(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}
static char *decimal(char *p, unsigned v)
{
    char digits[12]; unsigned count = 0;
    do { digits[count++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (count) *p++ = digits[--count];
    return p;
}
static char *hex(char *p, unsigned value, unsigned digits)
{
    static const char symbols[] = "0123456789abcdef";
    while (digits) {
        --digits;
        *p++ = symbols[(value >> (digits * 4)) & 15];
    }
    return p;
}
static void emit(const char *line, unsigned length)
{
    while (length) {
        ssize_t n = write(STDOUT_FILENO, line, length);
        if (n <= 0) return;
        line += n;
        length -= (unsigned)n;
    }
}
static void mismatch(unsigned n, const char *event, const char *field, unsigned got, unsigned want,
                     unsigned width)
{
    char line[256], *p = line;
    ++bad;
    p = literal(p, "MXP: BAD "); p = decimal(p, n);
    *p++ = ' '; p = literal(p, event); *p++ = ' ';
    p = literal(p, field); p = literal(p, " got=0x"); p = hex(p, got, width);
    p = literal(p, " want=0x"); p = hex(p, want, width); *p++ = '\n';
    emit(line, (unsigned)(p - line));
}
static void record(unsigned n, const char *event, struct state got,
                   unsigned mxcsr, unsigned short fcw, const unsigned char *xmm,
                   const char *extra)
{
    char line[320], *p = line;
    ++ok;
    p = literal(p, "MXP: "); p = decimal(p, n); *p++ = ' ';
    p = literal(p, event);
    p = literal(p, " mxcsr=0x"); p = hex(p, got.mxcsr, 8);
    p = literal(p, " fcw=0x"); p = hex(p, got.fcw, 4);
    p = literal(p, " xmm0=");
    for (unsigned i = 0; i != 16; ++i) p = hex(p, got.xmm[i], 2);
#if MXP_CASE_C
    p = literal(p, base >= 200 ? " case=C" : base == 100 ? " case=B" : " case=A");
#else
    p = literal(p, base == 100 ? " case=B" : " case=A");
#endif
    if (extra) { *p++ = ' '; p = literal(p, extra); }
    *p++ = '\n'; emit(line, (unsigned)(p - line));
    if (got.mxcsr != mxcsr) mismatch(n, event, "mxcsr", got.mxcsr, mxcsr, 8);
    if (got.fcw != fcw) mismatch(n, event, "fcw", got.fcw, fcw, 4);
    for (unsigned i = 0; i != 16; ++i)
        if (got.xmm[i] != xmm[i]) {
            char field[16], *end = literal(field, "xmm0[");
            end = decimal(end, i);
            *end++ = ']'; *end = '\0';
            mismatch(n, event, field, got.xmm[i], xmm[i], 2);
        }
}
static void check_call(unsigned n, const char *event, long got, long want)
{
    if (got != want) mismatch(n, event, "return", (unsigned)got, (unsigned)want, 8);
}
static void signal_handler(int sig, siginfo_t *info, void *context)
{
    struct state entry = snapshot();
    unsigned n = (unsigned)(base + signal_step);
    uintptr_t stack_pointer = (uintptr_t)&entry;
    record(n, signal_name, entry, 0x1f80, 0x037f, zeros, "handler_entry");
    if (info->si_signo != sig) mismatch(n, signal_name, "si_signo", info->si_signo, sig, 8);
    if (active_alt && (stack_pointer < (uintptr_t)active_alt ||
                       stack_pointer >= (uintptr_t)active_alt + active_alt_size))
        mismatch(n, signal_name, "onstack", 0, 1, 2);
    install_state(0x1fa0, 0x027f, ones);
    struct state changed = snapshot();
    record(n + 1, signal_name, changed, 0x1fa0, 0x027f, ones, "handler_modified_after_write");
    ++handler_hits;
    if (sig == SIGILL || sig == SIGSEGV)
        ((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP] += 2; /* ud2 / mov (%rax),%eax */
}
static void install_handlers(int onstack)
{
    struct sigaction action = { .sa_sigaction = signal_handler, .sa_flags = SA_SIGINFO | (onstack ? SA_ONSTACK : 0) };
    sigemptyset(&action.sa_mask);
    check_call((unsigned)(base + 90), "sigaction_usr1", sigaction(SIGUSR1, &action, NULL), 0);
    check_call((unsigned)(base + 91), "sigaction_ill", sigaction(SIGILL, &action, NULL), 0);
    check_call((unsigned)(base + 92), "sigaction_segv", sigaction(SIGSEGV, &action, NULL), 0);
}
static void set_altstack(char *memory, unsigned long size)
{
    stack_t stack = { .ss_sp = memory, .ss_size = size, .ss_flags = 0 };
    check_call((unsigned)(base + 93), "sigaltstack", sigaltstack(&stack, NULL), 0);
    active_alt = memory;
    active_alt_size = size;
}
static void send_signal(unsigned step, const char *event, int kind)
{
    signal_step = (int)step;
    signal_name = event;
    int before = handler_hits;
    long result;
    if (kind == 0) result = syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
    else if (kind == 1) result = raise(SIGUSR1);
    else if (kind == 2) result = kill(getpid(), SIGUSR1);
    else if (kind == 3) {
        __asm__ volatile("ud2" ::: "memory");
        result = 0;
    } else {
        __asm__ volatile("xor %%eax, %%eax; mov (%%rax), %%eax" ::: "rax", "memory");
        result = 0;
    }
    struct state returned = snapshot();
    check_call((unsigned)(base + step + 2), event, result, 0);
    check_call((unsigned)(base + step + 2), "handler_count", handler_hits - before, 1);
    record((unsigned)(base + step + 2), event, returned, 0x3f80, 0x027f, pattern, "after_sigreturn");
}
static void *worker(void *unused)
{
    base = (int)(uintptr_t)unused;
    active_alt = NULL;
    if (base == 100) set_altstack(worker_alt, sizeof(worker_alt));
    install_handlers(base == 100);
    install_state(0x3f80, 0x027f, pattern);
    struct state set = snapshot();
    record((unsigned)(base + 21), "worker", set, 0x3f80, 0x027f, pattern, "thread_set");
    send_signal(22, "worker_tgkill", 0);
    return NULL;
}
static void run_case(int onstack, struct state process_start)
{
    base = onstack ? 100 : 0;
    active_alt = NULL;
    record((unsigned)(base + 1), onstack ? "B_start" : "A_start", process_start,
           0x1f80, 0x037f, zeros, "process_start_snapshot");
    if (onstack) set_altstack(main_alt, sizeof(main_alt));
    install_handlers(onstack);
    install_state(0x3f80, 0x027f, pattern);
    struct state set = snapshot();
    record((unsigned)(base + 2), "set", set, 0x3f80, 0x027f, pattern, "ldmxcsr_fldcw_movdqu");
    (void)syscall(SYS_getpid);
    struct state after_getpid = snapshot();
    record((unsigned)(base + 3), "getpid", after_getpid, 0x3f80, 0x027f, pattern, NULL);
    check_call((unsigned)(base + 4), "sched_yield", sched_yield(), 0);
    struct state after_yield = snapshot();
    record((unsigned)(base + 4), "sched_yield", after_yield, 0x3f80, 0x027f, pattern, NULL);
    const struct timespec pause = { .tv_nsec = 1000000 };
    check_call((unsigned)(base + 5), "nanosleep", nanosleep(&pause, NULL), 0);
    struct state after_sleep = snapshot();
    record((unsigned)(base + 5), "nanosleep", after_sleep, 0x3f80, 0x027f, pattern, NULL);
    send_signal(6, "tgkill", 0);
    send_signal(9, "raise", 1);
    send_signal(12, "kill", 2);
    send_signal(15, "ud2", 3);
    send_signal(18, "segv", 4);
    pthread_t thread;
    int created = pthread_create(&thread, NULL, worker, (void *)(uintptr_t)base);
    check_call((unsigned)(base + 24), "pthread_create", created, 0);
    if (created == 0) check_call((unsigned)(base + 25), "pthread_join", pthread_join(thread, NULL), 0);
    /* pthread_join/libc may use XMM0. Establish the parent's fork image anew. */
    install_state(0x3f80, 0x027f, pattern);
    struct state before_fork = snapshot();
    record((unsigned)(base + 26), "before_fork", before_fork, 0x3f80, 0x027f, pattern, NULL);
    pid_t child = (pid_t)syscall(SYS_fork);
    if (child == 0) {
        struct state inherited = snapshot();
        record((unsigned)(base + 27), "fork_child", inherited, 0x3f80, 0x027f, pattern, NULL);
        _exit(bad ? 1 : 0);
    }
    if (child < 0) mismatch((unsigned)(base + 27), "fork", "pid", 0, 1, 2);
    else {
        int status = 0;
        check_call((unsigned)(base + 28), "wait4", syscall(SYS_wait4, child, &status, 0, NULL), child);
        check_call((unsigned)(base + 28), "child_exit_status", status, 0);
    }
    struct state after_fork = snapshot();
    record((unsigned)(base + 29), "fork_parent", after_fork, 0x3f80, 0x027f, pattern, NULL);
}
#if MXP_CASE_C
/* The original assembly fixture's signal ABI: raw rt_sigaction with
 * SA_ONSTACK|SA_RESTORER|SA_SIGINFO, and no libc/syscall in C1/C2/C4 handlers.
 * The handler records live state in globals without calling a C function. */
static volatile struct state c_entry, c_modified;
static volatile unsigned c_hits;
static volatile unsigned c_mode;
static volatile uintptr_t c_resume __attribute__((used));
static unsigned c_pid, c_tid;
static const unsigned c_initial_mxcsr = 0x1f80;
static const unsigned c_handler_mxcsr __attribute__((used)) = 0x3f80;
static const unsigned char c_pattern[16] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
};
struct kernel_sigaction {
    void (*handler)(int, siginfo_t *, void *);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};
static long raw3(long number, long a, long b, long c)
{
    register long rax __asm__("rax") = number;
    register long rdi __asm__("rdi") = a;
    register long rsi __asm__("rsi") = b;
    register long rdx __asm__("rdx") = c;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(rdi), "S"(rsi), "d"(rdx)
                     : "rcx", "r11", "memory");
    return rax;
}
static long raw4(long number, long a, long b, long c, long d)
{
    register long r10 __asm__("r10") = d;
    register long rax __asm__("rax") = number;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "memory");
    return rax;
}
__attribute__((naked)) static void c_restorer(void)
{
    __asm__ volatile("mov $15, %eax; syscall; ud2");
}
__attribute__((naked)) static void c_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig; (void)info; (void)ctx;
    __asm__ volatile(
        "stmxcsr c_entry(%rip); fnstcw c_entry+4(%rip); movdqu %xmm0, c_entry+6(%rip)\n"
        "cmpl $4, c_mode(%rip); jne 1f\n"
        "mov c_resume(%rip), %rax; mov %rax, 168(%rdx)\n"
        "movabs $0x1122334455667788, %rax; mov %rax, 72(%rdx)\n"
        "movq $0x2800, 296(%rdx)\n"
        "1: incl c_hits(%rip)\n"
        "pcmpeqb %xmm0, %xmm0; ldmxcsr c_handler_mxcsr(%rip); fld1\n"
        "stmxcsr c_modified(%rip); fnstcw c_modified+4(%rip)\n"
        "movdqu %xmm0, c_modified+6(%rip)\n"
        "cmpl $3, c_mode(%rip); jne 2f\n"
        "mov $39, %eax; syscall\n"
        "2: ret");
}
static struct state volatile_state(volatile struct state *source)
{
    struct state result;
    result.mxcsr = source->mxcsr;
    result.fcw = source->fcw;
    for (unsigned i = 0; i != 16; ++i) result.xmm[i] = source->xmm[i];
    return result;
}
static void run_case_c(void)
{
    base = 200;
    const struct kernel_sigaction action = {
        .handler = c_handler, .flags = SA_SIGINFO | SA_ONSTACK | 0x04000000,
        .restorer = c_restorer, .mask = 0
    };
    const unsigned long initial_mask = 0x800;
    unsigned long previous_mask = 0;
    stack_t alt = { .ss_sp = main_alt, .ss_size = sizeof(main_alt) };
    check_call(290, "C_sigaltstack", raw3(SYS_sigaltstack, (long)&alt, 0, 0), 0);
    check_call(291, "C_rt_sigaction", raw4(SYS_rt_sigaction, SIGUSR1,
                                          (long)&action, 0, 8), 0);
    check_call(292, "C_rt_sigprocmask", raw4(SYS_rt_sigprocmask, SIG_SETMASK,
                                            (long)&initial_mask, (long)&previous_mask, 8), 0);
    c_pid = (unsigned)raw3(SYS_getpid, 0, 0, 0);
    c_tid = (unsigned)raw3(SYS_gettid, 0, 0, 0);
    const struct timespec sleep_time = { .tv_nsec = 1000000 };
    for (c_mode = 1; c_mode <= 4; ++c_mode) {
        c_hits = 0;
        /* C4 rewrites the ucontext mask; restore the original before leaving. */
        if (c_mode == 4)
            check_call(294, "C_mask_before", raw4(SYS_rt_sigprocmask,
                SIG_SETMASK, (long)&initial_mask, 0, 8), 0);
        __asm__ volatile("fninit; ldmxcsr %0; movdqu %1, %%xmm0"
                         :: "m"(c_initial_mxcsr), "m"(c_pattern) : "memory");
        if (c_mode == 2)
            check_call(250, "C2_sleep", raw3(SYS_nanosleep, (long)&sleep_time, 0, 0), 0);
        struct state before = snapshot();
        c_resume = (uintptr_t)&&after_c_tgkill;
        long delivered = raw3(SYS_tgkill, c_pid, c_tid, SIGUSR1);
after_c_tgkill:
        struct state returned = snapshot();
        unsigned long restored_r12 = 0;
        __asm__ volatile("mov %%r12, %0" : "=r"(restored_r12));
        unsigned n = 200 + (c_mode - 1) * 4;
        const char *name = c_mode == 1 ? "C1_immediate" :
                           c_mode == 2 ? "C2_sleep" :
                           c_mode == 3 ? "C3_handler_getpid" : "C4_rewrite";
        record(n + 1, name, before, 0x1f80, 0x037f, c_pattern, "pre_signal");
        record(n + 2, name, volatile_state(&c_entry), 0x1f80, 0x037f, zeros, "handler_entry");
        record(n + 3, name, volatile_state(&c_modified), 0x3f80, 0x037f, ones,
               "handler_modified_no_write");
        record(n + 4, name, returned, 0x1f80, 0x037f, c_pattern, "after_sigreturn");
        if (c_mode != 4) check_call(n + 4, name, delivered, 0);
        else check_call(n + 4, "C4_restored_r12", (long)restored_r12,
                        0x1122334455667788);
        check_call(n + 4, "C_handler_count", c_hits, 1);
    }
    check_call(295, "C_restore_mask", raw4(SYS_rt_sigprocmask, SIG_SETMASK,
                                           (long)&previous_mask, 0, 8), 0);
}
#endif

int main(void)
{
    struct state start = process_entry;
    run_case(0, start);
    /* Both cases report the same actual process-entry snapshot; B is a separate
     * SA_ONSTACK experiment, not a claim that the process has restarted. */
    run_case(1, start);
#if MXP_CASE_C
    run_case_c();
#endif
    char line[100], *p = line;
    p = literal(p, "MXP: SUMMARY ok="); p = decimal(p, ok);
    p = literal(p, " bad="); p = decimal(p, bad); *p++ = '\n';
    emit(line, (unsigned)(p - line));
    return bad ? 1 : 0;
}
