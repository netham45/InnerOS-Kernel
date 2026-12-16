/*
 * p3_faults.c - PID 1 fault/signal exerciser for the E27/trap tests of the PS5 LKL core (P3).  Same style as p3_init.c:
 * freestanding static x86-64 Linux ELF, no libc, raw `syscall`.  Build (tools/ps5-p3-rootfs.py does it, --init faults):
 *   gcc -O1 -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -mgeneral-regs-only \
 *       -fno-asynchronous-unwind-tables -fcf-protection=none -Wl,--build-id=none -Wl,-z,noexecstack \
 *       -Wl,-z,noseparate-code -s -o p3_faults p3_faults.c
 *
 * rt_sigaction(SA_SIGINFO|SA_RESTORER, restorer = raw rt_sigreturn) is installed for SIGSEGV, SIGFPE, SIGILL, SIGTRAP,
 * SIGBUS and SIGUSR1.  The trigger instructions are inline asm with an exit label; the handler logs
 *     P3F: <NAME> signo=<n> code=<c> addr=0x<hex> trapno=<n> err=0x<hex> cr2=0x<hex>
 * (signo/code/addr = siginfo si_signo/si_code/si_addr; trapno/err/cr2 = ucontext gregs[REG_TRAPNO=20], [REG_ERR=19],
 * [REG_CR2=22], i.e. what the kernel/core reconstructed for the signal frame) and resumes at that label by writing RIP of
 * the ucontext.  The handler also clears TF in the saved RFLAGS (single-step case) and restores RSP when the trigger set it.
 * Each install reports `P3F: sigaction <NAME> ok|FAIL(errno)`.  Triggers, one at a time, each followed by `P3F: <trigger> ok|FAIL(<code>)`:
 *   segv_unmapped   read of a page that was mapped and munmap'd          expect SIGSEGV, SEGV_MAPERR (1)
 *   segv_accerr     store to a PROT_READ page                            expect SIGSEGV, SEGV_ACCERR (2)
 *   fpe_idiv0       idiv by zero                                         expect SIGFPE, FPE_INTDIV (1)
 *   ill_ud2         ud2                                                  expect SIGILL
 *   trap_int3       int3                                                 expect SIGTRAP
 *   gp_noncanon     store to non-canonical 0xdead000000000000 (#GP)      expect SIGSEGV (Linux: code SI_KERNEL 0x80, addr 0) or SIGBUS
 *   usr1_self       kill(getpid(), SIGUSR1)                              expect SIGUSR1, code SI_USER (0)
 *   ss_noncanon     mov $0xdead000000000000,%rsp; push %rax (#SS)        expect SIGBUS (Linux: code SI_KERNEL 0x80) or SIGSEGV; run on a
 *                   sigaltstack (a frame cannot be built on the bad RSP); the handler restores RSP.  Skipped (FAIL(1006)) if sigaltstack failed
 *   single_step     pushfq; orq $0x100,(%rsp); popfq; nop (TF)           expect one SIGTRAP, TRAP_TRACE (2)
 *   int80           int $0x80 with eax=20 (i386 getpid)                  expect SIGSEGV; if Linux serves it as an i386 syscall instead (IA32 emulation) no
 *                   signal arrives and the line is `P3F: int80 served eax=0x<result>` (neither ok nor FAIL: it documents what the kernel does)
 *   x87_div0        fldcw (ZE unmasked); fld1; fldz; fdivp; fwait        expect SIGFPE, FPE_FLTDIV (3); then fnclex+fninit
 *   sse_div0        ldmxcsr (ZM unmasked); divss 1.0/0.0 (#XM)           expect SIGFPE, FPE_FLTDIV (3); then ldmxcsr default
 *   sigbus_eof      mmap a 1-byte file (8 KiB, MAP_SHARED), read page 1  expect SIGBUS, BUS_ADRERR (2); `SKIP(errno)` when $P3_TMPDIR (default /tmp)
 *                   is not writable or the mmap fails (reported `P3F: sigbus_eof SKIP(<errno>)`, not a FAIL) * FAIL(code): positive errno, 1001 = wrong signo or handler not run, 1002 = wrong si_code.  A failing trigger never
 * stops the run.  Then `P3F: DONE` and reboot(POWER_OFF); if it returns, `P3F: reboot FAIL(errno)` and PID 1 sleeps
 * for ever (P3_HOST=1: exit 0, for the host test).  Logging: /dev/kmsg and fd 2 (/dev/console is installed as fd 0/1/2
 * first when fd 2 is not open).
 *
 * Handlers advance RIP only through the label, never by instruction length.  ucontext layout (x86-64): uc_mcontext at
 * +40, gregs[REG_RIP = 16] at +40+16*8; siginfo: si_signo +0, si_code +8, si_addr +16.
 */

typedef unsigned long u64;
typedef long s64;

#define NR_write 1
#define NR_close 3
#define NR_mmap 9
#define NR_mprotect 10
#define NR_munmap 11
#define NR_rt_sigaction 13
#define NR_sigaltstack 131
#define NR_unlinkat 263
#define NR_read 0
#define NR_nanosleep 35
#define NR_pause 34
#define NR_getpid 39
#define NR_kill 62
#define NR_fcntl 72
#define NR_reboot 169
#define NR_mknodat 259
#define NR_dup3 292
#define NR_exit_group 231
#define NR_openat 257

static inline s64 sc(s64 n, s64 a, s64 b, s64 c, s64 d)
{
	register s64 r10 __asm__("r10") = d;
	s64 ret;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
	return ret;
}
#define SC1(n, a) sc(n, (s64)(a), 0, 0, 0)
#define SC2(n, a, b) sc(n, (s64)(a), (s64)(b), 0, 0)
#define SC3(n, a, b, c) sc(n, (s64)(a), (s64)(b), (s64)(c), 0)
#define SC4(n, a, b, c, d) sc(n, (s64)(a), (s64)(b), (s64)(c), (s64)(d))

#define AT_FDCWD (-100)
#define O_WRONLY 1
#define O_CREAT 0100
#define O_TRUNC 01000
#define MAP_SHARED 1
#define SA_ONSTACK 0x08000000
#define O_RDWR 2
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define F_GETFD 1
#define ENOENT 2
#define SIGILL 4
#define SIGTRAP 5
#define SIGBUS 7
#define SIGFPE 8
#define SIGUSR1 10
#define SIGSEGV 11
#define SA_SIGINFO 4
#define SA_RESTORER 0x04000000

static int kfd = -1;

static int open_path(const char *p, int flags, int mode)
{
	return (int)SC4(NR_openat, AT_FDCWD, p, flags, mode);
}

static void open_log(void)
{
	long r;

	if (SC2(NR_fcntl, 2, F_GETFD) < 0) {
		int c = open_path("/dev/console", O_RDWR, 0);

		if (c < 0 && c == -ENOENT) {
			SC4(NR_mknodat, AT_FDCWD, "/dev/console", 020600, (5 << 8) | 1);
			c = open_path("/dev/console", O_RDWR, 0);
		}
		if (c >= 0) {
			if (c != 0)
				SC3(NR_dup3, c, 0, 0);
			if (c != 1)
				SC3(NR_dup3, c, 1, 0);
			if (c != 2)
				SC3(NR_dup3, c, 2, 0);
			if (c > 2)
				SC1(NR_close, c);
		}
	}
	r = open_path("/dev/kmsg", O_WRONLY, 0);
	if (r < 0 && r == -ENOENT) {
		SC4(NR_mknodat, AT_FDCWD, "/dev/kmsg", 020600, (1 << 8) | 11);
		r = open_path("/dev/kmsg", O_WRONLY, 0);
	}
	kfd = r < 0 ? -1 : (int)r;
}

/* line builder: buf[3..] holds the text, buf[0..2] the kmsg priority prefix */
struct line {
	char b[128];
	u64 n;
};

static void l_init(struct line *l)
{
	l->b[0] = '<'; l->b[1] = '6'; l->b[2] = '>';
	l->n = 3;
}

static void l_str(struct line *l, const char *s)
{
	while (*s && l->n < sizeof(l->b) - 2)
		l->b[l->n++] = *s++;
}

static void l_num(struct line *l, long v, int base)
{
	char d[24];
	int nd = 0;
	u64 u = (u64)v;

	if (base == 10 && v < 0) {
		l_str(l, "-");
		u = (u64)-v;
	}
	do {
		d[nd++] = "0123456789abcdef"[u % (u64)base];
		u /= (u64)base;
	} while (u);
	while (nd && l->n < sizeof(l->b) - 2)
		l->b[l->n++] = d[--nd];
}

static void l_emit(struct line *l)
{
	l->b[l->n++] = '\n';
	if (kfd >= 0)
		SC3(NR_write, kfd, l->b, l->n);
	SC3(NR_write, 2, l->b + 3, l->n - 3);
}

static void emit(const char *text)
{
	struct line l;

	l_init(&l);
	l_str(&l, text);
	l_emit(&l);
}

#define CODE_SERVED 4000        /* int80: no signal, the kernel served it */
#define CODE_SKIP 5000          /* CODE_SKIP + errno: case not run */
static volatile long aux;       /* extra value of a report line (CODE_SERVED: eax) */

static void report(const char *name, long code)
{
	struct line l;

	l_init(&l);
	l_str(&l, "P3F: ");
	l_str(&l, name);
	if (code == 0) {
		l_str(&l, " ok");
	} else if (code == CODE_SERVED) {
		l_str(&l, " served eax=0x");
		l_num(&l, (long)(unsigned)aux, 16);
	} else if (code >= CODE_SKIP) {
		l_str(&l, " SKIP(");
		l_num(&l, code - CODE_SKIP, 10);
		l_str(&l, ")");
	} else {
		l_str(&l, " FAIL(");
		l_num(&l, code, 10);
		l_str(&l, ")");
	}
	l_emit(&l);
}

static const char *sig_name(long s);

static void report_sa(int sig, long code)
{
	struct line l;

	l_init(&l);
	l_str(&l, "P3F: sigaction ");
	l_str(&l, sig_name(sig));
	if (code == 0) {
		l_str(&l, " ok");
	} else {
		l_str(&l, " FAIL(");
		l_num(&l, code, 10);
		l_str(&l, ")");
	}
	l_emit(&l);
}

/* --- signal plumbing ------------------------------------------------- */
struct ksigaction {
	u64 handler;
	u64 flags;
	u64 restorer;
	u64 mask;
};

__asm__(".text\n.globl p3f_restorer\np3f_restorer:\n	mov $15, %eax\n	syscall\n");
extern void p3f_restorer(void);

static volatile u64 last_rip;         /* RIP of the previous signal (loop guard) */
static volatile u64 same_rip;         /* how often in a row that RIP faulted again */
static volatile u64 resume_rsp;       /* RSP to restore (ss_noncanon); 0 = leave */
static volatile u64 resume_rip;       /* label after the trigger instruction; 0 = do not touch RIP */
static volatile long hit_signo, hit_code, hits;

static const char *sig_name(long s)
{
	switch (s) {
	case SIGSEGV: return "SIGSEGV";
	case SIGFPE: return "SIGFPE";
	case SIGILL: return "SIGILL";
	case SIGTRAP: return "SIGTRAP";
	case SIGBUS: return "SIGBUS";
	case SIGUSR1: return "SIGUSR1";
	}
	return "SIG?";
}

/* The kernel's SIGBUS cause counters (/proc/lkl_projection: sigbus_erange/eopnotsupp/enomem/eio/vm_fault, last addr/cause, fault classes): one
 * `P3F: projection <line>` per line, so a SIGBUS loop on the console names its cause.  Missing file (a kernel without CONFIG_LKL_EXT_USER_STATS, /proc not mounted) = one `P3F: projection unavailable(errno)` line. */
static void dump_projection(void)
{
	char buf[1024];
	struct line l;
	s64 n;
	int fd = open_path("/proc/lkl_projection", 0 /* O_RDONLY */, 0);
	unsigned i, start = 0;

	if (fd < 0) {
		l_init(&l);
		l_str(&l, "P3F: projection unavailable(");
		l_num(&l, -fd, 10);
		l_str(&l, ")");
		l_emit(&l);
		return;
	}
	n = SC3(NR_read, fd, buf, sizeof(buf) - 1);
	SC1(NR_close, fd);
	if (n <= 0)
		return;
	for (i = 0; i < (unsigned)n; i++) {
		if (buf[i] != '\n' && i + 1 < (unsigned)n)
			continue;
		l_init(&l);
		l_str(&l, "P3F: projection ");
		while (start < i + 1 && l.n < 120) {
			if (buf[start] != '\n')
				l.b[l.n++] = buf[start];
			start++;
		}
		start = i + 1;
		l_emit(&l);
	}
}

static void handler(int sig, void *info, void *uc)
{
	int code = *(int *)((char *)info + 8);
	u64 addr = *(u64 *)((char *)info + 16);
	int signo = *(int *)info;
	u64 *g = (u64 *)((char *)uc + 40);                      /* gregs[] */
	struct line l;

	l_init(&l);
	l_str(&l, "P3F: ");
	l_str(&l, sig_name(sig));
	l_str(&l, " signo=");
	l_num(&l, signo, 10);
	l_str(&l, " code=");
	l_num(&l, code, 10);
	l_str(&l, " addr=0x");
	l_num(&l, (long)addr, 16);
	l_str(&l, " trapno=");
	l_num(&l, (long)g[20], 10);
	l_str(&l, " err=0x");
	l_num(&l, (long)g[19], 16);
	l_str(&l, " cr2=0x");
	l_num(&l, (long)g[22], 16);
	l_str(&l, " rip=0x");
	l_num(&l, (long)g[16], 16);
	l_str(&l, " resume=0x");
	l_num(&l, (long)resume_rip, 16);
	l_emit(&l);
	/* A fault that comes back at the same RIP again and again (the handler's resume did not take effect, console 2026-11-20: sigbus_eof looped for 12 s and flooded the log ring) is reported
	 * once and ends the run: power off, never spin. */
	if (g[16] == last_rip) {
		if (++same_rip > 4) {
			emit("P3F: LOOP the same fault keeps coming back at the same RIP: resume did not take effect");
			dump_projection();
			SC4(NR_reboot, 0xfee1dead, 672274793, 0x4321fedc, 0);
			for (;;)
				SC1(NR_pause, 0);
		}
	} else {
		last_rip = g[16];
		same_rip = 0;
	}
	hit_signo = signo;
	hit_code = code;
	hits++;
	g[17] &= ~0x100ul;                                      /* REG_EFL: drop TF, the frame would re-arm single-stepping */
	if (resume_rsp) {
		g[15] = resume_rsp;                                 /* REG_RSP */
		resume_rsp = 0;
	}
	if (resume_rip) {
		g[16] = resume_rip;                                 /* REG_RIP */
		resume_rip = 0;
	}
}

static long install(int sig, u64 extra_flags)
{
	struct ksigaction a;
	s64 r;

	a.handler = (u64)handler;
	a.flags = SA_SIGINFO | SA_RESTORER | extra_flags;
	a.restorer = (u64)p3f_restorer;
	a.mask = 0;
	r = SC4(NR_rt_sigaction, sig, &a, 0, 8);
	return r < 0 ? -r : 0;
}

/* One trigger result: the handler ran once with signo (or alt) and, when want_code >= 0, that si_code. */
static long check(long signo, long alt, long want_code, long before)
{
	if (hits != before + 1 || (hit_signo != signo && hit_signo != alt))
		return 1001;
	if (want_code >= 0 && hit_code != want_code)
		return 1002;
	return 0;
}

/* --- triggers --------------------------------------------------------- */
static s64 mmap_anon(int prot)
{
	register s64 r10 __asm__("r10") = MAP_PRIVATE | MAP_ANONYMOUS;
	register s64 r8 __asm__("r8") = -1;
	register s64 r9 __asm__("r9") = 0;
	s64 ret;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(NR_mmap), "D"(0), "S"(4096), "d"(prot), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return ret;
}

static s64 mmap_file(s64 fd, u64 len)
{
	register s64 r10 __asm__("r10") = MAP_SHARED;
	register s64 r8 __asm__("r8") = fd;
	register s64 r9 __asm__("r9") = 0;
	s64 ret;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(NR_mmap), "D"(0), "S"(len), "d"(PROT_READ), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return ret;
}

static long t_segv_unmapped(void)
{
	long before = hits;
	s64 p = mmap_anon(PROT_READ | PROT_WRITE);
	u64 v;

	if (p < 0 && p > -4096)
		return -p;
	*(volatile u64 *)p = 1;
	if (SC2(NR_munmap, p, 4096) < 0)
		return 14;
	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	mov (%[a]), %[v]\n1:"
			 : [r] "=m"(resume_rip), [v] "=&r"(v) : [a] "r"(p) : "rcx", "memory");
	return check(SIGSEGV, -1, 1, before);
}

static long t_segv_accerr(void)
{
	long before = hits;
	s64 p = mmap_anon(PROT_READ | PROT_WRITE);

	if (p < 0 && p > -4096)
		return -p;
	*(volatile u64 *)p = 1;
	if (SC3(NR_mprotect, p, 4096, PROT_READ) < 0)
		return 14;
	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	movq $2, (%[a])\n1:"
			 : [r] "=m"(resume_rip) : [a] "r"(p) : "rcx", "memory");
	return check(SIGSEGV, -1, 2, before);
}

static long t_fpe(void)
{
	long before = hits;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	xor %%ecx, %%ecx\n	xor %%edx, %%edx\n	mov $1, %%eax\n	idiv %%ecx\n1:"
			 : [r] "=m"(resume_rip) : : "rax", "rcx", "rdx", "cc", "memory");
	return check(SIGFPE, -1, 1, before);
}

static long t_ud2(void)
{
	long before = hits;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	ud2\n1:" : [r] "=m"(resume_rip) : : "rcx", "memory");
	return check(SIGILL, -1, -1, before);
}

static long t_int3(void)
{
	long before = hits;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	int3\n1:" : [r] "=m"(resume_rip) : : "rcx", "memory");
	return check(SIGTRAP, -1, -1, before);
}

static long t_gp(void)
{
	long before = hits;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	mov %[a], %%rcx\n	mov %%rax, (%%rcx)\n1:"
			 : [r] "=m"(resume_rip) : [a] "r"(0xdead000000000000ul) : "rcx", "memory");
	return check(SIGSEGV, SIGBUS, -1, before);
}

static long t_usr1(void)
{
	long before = hits;
	s64 r;

	resume_rip = 0;
	r = SC2(NR_kill, SC1(NR_getpid, 0), SIGUSR1);
	if (r < 0)
		return -r;
	return check(SIGUSR1, -1, 0, before);
}

/* #SS: a push through a non-canonical RSP.  The signal frame cannot be built on that stack, so the handlers of the possible signals run on a
 * sigaltstack (SA_ONSTACK, installed only around this case); the handler puts the saved RSP back. */
static char altstk[16384] __attribute__((aligned(16)));
static int alt_ok;

static long t_ss(void)
{
	long before = hits, r;

	if (!alt_ok)
		return 1006;
	install(SIGBUS, SA_ONSTACK);
	install(SIGSEGV, SA_ONSTACK);
	__asm__ volatile("mov %%rsp, %[s]\n	lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	mov %[nc], %%rsp\n	push %%rax\n1:"
			 : [s] "=m"(resume_rsp), [r] "=m"(resume_rip) : [nc] "r"(0xdead000000000000ul) : "rcx", "memory");
	r = check(SIGBUS, SIGSEGV, -1, before);
	install(SIGBUS, 0);
	install(SIGSEGV, 0);
	return r;
}

static long t_step(void)
{
	long before = hits;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	pushfq\n	orq $0x100, (%%rsp)\n	popfq\n	nop\n1:"
			 : [r] "=m"(resume_rip) : : "rcx", "cc", "memory");
	return check(SIGTRAP, -1, 2, before);
}

static long t_int80(void)
{
	long before = hits;
	long ret;

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	mov $20, %%eax\n	int $0x80\n1:"
			 : [r] "=m"(resume_rip), "=&a"(ret) : : "rcx", "memory");
	if (hits == before) {
		resume_rip = 0;
		aux = ret;
		return CODE_SERVED;
	}
	return check(SIGSEGV, -1, -1, before);
}

static long t_x87(void)
{
	long before = hits;
	unsigned short cw = 0x37b;                              /* default 0x37f with ZE (bit 2) unmasked */

	/* st1 / st0 = 1 / 0.  AT&T `fdivrp %st,%st(1)` assembles to DE F9 = Intel FDIVP st(1),st (the well-known AT&T fdiv/fdivr operand swap). */

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	fldcw %[cw]\n	fld1\n	fldz\n	fdivrp %%st, %%st(1)\n	fwait\n1:	fnclex\n	fninit"
			 : [r] "=m"(resume_rip) : [cw] "m"(cw) : "rcx", "cc", "memory");   /* no x87/SSE clobbers: -mgeneral-regs-only, the compiler never uses them */
	return check(SIGFPE, -1, 3, before);
}

static long t_sse(void)
{
	long before = hits;
	unsigned mx_unmask = 0x1d80, mx_default = 0x1f80;       /* ZM (bit 9) unmasked / default */

	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	ldmxcsr %[un]\n	pxor %%xmm0, %%xmm0\n	mov $0x3f800000, %%eax\n	movd %%eax, %%xmm1\n"
			 "	divss %%xmm0, %%xmm1\n1:	ldmxcsr %[df]"
			 : [r] "=m"(resume_rip) : [un] "m"(mx_unmask), [df] "m"(mx_default) : "rax", "rcx", "memory");
	return check(SIGFPE, -1, 3, before);
}

static const char *tmpdir = "/tmp";

static long t_sigbus(void)
{
	long before = hits;
	char path[160];
	static const char leaf[] = "/p3_faults.txt";
	u64 n = 0, i, dl = 0;
	s64 fd, m;
	volatile char *p;
	char c;

	while (tmpdir[dl])
		dl++;
	if (dl > 120)
		return CODE_SKIP + 36;
	for (i = 0; i < dl; i++)
		path[n++] = tmpdir[i];
	for (i = 0; i < sizeof(leaf); i++)
		path[n++] = leaf[i];
	fd = open_path(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return CODE_SKIP - fd;
	c = 'x';
	if (SC3(NR_write, fd, &c, 1) != 1) {
		SC1(NR_close, fd);
		SC3(NR_unlinkat, AT_FDCWD, path, 0);
		return CODE_SKIP + 5;
	}
	m = mmap_file(fd, 8192);
	if (m < 0 && m > -4096) {
		SC1(NR_close, fd);
		SC3(NR_unlinkat, AT_FDCWD, path, 0);
		return CODE_SKIP - m;
	}
	p = (volatile char *)m;
	if (p[0] != 'x') {
		SC2(NR_munmap, m, 8192);
		SC1(NR_close, fd);
		SC3(NR_unlinkat, AT_FDCWD, path, 0);
		return 1001;
	}
	__asm__ volatile("lea 1f(%%rip), %%rcx\n	mov %%rcx, %[r]\n	movb 4096(%[a]), %%al\n1:"
			 : [r] "=m"(resume_rip) : [a] "r"(p) : "rax", "rcx", "memory");
	SC2(NR_munmap, m, 8192);
	SC1(NR_close, fd);
	SC3(NR_unlinkat, AT_FDCWD, path, 0);
	return check(SIGBUS, -1, 2, before);
}

static const char *getenv_(char **envp, const char *name)
{
	for (; *envp; envp++) {
		const char *e = *envp, *n = name;

		while (*n && *e == *n) {
			e++;
			n++;
		}
		if (!*n && *e == '=')
			return e + 1;
	}
	return 0;
}

__attribute__((noreturn)) void c_main(u64 *sp)
{
	long argc = (long)sp[0];
	char **envp = (char **)(sp + 1 + argc + 1);
	const char *v = getenv_(envp, "P3_HOST");
	int host_mode = v && v[0] == '1';
	const char *td = getenv_(envp, "P3_TMPDIR");
	struct { int sig; long e; } inst[] = { { SIGSEGV, 0 }, { SIGFPE, 0 }, { SIGILL, 0 }, { SIGTRAP, 0 }, { SIGBUS, 0 }, { SIGUSR1, 0 } };
	struct { const char *name; long (*fn)(void); } trig[] = {
		{ "segv_unmapped", t_segv_unmapped }, { "segv_accerr", t_segv_accerr }, { "fpe_idiv0", t_fpe }, { "ill_ud2", t_ud2 },
		{ "trap_int3", t_int3 }, { "gp_noncanon", t_gp }, { "usr1_self", t_usr1 }, { "ss_noncanon", t_ss }, { "single_step", t_step },
		{ "int80", t_int80 }, { "x87_div0", t_x87 }, { "sse_div0", t_sse }, { "sigbus_eof", t_sigbus },
	};
	struct { s64 sec, nsec; } nap = { 3600, 0 };
	unsigned i;

	open_log();
	emit("P3F: BEGIN");
	for (i = 0; i < sizeof(inst) / sizeof(inst[0]); i++) {
		inst[i].e = install(inst[i].sig, 0);
		report_sa(inst[i].sig, inst[i].e);                      /* `P3F: sigaction SIGSEGV ok` = handler installed */
	}
	if (td && td[0] == '/')
		tmpdir = td;
	{
		struct { void *sp; int flags; u64 size; } ss = { altstk, 0, sizeof(altstk) };
		s64 r = SC2(NR_sigaltstack, &ss, 0);

		alt_ok = r >= 0;
		report("sigaltstack", r < 0 ? -r : 0);
	}
	for (i = 0; i < sizeof(trig) / sizeof(trig[0]); i++)
		report(trig[i].name, trig[i].fn());
	emit("P3F: DONE");
	{
		s64 r = SC4(NR_reboot, 0xfee1dead, 672274793, 0x4321fedc, 0);

		report("reboot", r < 0 ? -r : 1005);
	}
	if (host_mode)
		SC1(NR_exit_group, 0);
	for (;;)
		SC2(NR_nanosleep, &nap, 0);
}

__asm__(".text\n.globl _start\n_start:\n"
	"	xor %ebp, %ebp\n"
	"	mov %rsp, %rdi\n"
	"	and $-16, %rsp\n"
	"	call c_main\n"
	"	hlt\n");
