/*
 * 32-bit companion of fixtures/xstate_fork.c: ymm0-7 and MXCSR across i386 signal frames (rt and legacy, read and
 * restored) and fork.  Freestanding (no 32-bit libc needed):
 *   gcc -m32 -march=i686 -mno-sse -O2 -ffreestanding -fno-pie -no-pie -fno-stack-protector -nostdlib -static
 * Exit status 0 = passed, otherwise the bits of what failed.
 */
typedef unsigned int u32;
typedef unsigned char u8;

#define NR_exit 1
#define NR_fork 2
#define NR_waitpid 7
#define NR_getpid 20
#define NR_sigreturn 119
#define NR_rt_sigreturn 173
#define NR_rt_sigaction 174
#define NR_gettid 224
#define NR_tgkill 270
#define SIGUSR1 10
#define SIGUSR2 12
#define SA_SIGINFO 0x00000004u
#define SA_RESTORER 0x04000000u

struct fpimg {
	u8 ymm[8][32];
	u32 mxcsr;
};

static struct fpimg in, out, junk, junk_out;
static const u32 mxcsr_default = 0x1f80;
static volatile int bad, seen;

static long sys4(long nr, long a, long b, long c, long d)
{
	long ret;

	__asm__ volatile("int $0x80" : "=a" (ret) : "a" (nr), "b" (a), "c" (b), "d" (c), "S" (d) : "memory");
	return ret;
}

#define YMM8 "0,1,2,3,4,5,6,7"
static long fp_int80(const struct fpimg *from, struct fpimg *to, long nr, long a, long b, long c)
{
	long ret;

	__asm__ volatile("ldmxcsr 256(%%esi)\n\t"
			 ".irp n," YMM8 "\n\tvmovdqu \\n*32(%%esi), %%ymm\\n\n\t.endr\n\t"
			 "int $0x80\n\t"
			 ".irp n," YMM8 "\n\tvmovdqu %%ymm\\n, \\n*32(%%edi)\n\t.endr\n\t"
			 "stmxcsr 256(%%edi)\n\t"
			 "ldmxcsr %[def]\n\t"
			 : "=a" (ret)
			 : "a" (nr), "b" (a), "c" (b), "d" (c), "S" (from), "D" (to), [def] "m" (mxcsr_default)
			 : "memory");
	return ret;
}

static void fill(struct fpimg *img, u32 seed)
{
	u8 *p = &img->ymm[0][0];

	for (u32 i = 0; i < sizeof(img->ymm); i++)
		p[i] = (u8)(seed * 2654435761u >> 24) + i * 7;
	img->mxcsr = 0x1f80 | (seed & 3) << 13;
}

static int same(const struct fpimg *a, const struct fpimg *b)
{
	const u8 *x = &a->ymm[0][0], *y = &b->ymm[0][0];

	for (u32 i = 0; i < sizeof(a->ymm); i++)
		if (x[i] != y[i])
			return 0;
	return a->mxcsr == b->mxcsr;
}

static void check_frame(const u8 *fpstate)
{
	/* struct _fpstate_32: 112 bytes of i387 state, then the XSAVE image. */
	const u8 *x = fpstate + 112;
	u32 mxcsr;

	__asm__ volatile("stmxcsr %0" : "=m" (mxcsr));
	if (mxcsr != 0x1f80 || !fpstate) {
		bad |= 1;
		return;
	}
	if (*(const u32 *)(x + 464) != 0x46505853 || *(const u32 *)(x + 24) != in.mxcsr)
		bad |= 2;
	for (int i = 0; i < 8; i++)
		for (int k = 0; k < 16; k++)
			if (x[160 + 16 * i + k] != in.ymm[i][k] || x[576 + 16 * i + k] != in.ymm[i][16 + k])
				bad |= 4;
	fill(&junk, 0xdead);
	fp_int80(&junk, &junk_out, NR_getpid, 0, 0, 0);
	seen++;
}

/* struct ucontext_ia32: flags, link, stack (12 bytes), then sigcontext_32 whose fpstate pointer is at offset 76. */
static void rt_handler(int sig, void *info, u8 *uc)
{
	(void)sig;
	(void)info;
	check_frame(*(const u8 *const *)(uc + 20 + 76));
}

/* Legacy frame: the sigcontext follows the return address and the signal number on the stack. */
static void __attribute__((used)) legacy_check(const u8 *sc)
{
	check_frame(*(const u8 *const *)(sc + 76));
}

void rt_restorer(void);
void legacy_restorer(void);
void legacy_handler(void);
__asm__(".text\n"
	"rt_restorer:\n\tmov $173, %eax\n\tint $0x80\n"
	"legacy_restorer:\n\tpop %eax\n\tmov $119, %eax\n\tint $0x80\n"
	"legacy_handler:\n\tlea 8(%esp), %eax\n\tsub $8, %esp\n\tpush %eax\n\tcall legacy_check\n\tadd $12, %esp\n\tret\n");

struct ksa {
	void *handler;
	u32 flags;
	void (*restorer)(void);
	u32 mask[2];
};

static void __attribute__((used)) start(void)
{
	static struct ksa rt, legacy;
	int status = -1, failed = 0;
	long pid;

	rt.handler = (void *)rt_handler;
	rt.flags = SA_SIGINFO | SA_RESTORER;
	rt.restorer = rt_restorer;
	legacy.handler = (void *)legacy_handler;
	legacy.flags = SA_RESTORER;
	legacy.restorer = legacy_restorer;
	sys4(NR_rt_sigaction, SIGUSR1, (long)&rt, 0, 8);
	sys4(NR_rt_sigaction, SIGUSR2, (long)&legacy, 0, 8);

	for (u32 i = 0; i < 100; i++) {
		fill(&in, i + 1);
		fp_int80(&in, &out, NR_tgkill, sys4(NR_getpid, 0, 0, 0, 0), sys4(NR_gettid, 0, 0, 0, 0), i & 1 ? SIGUSR2 : SIGUSR1);
		if (!same(&in, &out))
			failed |= 8;
		pid = fp_int80(&in, &out, NR_fork, 0, 0, 0);
		if (!pid)
			sys4(NR_exit, !same(&in, &out), 0, 0, 0);
		if (!same(&in, &out) || pid < 0 || sys4(NR_waitpid, pid, (long)&status, 0, 0) != pid || status)
			failed |= 16;
	}
	if (seen != 100)
		failed |= 32;
	sys4(NR_exit, failed | bad, 0, 0, 0);
}

__asm__(".text\n.globl _start\n_start:\n\tand $-16, %esp\n\tcall start\n");
