#define _GNU_SOURCE
#include <asm/ldt.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

/*
 * LDT / compat-mode fixture (docs/KERNEL_LKL_SEGMENT_ABI.md 6.1; the guest-visible half of docs' "extend the reproducer to LDT selectors").  Static Linux program;
 * every selector is an LDT selector from the x86-64 modify_ldt syscall (nr 154) - the Linux ABI the hardware can express - so the program also passes on a stock
 * Linux kernel, which is the reference run.
 *
 *  api        modify_ldt semantics: write/read/clear/func 2, errors (entry >= limit, 16-bit, contents 3 present, bad size), descriptor bytes against an
 *             independent encoding
 *  compat     64 -> 32 transitions by lretq, ljmp *m16:32 and iretq (SS = an LDT data segment, RSP below 4 GiB); in compat mode ds/es/fs loads, a loop reading
 *             %fs:0 (a fake TEB32 whose base is the descriptor base); back to 64-bit with ljmp to the runtime %cs; the fs base restored with arch_prctl like Wine.
 *             Run while competing processes keep the CPUs busy (context switches inside compat code) and a 1 ms SIGALRM storm: the handler (64-bit) checks the
 *             sigcontext cs/fs it was handed, and the loop must keep its %fs:0 and its compat CS after every sigreturn
 *  sigret     sigreturn INTO compat mode: a handler rewrites the context (cs/ss LDT selectors, rip in compat code, rsp < 4 GiB) and returns
 *  ptrace     PTRACE_GETREGS of a task running compat code shows the real cs/ss/fs and fs_base; SETREGS with the same values round-trips; SETREGS with Linux's
 *             GDT constants (cs 0x23, fs 0x63) is refused (EIO) and the tracee is unharmed
 *  fs64       an LDT %fs in 64-bit mode: base from the descriptor, kept across syscalls, signals and sched_yield; arch_prctl(ARCH_SET_FS) returns to base-driven
 *  badframe   sigreturn with cs = 0x23 (Linux's __USER32_CS: a GDT slot that is not usable here) kills the task with SIGSEGV, it never resumes
 *  inherit    fork inherits the LDT (the child enters compat code with the parent's selectors), a CLONE_VM thread shares it both ways, execve drops it
 *  compatsys  int80 uses the i386 table; raw syscall/sysenter remain host-limited and never run an x86-64 call
 *
 * Usage: ldt_cs32 [all | api | compat SECONDS | sigret | ptrace | fs64 | badframe | inherit | compatsys | postexec CSEL]
 * Output: one JSON object per line, "fixture":"ldt_cs32"; "ok":false fails the run.
 */

#define BASE 0x20000000UL
#define DATA (BASE + 0x1000)
#define W(off) (*(volatile uint32_t *)(DATA + (off)))
/* data block: 0 dsel(w) 4 fssel(w) 12 ret64 off(l) 16 cs64 sel(w) 24 done 28 bad 32 marker 36 loops 40 instr_eax 44 instr_edx 64 saved_rsp(q) 72 continuation(q) 80 libc fs base(q) */
#define MARKER 0x57494e45u
#define COMPAT_LOOP 0x100
#define COMPAT_INSTR 0x400
#define RET64 0x800
#define STACK_TOP 0x2001f000u

static int g_ok = 1;
static unsigned g_cs, g_ds, g_fs, g_cs64;
static uint64_t g_fsb;

static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)!write(1, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}

static void result(const char *name, int ok, const char *extra)
{
    if (!ok)
        g_ok = 0;
    emit("{\"fixture\":\"ldt_cs32\",\"event\":\"scenario\",\"label\":\"%s\",\"ok\":%s%s%s}\n", name, ok ? "true" : "false", extra ? "," : "", extra ? extra : "");
}

/* arch/x86 returns an int-sized value zero-extended into rax, so an error is NOT in libc's -4095..-1 range: take the low 32 bits as an int (-errno). */
static int modify_ldt(int func, void *p, unsigned long n) { return (int)syscall(SYS_modify_ldt, func, p, n); }
static long set_fs_base(uint64_t v) { return syscall(SYS_arch_prctl, 0x1002 /* ARCH_SET_FS */, v); }
static long get_fs_base(uint64_t *v) { return syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, v); }

static struct user_desc ud(unsigned entry, unsigned base, unsigned limit, unsigned code, unsigned pages)
{
    struct user_desc u;

    memset(&u, 0, sizeof(u));
    u.entry_number = entry;
    u.base_addr = base;
    u.limit = limit;
    u.seg_32bit = 1;
    u.contents = code ? 2 : 0;
    u.read_exec_only = 0;
    u.limit_in_pages = pages;
    return u;
}

/* an independent encoding of the descriptor a user_desc must produce (SDM vol. 3 3.4.5) */
static uint64_t encode(const struct user_desc *u)
{
    uint64_t type = ((uint64_t)(u->read_exec_only ^ 1) << 1) | ((uint64_t)u->contents << 2) | 1;

    return (uint64_t)(u->limit & 0xffff) | ((uint64_t)(u->base_addr & 0xffffff) << 16) | (type << 40) | (1ull << 44) | (3ull << 45) |
           ((uint64_t)(u->seg_not_present ^ 1) << 47) | ((uint64_t)((u->limit >> 16) & 0xf) << 48) | ((uint64_t)u->useable << 52) |
           ((uint64_t)u->seg_32bit << 54) | ((uint64_t)u->limit_in_pages << 55) | ((uint64_t)(u->base_addr >> 24) << 56);
}

/* ---- the compat-mode code (copied to BASE: it must run below 4 GiB) ---- */
__asm__(
    ".text\n .code32\n .globl compat_start\n compat_start:\n"
    " movw $0x8f, %ax\n movw %ax, %ds\n movw %ax, %es\n"             /* ds is NULL in a 64-bit Linux process: load the flat LDT data segment (entry 17) first */
    " movw $0x97, %ax\n movw %ax, %fs\n"                              /* the fake TEB32 segment (entry 18) */
    " xorl %ecx, %ecx\n"
    "1: movl %fs:0, %eax\n cmpl 0x20001020, %eax\n jne 2f\n incl %ecx\n cmpl $0, 0x20001018\n je 1b\n jmp 3f\n"
    "2: movl $0xbad, 0x2000101c\n"
    "3: movl %ecx, 0x20001024\n"
    " ljmp *0x2000100c\n"
    " .globl compat_end\n compat_end:\n"
    " .globl compat_instr\n compat_instr:\n"
    " movw $0x8f, %ax\n movw %ax, %ds\n movw %ax, %es\n"
    " xorl %ebx, %ebx\n xorl %ecx, %ecx\n xorl %edx, %edx\n"        /* i386 conventions read ebx/ecx/edx: no stray pointers (39 is i386 mkdir) */
    " movl $39, %eax\n"                                           /* x86-64 getpid: a result equal to the pid means it ran as an x86-64 syscall */
    " .globl compat_instr_site\n compat_instr_site:\n"
    " .byte 0x90,0x90\n"                                          /* patched with the instruction under test */
    " movl %eax, 0x20001028\n movl %edx, 0x2000102c\n"
    " ljmp *0x2000100c\n"
    " .globl compat_instr_end\n compat_instr_end:\n"
    " .code64\n .globl ret64_start\n ret64_start:\n"
    " movq 0x20001040, %rsp\n"
    " xorl %eax, %eax\n movw %ax, %fs\n"                              /* back in 64-bit mode: the libc TLS base first (null selector, then arch_prctl), as Wine does */
    " movl $158, %eax\n movl $0x1002, %edi\n movq 0x20001050, %rsi\n syscall\n"
    " jmpq *0x20001048\n"
    " .globl ret64_end\n ret64_end:\n");
extern char compat_start[], compat_end[], compat_instr[], compat_instr_site[], compat_instr_end[], ret64_start[], ret64_end[];

static void *g_page;

static int map_compat(void)
{
    unsigned char *page;

    if (g_page)
        return 0;
    page = mmap((void *)BASE, 0x20000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (page != (void *)BASE)
        return -1;
    memcpy(page + COMPAT_LOOP, compat_start, (size_t)(compat_end - compat_start));
    memcpy(page + COMPAT_INSTR, compat_instr, (size_t)(compat_instr_end - compat_instr));
    memcpy(page + RET64, ret64_start, (size_t)(ret64_end - ret64_start));
    g_page = page;
    return 0;
}

static int setup_selectors(void)
{
    struct user_desc c = ud(16, 0, 0xfffff, 1, 1), d = ud(17, 0, 0xfffff, 0, 1), f = ud(18, (unsigned)(DATA + 32), 0xfff, 0, 0);
    uint16_t cs;

    if (map_compat())
        return -1;
    __asm__ volatile("movw %%cs,%0" : "=m"(cs));
    g_cs64 = cs;
    if (modify_ldt(0x11, &c, sizeof(c)) || modify_ldt(0x11, &d, sizeof(d)) || modify_ldt(0x11, &f, sizeof(f)))
        return -1;
    g_cs = 16 * 8 + 7; g_ds = 17 * 8 + 7; g_fs = 18 * 8 + 7;       /* 0x87, 0x8f, 0x97: the compat stubs below hard-code ds/fs */
    get_fs_base(&g_fsb);
    *(volatile uint16_t *)(DATA + 0) = (uint16_t)g_ds; *(volatile uint16_t *)(DATA + 4) = (uint16_t)g_fs;
    *(volatile uint64_t *)(DATA + 0x50) = g_fsb;
    W(12) = (uint32_t)(BASE + RET64); *(volatile uint16_t *)(DATA + 16) = (uint16_t)g_cs64;
    W(24) = 0; W(28) = 0; W(32) = MARKER; W(36) = 0; W(40) = 0; W(44) = 0;
    return 0;
}

/* enter compat mode at `entry` and come back through the ret64 stub; fs is restored the way Wine does it (null selector, then the base by syscall) */
static void enter_compat(const char *mode, uint32_t entry)
{
    uint32_t jmpmem[2] = { entry, g_cs };

    if (!strcmp(mode, "lretq")) {
        __asm__ volatile(
            "leaq 2f(%%rip), %%rax\n movq %%rax, 0x20001048\n movq %%rsp, 0x20001040\n"
            "movl $0x2001f000, %%esp\n pushq %[cs]\n pushq %[ent]\n lretq\n 2:\n"
            : : [cs] "r"((uint64_t)g_cs), [ent] "r"((uint64_t)entry) : "rax", "memory");
    } else if (!strcmp(mode, "iretq")) {
        __asm__ volatile(
            "leaq 2f(%%rip), %%rax\n movq %%rax, 0x20001048\n movq %%rsp, 0x20001040\n"
            "pushq %[ss]\n pushq $0x2001f000\n pushfq\n pushq %[cs]\n pushq %[ent]\n iretq\n 2:\n"
            : : [ss] "r"((uint64_t)g_ds), [cs] "r"((uint64_t)g_cs), [ent] "r"((uint64_t)entry) : "rax", "memory");
    } else {
        __asm__ volatile(
            "leaq 2f(%%rip), %%rax\n movq %%rax, 0x20001048\n movq %%rsp, 0x20001040\n"
            "movl $0x2001f000, %%esp\n ljmpl *(%[m])\n 2:\n"
            : : [m] "r"(jmpmem) : "rax", "memory");
    }
    __asm__ volatile("xorl %%eax, %%eax\n movw %%ax, %%fs\n" ::: "rax");
    set_fs_base(g_fsb);
}

/* ---- signals ---- */
static volatile unsigned long g_sigs, g_sigs_compat, g_sig_bad, g_sig_target;

static void on_alrm(int s, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], v = (uint64_t)uc->uc_mcontext.gregs[REG_CSGSFS];
    uint16_t fs;

    (void)s; (void)si;
    __asm__ volatile("movw %%fs,%0" : "=r"(fs));                       /* fs is not in the frame (Linux saves 0); the handler starts with the interrupted %fs */
    g_sigs++;
    if (rip >= BASE + COMPAT_LOOP && rip < BASE + COMPAT_INSTR) {
        g_sigs_compat++;
        if ((v & 0xffff) != g_cs || fs != g_fs)                         /* the frame shows the real compat cs; %fs is still the LDT selector */
            g_sig_bad++;
    }
    if (g_sig_target && g_sigs >= g_sig_target)
        W(24) = 1;
}

/* ---- scenarios ---- */
static void sc_api(void)
{
    struct user_desc c = ud(16, 0, 0xfffff, 1, 1), d = ud(17, 0x1000, 0xfff, 0, 0), e, bad;
    uint64_t tab[32], z[16];
    int r;
    int ok = 1, i;
    char extra[200];
    int firstbad = 0, dev_entry1024, dev_seg16;
#define CK(c) do { if (!(c)) { ok = 0; if (!firstbad) firstbad = __LINE__; } } while (0)

    memset(&e, 0, sizeof(e));
    r = modify_ldt(0x11, &c, sizeof(c)); CK(r == 0);
    r = modify_ldt(0x11, &d, sizeof(d)); CK(r == 0);
    memset(tab, 0xaa, sizeof(tab));
    r = modify_ldt(0, tab, sizeof(tab));
    CK(r == (int)sizeof(tab));                                      /* read returns the bytes asked for: the table is zero-filled past its end */
    CK(tab[16] == encode(&c) && tab[17] == encode(&d) && tab[16] == 0x00cffb000000ffffull);
    for (i = 0; i < 16; i++)
        CK(tab[i] == 0);
    for (i = 18; i < 32; i++)
        CK(tab[i] == 0);
    r = modify_ldt(2, z, sizeof(z));                                   /* the default LDT: 128 zero bytes on x86-64 */
    CK(r == 128 && !z[0] && !z[15]);
    /* errors */
    bad = ud(8192, 0, 0xfff, 0, 0); CK(modify_ldt(0x11, &bad, sizeof(bad)) == -EINVAL);      /* beyond LDT_ENTRIES (8192) */
    /* Documented deviations of the in-kernel core (KPI doc): 1024 entries (FreeBSD's max_ldt_segment) and no 16-bit segments.  Stock Linux accepts both; the core
     * refuses with EINVAL.  Either answer is valid here and is reported; anything else is a failure. */
    bad = ud(1024, 0, 0xfff, 0, 0); dev_entry1024 = modify_ldt(0x11, &bad, sizeof(bad)); CK(dev_entry1024 == 0 || dev_entry1024 == -EINVAL);
    if (dev_entry1024 == 0) { bad.base_addr = 0; bad.limit = 0; bad.seg_32bit = 0; bad.read_exec_only = 1; bad.seg_not_present = 1; modify_ldt(0x11, &bad, sizeof(bad)); }
    bad = ud(30, 0, 0xfff, 0, 0); bad.seg_32bit = 0; dev_seg16 = modify_ldt(0x11, &bad, sizeof(bad)); CK(dev_seg16 == 0 || dev_seg16 == -EINVAL);
    bad = ud(30, 0, 0xfff, 0, 0); bad.contents = 3; CK(modify_ldt(0x11, &bad, sizeof(bad)) == -EINVAL);   /* contents 3, present */
    bad.seg_not_present = 1; CK(modify_ldt(0x11, &bad, sizeof(bad)) == 0);                                    /* the not-present marker is allowed */
    CK(modify_ldt(0x11, &c, sizeof(c) - 4) == -EINVAL);                                          /* wrong size */
    CK(modify_ldt(0x11, (void *)8, sizeof(c)) == -EFAULT);
    CK(modify_ldt(7, &c, sizeof(c)) == -ENOSYS);                                                 /* unknown function */
    /* clear */
    e.entry_number = 17; e.read_exec_only = 1; e.seg_not_present = 1;                                              /* LDT_empty */
    CK(modify_ldt(0x11, &e, sizeof(e)) == 0);
    memset(tab, 0xaa, sizeof(tab));
    CK(modify_ldt(0, tab, sizeof(tab)) == (int)sizeof(tab) && tab[17] == 0 && tab[16] == encode(&c));
    /* a read of a huge size is clamped to the table limit and zero-filled */
    {
        static uint64_t big[1100];

        memset(big, 0xaa, sizeof(big));
        r = modify_ldt(0, big, sizeof(big));                           /* the whole buffer is answered (zero-filled past the table) */
        CK(r == (int)sizeof(big) && big[16] == encode(&c) && big[1023] == 0 && big[1099] == 0);
    }
    snprintf(extra, sizeof(extra), "\"code\":\"%#llx\",\"entry1024_rc\":%d,\"seg16_rc\":%d,\"first_failing_line\":%d", (unsigned long long)tab[16], dev_entry1024, dev_seg16, firstbad);
    result("api", ok, extra);
    e.entry_number = 16;
#undef CK
    modify_ldt(0x11, &e, sizeof(e));                                   /* leave the table empty for the next scenario */
    e.entry_number = 30; modify_ldt(0x11, &e, sizeof(e));
}

static int busy_children(int n, pid_t *kids)
{
    int i;

    for (i = 0; i < n; i++) {
        kids[i] = fork();
        if (kids[i] == 0)
            for (;;)
                __asm__ volatile("");
    }
    return n;
}

static void kill_children(int n, pid_t *kids)
{
    int i;

    for (i = 0; i < n; i++) {
        kill(kids[i], SIGKILL);
        waitpid(kids[i], NULL, 0);
    }
}

static void sc_compat(unsigned seconds)
{
    static const char *const modes[3] = { "lretq", "ljmp", "iretq" };
    struct sigaction sa;
    pid_t kids[4];
    int m, nk;

    if (setup_selectors()) {
        result("compat-setup", 0, "\"detail\":\"modify_ldt/mmap failed\"");
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_alrm;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);
    nk = busy_children(3, kids);                                       /* competing runnable processes: the compat thread is preempted again and again */
    for (m = 0; m < 3; m++) {
        struct itimerval it = { { 0, 1000 }, { 0, 1000 } }, off = { { 0, 0 }, { 0, 0 } };
        struct timespec a, b;
        char extra[240];
        int ok;

        W(24) = 0; W(28) = 0; W(36) = 0; g_sigs = g_sigs_compat = g_sig_bad = 0; g_sig_target = 0;
        setitimer(ITIMER_REAL, &it, NULL);
        clock_gettime(CLOCK_MONOTONIC, &a);
        /* the loop ends when the done flag is set: from the SIGALRM handler after `seconds` of signals (3 ms per signal is the floor under load) */
        g_sig_target = (unsigned long)seconds * 250;
        enter_compat(modes[m], (uint32_t)(BASE + COMPAT_LOOP));
        clock_gettime(CLOCK_MONOTONIC, &b);
        setitimer(ITIMER_REAL, &off, NULL);
        ok = W(28) == 0 && W(36) > 0 && g_sigs >= g_sig_target && g_sig_bad == 0 && g_sigs_compat > 0;
        snprintf(extra, sizeof(extra), "\"mode\":\"%s\",\"loops\":%u,\"bad\":%#x,\"signals\":%lu,\"signals_in_compat\":%lu,\"frame_mismatches\":%lu,\"ms\":%ld",
                 modes[m], W(36), W(28), g_sigs, g_sigs_compat, g_sig_bad, (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
        result("compat", ok, extra);
    }
    kill_children(nk, kids);
}

/* sigreturn into compat mode */
static void on_sigret(int s, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;

    (void)s; (void)si;
    *(volatile uint64_t *)(DATA + 0x40) = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    *(volatile uint64_t *)(DATA + 0x48) = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    uc->uc_mcontext.gregs[REG_RSP] = STACK_TOP;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(BASE + COMPAT_LOOP);
    uc->uc_mcontext.gregs[REG_CSGSFS] = (greg_t)((uint64_t)g_cs | ((uint64_t)g_ds << 48));    /* cs = LDT code, fs = gs = 0, ss = LDT data */
}

static void sc_sigret(void)
{
    struct sigaction sa;
    int ok;
    char extra[100];

    if (setup_selectors()) { result("sigret", 0, "\"detail\":\"setup\"");  return; }
    W(24) = 1;                                                         /* one pass of the compat loop is enough */
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigret;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    raise(SIGUSR1);                                                    /* returns through compat mode: the ret64 stub restores rsp/rip of the interrupted code */
    __asm__ volatile("xorl %%eax, %%eax\n movw %%ax, %%fs\n" ::: "rax");
    set_fs_base(g_fsb);
    ok = W(36) >= 1 && W(28) == 0;
    snprintf(extra, sizeof(extra), "\"loops\":%u,\"bad\":%#x", W(36), W(28));
    result("sigret", ok, extra);
}

static void sc_ptrace(void)
{
    pid_t c;
    int st = 0, ok = 1;
    struct user_regs_struct r, r2;
    int rc_cs, rc_fs, rc_ss;
    char extra[330];

    if (setup_selectors()) { result("ptrace", 0, "\"detail\":\"setup\"");  return; }
    c = fork();
    if (c == 0) {
        W(24) = 0;
        enter_compat("lretq", (uint32_t)(BASE + COMPAT_LOOP));       /* spins in compat code until the tracer kills it */
        _exit(0);
    }
    usleep(200000);
    if (ptrace(PTRACE_ATTACH, c, 0, 0) || waitpid(c, &st, 0) != c || !WIFSTOPPED(st)) {
        kill(c, SIGKILL);
        result("ptrace", 0, "\"detail\":\"attach\"");
        return;
    }
    ok &= ptrace(PTRACE_GETREGS, c, 0, &r) == 0;
    ok &= (r.cs & 0xffff) == g_cs && (r.fs & 0xffff) == g_fs && r.ss != 0;           /* the real compat cs and the LDT fs */
    ok &= r.fs_base == DATA + 32;                                                     /* fs_base follows the descriptor */
    r2 = r;
    ok &= ptrace(PTRACE_SETREGS, c, 0, &r2) == 0;                                     /* unchanged values round-trip */
    ok &= ptrace(PTRACE_GETREGS, c, 0, &r2) == 0 && r2.cs == r.cs && r2.fs == r.fs && r2.ss == r.ss && r2.fs_base == r.fs_base;
    /* Linux's GDT constants.  The core refuses them (EIO) and the tracee is unharmed; stock Linux accepts 0x23 (a real GDT slot there) and the reference run
     * restores the original registers.  Either is reported; the original values must be back in place afterwards. */
    r2 = r; r2.cs = 0x23; rc_cs = ptrace(PTRACE_SETREGS, c, 0, &r2) == -1 ? -errno : 0;
    ok &= rc_cs == 0 || rc_cs == -EIO;
    r2 = r; r2.fs = 0x63; rc_fs = ptrace(PTRACE_SETREGS, c, 0, &r2) == -1 ? -errno : 0;
    ok &= rc_fs == 0 || rc_fs == -EIO;
    r2 = r; r2.ss = 0x2b; rc_ss = ptrace(PTRACE_SETREGS, c, 0, &r2) == -1 ? -errno : 0;
    ok &= rc_ss == 0 || rc_ss == -EIO;
    ok &= ptrace(PTRACE_SETREGS, c, 0, &r) == 0;
    ok &= ptrace(PTRACE_GETREGS, c, 0, &r2) == 0 && r2.cs == r.cs && r2.fs == r.fs && r2.ss == r.ss;
    W(24) = 0;
    ptrace(PTRACE_DETACH, c, 0, 0);
    usleep(100000);
    ok &= waitpid(c, &st, WNOHANG) == 0;                                               /* still looping in compat code after the detach */
    kill(c, SIGKILL);
    waitpid(c, &st, 0);
    snprintf(extra, sizeof(extra), "\"cs\":\"%#llx\",\"fs\":\"%#llx\",\"ss\":\"%#llx\",\"fs_base\":\"%#llx\",\"set_cs23_rc\":%d,\"set_fs63_rc\":%d,\"set_ss2b_rc\":%d",
             (unsigned long long)r.cs, (unsigned long long)r.fs, (unsigned long long)r.ss, (unsigned long long)r.fs_base, rc_cs, rc_fs, rc_ss);
    result("ptrace", ok, extra);
}

static volatile int g_usr2;
static void on_usr2(int s) { (void)s; g_usr2++; }

static long rawsc(long n, long a, long b)
{
    long r;

    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}

static uint32_t read_fs0(void)
{
    uint32_t v;

    __asm__ volatile("movl %%fs:0, %0" : "=r"(v));
    return v;
}

static void sc_fs64(void)
{
    struct sigaction sa;
    unsigned sel;
    int ok = 1, i;
    uint64_t base = 0;

    if (setup_selectors()) { result("fs64", 0, "\"detail\":\"setup\"");  return; }
    sel = g_fs;                                                        /* only valid after the selectors exist */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr2;
    sigaction(SIGUSR2, &sa, NULL);
    __asm__ volatile("movw %0,%%fs" : : "r"((uint16_t)sel));
    ok &= read_fs0() == MARKER;
    for (i = 0; i < 20; i++) {
        rawsc(SYS_getpid, 0, 0);                                       /* a syscall entry and exit with the LDT fs loaded (no libc: its TLS is not at this %fs) */
        rawsc(SYS_sched_yield, 0, 0);
        ok &= read_fs0() == MARKER;
    }
    rawsc(SYS_kill, rawsc(SYS_getpid, 0, 0), SIGUSR2);                 /* a signal taken and returned from with it */
    ok &= g_usr2 == 1 && read_fs0() == MARKER;
    __asm__ volatile("movw %0,%%fs" : : "r"((uint16_t)0));
    set_fs_base(DATA + 32);                                            /* base-driven mode: same value through the base, selector no longer used */
    ok &= read_fs0() == MARKER;
    get_fs_base(&base);
    ok &= base == DATA + 32;
    set_fs_base(g_fsb);
    result("fs64", ok, NULL);
}

static void on_badframe(int s, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;

    (void)s; (void)si;
    uc->uc_mcontext.gregs[REG_CSGSFS] = (greg_t)((uint64_t)0x23 | ((uint64_t)0x2b << 48));     /* Linux __USER32_CS / __USER_DS: not usable here */
}

static void sc_badframe(void)
{
    pid_t c = fork();
    int st = 0;

    if (c == 0) {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_badframe;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR1, &sa, NULL);
        raise(SIGUSR1);
        _exit(42);                                                     /* must not be reached */
    }
    waitpid(c, &st, 0);
    result("badframe", WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, NULL);
}

static volatile int g_thr;
static void *thr_fn(void *a)
{
    struct user_desc e = ud(40, (unsigned)(DATA + 32), 0xfff, 0, 0);
    uint32_t v;

    (void)a;
    __asm__ volatile("movw %1,%%gs\n movl %%gs:0, %0\n xorl %%eax, %%eax\n movw %%ax, %%gs" : "=r"(v) : "r"((uint16_t)g_fs) : "rax");   /* the thread sees main's entry */
    g_thr = v == MARKER ? 1 : -1;
    if (modify_ldt(0x11, &e, sizeof(e)))                               /* ... and main sees the thread's */
        g_thr = -2;
    return NULL;
}

static void sc_inherit(const char *self)
{
    pid_t c;
    int st = 0, ok = 1;
    pthread_t th;
    uint32_t v;

    if (setup_selectors()) { result("inherit", 0, "\"detail\":\"setup\"");  return; }
    c = fork();                                                        /* the child enters compat code with the parent's selectors */
    if (c == 0) {
        W(24) = 1; W(36) = 0;
        enter_compat("ljmp", (uint32_t)(BASE + COMPAT_LOOP));
        _exit(W(36) >= 1 && W(28) == 0 ? 0 : 1);
    }
    waitpid(c, &st, 0);
    ok &= WIFEXITED(st) && WEXITSTATUS(st) == 0;
    result("inherit-fork", ok, NULL);
    ok = 1;
    pthread_create(&th, NULL, thr_fn, NULL);
    pthread_join(th, NULL);
    ok &= g_thr == 1;
    __asm__ volatile("movw %1,%%gs\n movl %%gs:0, %0\n xorl %%eax, %%eax\n movw %%ax, %%gs" : "=r"(v) : "r"((uint16_t)(40 * 8 + 7)) : "rax");
    ok &= v == MARKER;
    result("inherit-thread", ok, NULL);
    c = fork();                                                        /* exec drops the LDT: the new image reads an empty table and a load faults */
    if (c == 0) {
        char sel[16];
        char *av[] = { (char *)self, (char *)"postexec", sel, NULL };

        snprintf(sel, sizeof(sel), "%u", g_fs);
        execv(self, av);
        _exit(99);
    }
    waitpid(c, &st, 0);
    result("inherit-exec", WIFEXITED(st) && WEXITSTATUS(st) == 0, NULL);
}

static int postexec(unsigned sel)
{
    static uint64_t tab[16];
    pid_t c;
    int st = 0;

    if (modify_ldt(0, tab, sizeof(tab)) != 0)                          /* an empty LDT reads 0 bytes */
        return 3;
    c = fork();
    if (c == 0) {
        __asm__ volatile("movw %0,%%fs" : : "r"((uint16_t)sel));      /* the selector no longer exists: #GP */
        _exit(0);
    }
    waitpid(c, &st, 0);
    return WIFSIGNALED(st) && (WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS) ? 0 : 4;
}

static void sc_compatsys(void)
{
    static const char *const names[3] = { "int80", "syscall", "sysenter" };
    int m;

    if (setup_selectors()) { result("compatsys", 0, "\"detail\":\"setup\"");  return; }
    for (m = 0; m < 3; m++) {
        int pipefd[2], st = 0, ok = 1;
        pid_t c;
        char extra[160];
        uint32_t eax = 0;
        unsigned char *site = (unsigned char *)g_page + COMPAT_INSTR + (compat_instr_site - compat_instr);

        if (pipe(pipefd)) { result("compatsys", 0, "\"detail\":\"pipe\"");  return; }
        c = fork();
        if (c == 0) {
            long pid = syscall(SYS_getpid);

            if (m == 0) { site[0] = 0xcd; site[1] = 0x80; }
            else if (m == 1) { site[0] = 0x0f; site[1] = 0x05; }
            else { site[0] = 0x0f; site[1] = 0x34; }
            W(40) = 0;
            enter_compat("lretq", (uint32_t)(BASE + COMPAT_INSTR));
            eax = W(40);
            (void)!write(pipefd[1], &eax, 4);
            _exit(eax == (uint32_t)pid ? 77 : 0);                      /* eax == the pid: it ran as an x86-64 getpid */
        }
        close(pipefd[1]);
        waitpid(c, &st, 0);
        if (read(pipefd[0], &eax, 4) != 4)
            eax = 0;
        close(pipefd[0]);
        /* acceptable: returned without having run as an x86-64 syscall, or a fault (killed by SIGILL/SEGV/BUS/SYS).  Never 77. */
        ok = (WIFEXITED(st) && WEXITSTATUS(st) == 0) || (WIFSIGNALED(st) && (WTERMSIG(st) == SIGILL || WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS || WTERMSIG(st) == SIGSYS));
        snprintf(extra, sizeof(extra), "\"instruction\":\"%s\",\"eax\":\"%#x\",\"exited\":%d,\"signal\":%d", names[m], eax, WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                 WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        result("compatsys", ok, extra);
    }
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "all";
    char self[256];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);

    if (n > 0)
        self[n] = 0;
    else
        snprintf(self, sizeof(self), "%s", argv[0]);                   /* no /proc: the caller gave an absolute path */
    if (!strcmp(what, "postexec") && argc > 2)
        return postexec((unsigned)strtoul(argv[2], NULL, 10));
    emit("{\"fixture\":\"ldt_cs32\",\"event\":\"ready\",\"pid\":%d}\n", getpid());
    if (!strcmp(what, "all") || !strcmp(what, "api")) sc_api();
    if (!strcmp(what, "all") || !strcmp(what, "compat")) sc_compat(argc > 2 ? (unsigned)atoi(argv[2]) : 2);
    if (!strcmp(what, "all") || !strcmp(what, "sigret")) sc_sigret();
    if (!strcmp(what, "all") || !strcmp(what, "ptrace")) sc_ptrace();
    if (!strcmp(what, "all") || !strcmp(what, "fs64")) sc_fs64();
    if (!strcmp(what, "all") || !strcmp(what, "badframe")) sc_badframe();
    if (!strcmp(what, "all") || !strcmp(what, "inherit")) sc_inherit(self);
    if (!strcmp(what, "all") || !strcmp(what, "compatsys")) sc_compatsys();
    emit("{\"fixture\":\"ldt_cs32\",\"event\":\"done\",\"ok\":%s}\n", g_ok ? "true" : "false");
    return g_ok ? 0 : 1;
}
