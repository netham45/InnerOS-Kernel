/* sigfault_wine.c: a SYNCHRONOUS fault delivered to a Wine-style SIGSEGV handler that rewrites the context, and the exactness of what the kernel resumes.
 *
 * Why: BL4 under Proton takes a first SIGSEGV at 0xffffffffffffffe8 (a read, error 0x4) in a "Background Work" thread and then faults forever on an instruction fetch at 0 (43 million
 * faults in 27 minutes, three boots).  Wine's x86-64 segv_handler (dlls/ntdll/unix/signal_x86_64.c) does not "handle" a fault: it copies the interrupted context to the Windows stack, writes
 * RIP = KiUserExceptionDispatcher, RSP = the Windows stack, the argument registers and the FPU/AVX state into the signal frame and RETURNS, so rt_sigreturn is what enters the dispatcher.
 * Everything below is that pattern, with live AVX state, on a sigaltstack, per thread, repeated:
 *   1. the registers of the faulting instruction (rax rbx rcx rdx rsi rdi rbp r8-r15 hold known values, ymm0-15 hold known 256-bit values, MXCSR and the x87 control word are
 *      non-default, %fs:0 is the TCB) must reach the handler exactly: ucontext gregs, REG_ERR / REG_TRAPNO / si_code / si_addr, fpstate (xmm, the xsave header and the ymm high halves, MXCSR, FCW);
 *   2. the handler runs on the alternate stack (uc_stack, its own stack address) with the signal blocked;
 *   3. it rewrites RIP, RSP, rax, rcx, rdx, r12, MXCSR, FCW and every xmm/ymm (and sets the YMM bit of XSTATE_BV) and returns; the code it resumed at (sf_resume, on the new stack) stores every
 *      register and ymm it sees: all of them must be the rewritten values, the untouched ones the original values, %fs:0 intact, DF clear, the signal mask restored;
 *   4. the retry mode: the handler repairs the page (mprotect) and returns without touching the context: the instruction is retried and EVERYTHING must be unchanged.
 * Cases: read at -0x18 (the BL4 address), read at NULL, instruction fetch at NULL (call *%r8: RIP 0, the return address pushed), write to PROT_NONE, write to a read-only page, a
 * non-canonical access (#GP: SI_KERNEL, address 0).  The expectations are real Linux x86-64's (the same fixture is run on a native Linux first; si_code is compared with the kernel under test only
 * for the classes the SIGSEGV ABI fixes).
 *
 * usage: sigfault_wine [threads=4] [iterations per case per thread=2000] [-v]    prints one JSON line per event; exit 0 = every check held.
 * build: gcc -std=gnu11 -O2 -static -pthread -fno-pie -no-pie -o sigfault_wine sigfault_wine.c */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <cpuid.h>
#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum { INS_READ, INS_CALL, INS_WRITE };
enum { MODE_REWRITE, MODE_RETRY };

struct sfctx {
	uint64_t saved_rsp;			/* 0x000 */
	uint64_t out_gpr[16];			/* 0x008: rax rbx rcx rdx rsi rdi rbp r8..r15 (15 used) as sf_resume saw them */
	uint64_t out_rsp, out_fs0, out_flags;	/* 0x088 0x090 0x098 */
	uint32_t out_mxcsr, out_cw;		/* 0x0a0 0x0a4 */
	uint32_t in_mxcsr, in_cw, def_mxcsr, def_cw;	/* 0x0a8 0x0ac 0x0b0 0x0b4 */
	uint64_t pad[9];
	uint8_t ymm_in[16][32];			/* 0x100 */
	uint8_t ymm_out[16][32];		/* 0x300 */
	/* C side only from here */
	int mode, ins, tid;
	uint64_t addr;
	char *wtop;				/* the "Windows stack" top the handler installs */
	char *alt;
	size_t altsz;
	volatile int handled;
	/* what the handler saw */
	int h_sig, h_code, h_trap, h_altok, h_stkok, h_ssok, h_maskok, h_fpok;
	uint64_t h_addr, h_err, h_rip, h_rsp, h_gpr[16], h_flags, h_cr2, h_stack_sp;
	uint32_t h_mxcsr, h_cw, h_magic1, h_magic2, h_xfeat_hi;
	uint64_t h_xfeat, h_xbv;
	uint8_t h_ymm[16][32];
	char err[8][160];
	int nerr;
	unsigned long iters, bad;
};
_Static_assert(offsetof(struct sfctx, out_gpr) == 0x008, "layout");
_Static_assert(offsetof(struct sfctx, out_rsp) == 0x088, "layout");
_Static_assert(offsetof(struct sfctx, out_mxcsr) == 0x0a0, "layout");
_Static_assert(offsetof(struct sfctx, in_mxcsr) == 0x0a8, "layout");
_Static_assert(offsetof(struct sfctx, ymm_in) == 0x100, "layout");
_Static_assert(offsetof(struct sfctx, ymm_out) == 0x300, "layout");

__thread struct sfctx *sf_cur_g;
extern void sf_block(struct sfctx *c, uint64_t addr);
extern char sf_ins_read[], sf_ins_call[], sf_ins_write[], sf_after_call[], sf_resume[];

#define LOADK() \
	"movabs $0x2121212121212121,%rax\n movabs $0x2222222222222222,%rbx\n movabs $0x2323232323232323,%rcx\n movabs $0x2424242424242424,%rdx\n" \
	"movabs $0x2525252525252525,%rsi\n movabs $0x2626262626262626,%rdi\n movabs $0x2727272727272727,%rbp\n" \
	"movabs $0x2929292929292929,%r9\n movabs $0x2a2a2a2a2a2a2a2a,%r10\n movabs $0x2b2b2b2b2b2b2b2b,%r11\n" \
	"movabs $0x2c2c2c2c2c2c2c2c,%r12\n movabs $0x2d2d2d2d2d2d2d2d,%r13\n movabs $0x2e2e2e2e2e2e2e2e,%r14\n movabs $0x2f2f2f2f2f2f2f2f,%r15\n"

#define STORE(i, r) "mov %" r ",(8+" #i "*8)(%rax)\n"

__thread long sf_ins_g;
__asm__(
	".text\n.globl sf_block\n.type sf_block,@function\nsf_block:\n"
	"push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
	"mov %rsp,(%rdi)\n"
	"ldmxcsr 0xa8(%rdi)\nfldcw 0xac(%rdi)\n"
	"vmovdqu 0x100(%rdi),%ymm0\nvmovdqu 0x120(%rdi),%ymm1\nvmovdqu 0x140(%rdi),%ymm2\nvmovdqu 0x160(%rdi),%ymm3\n"
	"vmovdqu 0x180(%rdi),%ymm4\nvmovdqu 0x1a0(%rdi),%ymm5\nvmovdqu 0x1c0(%rdi),%ymm6\nvmovdqu 0x1e0(%rdi),%ymm7\n"
	"vmovdqu 0x200(%rdi),%ymm8\nvmovdqu 0x220(%rdi),%ymm9\nvmovdqu 0x240(%rdi),%ymm10\nvmovdqu 0x260(%rdi),%ymm11\n"
	"vmovdqu 0x280(%rdi),%ymm12\nvmovdqu 0x2a0(%rdi),%ymm13\nvmovdqu 0x2c0(%rdi),%ymm14\nvmovdqu 0x2e0(%rdi),%ymm15\n"
	"mov %rsi,%r8\n"
	LOADK()
	"cmpq $1,%fs:sf_ins_g@tpoff\n"
	"je 1f\n"
	"cmpq $2,%fs:sf_ins_g@tpoff\n"
	"je 2f\n"
	".globl sf_ins_read\nsf_ins_read:\nmov (%r8),%r9\njmp sf_resume\n"
	"1:\n"
	".globl sf_ins_call\nsf_ins_call:\ncall *%r8\n"
	".globl sf_after_call\nsf_after_call:\njmp sf_resume\n"
	"2:\n"
	".globl sf_ins_write\nsf_ins_write:\nmov %r9,(%r8)\njmp sf_resume\n"
	".globl sf_resume\n.type sf_resume,@function\nsf_resume:\n"
	"push %rax\npush %rcx\n"
	"movq %fs:sf_cur_g@tpoff,%rax\n"
	STORE(1, "rbx") STORE(3, "rdx") STORE(4, "rsi") STORE(5, "rdi") STORE(6, "rbp") STORE(7, "r8") STORE(8, "r9") STORE(9, "r10") STORE(10, "r11")
	STORE(11, "r12") STORE(12, "r13") STORE(13, "r14") STORE(14, "r15")
	"pushfq\npop %rdx\nmov %rdx,0x98(%rax)\n"
	"lea 16(%rsp),%rdx\nmov %rdx,0x88(%rax)\n"
	"mov %fs:0,%rdx\nmov %rdx,0x90(%rax)\n"
	"stmxcsr 0xa0(%rax)\nfnstcw 0xa4(%rax)\n"
	"vmovdqu %ymm0,0x300(%rax)\nvmovdqu %ymm1,0x320(%rax)\nvmovdqu %ymm2,0x340(%rax)\nvmovdqu %ymm3,0x360(%rax)\n"
	"vmovdqu %ymm4,0x380(%rax)\nvmovdqu %ymm5,0x3a0(%rax)\nvmovdqu %ymm6,0x3c0(%rax)\nvmovdqu %ymm7,0x3e0(%rax)\n"
	"vmovdqu %ymm8,0x400(%rax)\nvmovdqu %ymm9,0x420(%rax)\nvmovdqu %ymm10,0x440(%rax)\nvmovdqu %ymm11,0x460(%rax)\n"
	"vmovdqu %ymm12,0x480(%rax)\nvmovdqu %ymm13,0x4a0(%rax)\nvmovdqu %ymm14,0x4c0(%rax)\nvmovdqu %ymm15,0x4e0(%rax)\n"
	"pop %rcx\nmov %rcx,0x18(%rax)\n"
	"pop %rdx\nmov %rdx,0x8(%rax)\n"
	"ldmxcsr 0xb0(%rax)\nfldcw 0xb4(%rax)\n"
	"mov 0(%rax),%rsp\n"
	"pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n"
	".size sf_block,.-sf_block\n");

/* ---- the C side ---- */
static int verbose;
static int ymm_off = 576;

static void fail(struct sfctx *c, const char *fmt, ...)
{
	va_list ap;

	c->bad++;
	if (c->nerr < 8) {
		va_start(ap, fmt);
		vsnprintf(c->err[c->nerr++], sizeof(c->err[0]), fmt, ap);
		va_end(ap);
	}
}
#define CHK(c, cond, ...) do { if (!(cond)) fail(c, __VA_ARGS__); } while (0)

static const int GIDX[15] = { REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_RBP, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
static uint64_t kval(int i) { return 0x0101010101010101ull * (uint64_t)(0x21 + i); }	/* the constants of LOADK (r8 is overwritten with the fault address) */

#define MARK_RAX 0xa1a1a1a1a1a1a1a1ull
#define MARK_RCX 0xc1c1c1c1c1c1c1c1ull
#define MARK_R12 0x1212121212121212ull
#define REWRITE_MXCSR 0x5f80u
#define REWRITE_CW 0x037fu

static void on_segv(int sig, siginfo_t *si, void *vuc)
{
	ucontext_t *uc = vuc;
	struct sfctx *c = sf_cur_g;
	greg_t *g = uc->uc_mcontext.gregs;
	char here;
	sigset_t cur;
	struct _libc_fpstate *fp = uc->uc_mcontext.fpregs;
	char *x = (char *)fp;
	int i, b;

	c->handled++;
	c->h_sig = sig;
	c->h_code = si->si_code;
	c->h_addr = (uint64_t)si->si_addr;
	c->h_err = (uint64_t)g[REG_ERR];
	c->h_trap = (int)g[REG_TRAPNO];
	c->h_rip = (uint64_t)g[REG_RIP];
	c->h_rsp = (uint64_t)g[REG_RSP];
	c->h_flags = (uint64_t)g[REG_EFL];
	c->h_cr2 = (uint64_t)g[REG_CR2];
	for (i = 0; i < 15; i++)
		c->h_gpr[i] = (uint64_t)g[GIDX[i]];
	c->h_stack_sp = (uint64_t)&here;
	c->h_stkok = (char *)&here >= c->alt && (char *)&here < c->alt + c->altsz;
	c->h_ssok = uc->uc_stack.ss_sp == (void *)c->alt && uc->uc_stack.ss_size == c->altsz;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	c->h_maskok = sigismember(&cur, SIGSEGV) == 1 && sigismember(&uc->uc_sigmask, SIGSEGV) == 0;
	c->h_fpok = fp != NULL;
	if (!fp)
		return;
	c->h_mxcsr = fp->mxcsr;
	c->h_cw = fp->cwd;
	memcpy(&c->h_magic1, x + 464, 4);
	memcpy(&c->h_xfeat, x + 472, 8);
	{
		uint32_t ext;

		memcpy(&ext, x + 468, 4);
		memcpy(&c->h_magic2, x + ext - 4, 4);
	}
	memcpy(&c->h_xbv, x + 512, 8);
	for (i = 0; i < 16; i++) {
		memcpy(c->h_ymm[i], x + 160 + 16 * i, 16);
		memcpy(c->h_ymm[i] + 16, x + ymm_off + 16 * i, 16);
	}
	if (c->mode == MODE_RETRY) {
		uint64_t page = c->addr & ~4095ull;

		if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE))
			_exit(97);
		return;
	}
	/* Wine's segv_handler -> setup_exception: enter the dispatcher on the Windows stack with the context rewritten in the signal frame */
	g[REG_RIP] = (greg_t)sf_resume;
	g[REG_RSP] = (greg_t)c->wtop;
	g[REG_RAX] = (greg_t)MARK_RAX;
	g[REG_RCX] = (greg_t)MARK_RCX;
	g[REG_RDX] = (greg_t)si->si_addr;
	g[REG_R12] = (greg_t)MARK_R12;
	fp->mxcsr = REWRITE_MXCSR;
	fp->cwd = REWRITE_CW;
	for (i = 0; i < 16; i++)
		for (b = 0; b < 16; b++) {
			x[160 + 16 * i + b] ^= 0xff;
			x[ymm_off + 16 * i + b] ^= 0xff;
		}
	{
		uint64_t bv;

		memcpy(&bv, x + 512, 8);
		bv |= 7;
		memcpy(x + 512, &bv, 8);
	}
}

struct kase {
	const char *name;
	int ins, mode;
	int target;				/* 0 fixed address, 1 PROT_NONE page, 2 read-only page */
	uint64_t addr;
	int code_a, code_b;			/* acceptable si_code values */
	int trap;
	uint64_t err_mask, err_val;
};
#define SEGV_MAPERR_ 1
#define SEGV_ACCERR_ 2
static const struct kase CASES[] = {
	{ "read-kern-e8",  INS_READ,  MODE_REWRITE, 0, 0xffffffffffffffe8ull, 1, 1, 14, 0x16, 0x04 },	/* the BL4 address: a kernel-half address is SEGV_MAPERR (native Linux 6.6: code 1, err 5) */
	{ "read-null",     INS_READ,  MODE_REWRITE, 0, 0, 1, 2, 14, 0x16, 0x04 },
	{ "fetch-null",    INS_CALL,  MODE_REWRITE, 0, 0, 1, 2, 14, 0x14, 0x14 },
	{ "write-none",    INS_WRITE, MODE_REWRITE, 1, 0, 2, 2, 14, 0x06, 0x06 },
	{ "write-ro",      INS_WRITE, MODE_REWRITE, 2, 0, 2, 2, 14, 0x07, 0x07 },
	{ "gp",            INS_READ,  MODE_REWRITE, 0, 0x8000000000000000ull, 0x80, 0x80, 13, 0xffff, 0 },
	{ "read-none-retry",  INS_READ,  MODE_RETRY, 1, 0, 2, 2, 14, 0x06, 0x04 },
	{ "write-none-retry", INS_WRITE, MODE_RETRY, 1, 0, 2, 2, 14, 0x06, 0x06 },
	{ "write-ro-retry",   INS_WRITE, MODE_RETRY, 2, 0, 2, 2, 14, 0x07, 0x07 },
};
#define NCASES (int)(sizeof(CASES) / sizeof(CASES[0]))

static uint64_t rng_state;
static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

struct thr { pthread_t th; int id, iters; struct sfctx *c; unsigned long per_case[16]; };

static void one(struct thr *t, const struct kase *k, int ki, char *pn, char *pr, uint64_t *seed)
{
	struct sfctx *c = t->c;
	uint64_t addr = k->addr, want_val = 0;
	int i, j;
	unsigned long before = c->bad;
	sigset_t m;
	uint64_t gs;

	c->mode = k->mode;
	c->ins = k->ins;
	sf_ins_g = k->ins;
	if (k->target == 1) {
		mprotect(pn, 4096, PROT_NONE);
		addr = (uint64_t)pn + 8 * (rnd(seed) % 400);
	} else if (k->target == 2) {
		mprotect(pr, 4096, PROT_READ | PROT_WRITE);
		memset(pr, 0x5a, 8);
		mprotect(pr, 4096, PROT_READ);
		addr = (uint64_t)pr + 8 * (rnd(seed) % 400);
	}
	c->addr = addr;
	for (i = 0; i < 16; i++)
		for (j = 0; j < 4; j++) {
			uint64_t v = rnd(seed);

			memcpy(c->ymm_in[i] + 8 * j, &v, 8);
		}
	memset(c->out_gpr, 0, sizeof(c->out_gpr));
	memset(c->ymm_out, 0, sizeof(c->ymm_out));
	c->handled = 0;
	c->out_rsp = c->out_fs0 = c->out_flags = 0;
	c->out_mxcsr = c->out_cw = 0;
	if (k->mode == MODE_RETRY && k->ins == INS_READ) {
		want_val = 0;			/* the page's contents: read back after the run (the page is shared with the store cases) */
	} else if (k->mode == MODE_RETRY && k->ins == INS_WRITE) {
		want_val = kval(8);
	}
	sf_block(c, addr);
	if (k->mode == MODE_RETRY && k->ins == INS_READ)
		want_val = *(volatile uint64_t *)addr;
	c->iters++;
	t->per_case[ki]++;
	CHK(c, c->handled == 1, "%s: handler ran %d times", k->name, c->handled);
	/* what the handler saw */
	CHK(c, c->h_sig == SIGSEGV, "%s: sig %d", k->name, c->h_sig);
	CHK(c, c->h_code == k->code_a || c->h_code == k->code_b, "%s: si_code %d", k->name, c->h_code);
	CHK(c, k->trap != 14 || c->h_addr == addr, "%s: si_addr %#llx want %#llx", k->name, (unsigned long long)c->h_addr, (unsigned long long)addr);
	CHK(c, k->trap != 13 || c->h_addr == 0, "%s: #GP si_addr %#llx", k->name, (unsigned long long)c->h_addr);
	CHK(c, c->h_trap == k->trap, "%s: trapno %d want %d", k->name, c->h_trap, k->trap);
	CHK(c, (c->h_err & k->err_mask) == k->err_val, "%s: err %#llx", k->name, (unsigned long long)c->h_err);
	CHK(c, k->trap != 14 || c->h_cr2 == addr, "%s: cr2 %#llx", k->name, (unsigned long long)c->h_cr2);
	if (k->ins == INS_CALL) {
		CHK(c, c->h_rip == 0, "%s: rip %#llx want 0", k->name, (unsigned long long)c->h_rip);
		CHK(c, c->h_rsp == c->saved_rsp - 8, "%s: rsp %#llx want %#llx", k->name, (unsigned long long)c->h_rsp, (unsigned long long)c->saved_rsp - 8);
	} else {
		CHK(c, c->h_rip == (uint64_t)(k->ins == INS_READ ? sf_ins_read : sf_ins_write), "%s: rip %#llx", k->name, (unsigned long long)c->h_rip);
		CHK(c, c->h_rsp == c->saved_rsp, "%s: rsp %#llx want %#llx", k->name, (unsigned long long)c->h_rsp, (unsigned long long)c->saved_rsp);
	}
	for (i = 0; i < 15; i++) {
		uint64_t want = i == 7 ? addr : kval(i);

		CHK(c, c->h_gpr[i] == want, "%s: handler gpr[%d] %#llx want %#llx", k->name, i, (unsigned long long)c->h_gpr[i], (unsigned long long)want);
	}
	CHK(c, !(c->h_flags & 0x400), "%s: DF set in the handler", k->name);
	CHK(c, c->h_stkok, "%s: handler not on the alternate stack (%#llx)", k->name, (unsigned long long)c->h_stack_sp);
	CHK(c, c->h_ssok, "%s: uc_stack", k->name);
	CHK(c, c->h_maskok, "%s: signal mask in the handler", k->name);
	CHK(c, c->h_fpok && c->h_magic1 == 0x46505853u && c->h_magic2 == 0x46505845u, "%s: fpstate magic %#x/%#x", k->name, c->h_magic1, c->h_magic2);
	CHK(c, (c->h_xfeat & 7) == 7, "%s: xfeatures %#llx", k->name, (unsigned long long)c->h_xfeat);
	CHK(c, c->h_mxcsr == c->in_mxcsr, "%s: handler mxcsr %#x want %#x", k->name, c->h_mxcsr, c->in_mxcsr);
	CHK(c, c->h_cw == c->in_cw, "%s: handler fcw %#x want %#x", k->name, c->h_cw, c->in_cw);
	CHK(c, (c->h_xbv & 4) != 0, "%s: xstate_bv %#llx lacks YMM", k->name, (unsigned long long)c->h_xbv);
	for (i = 0; i < 16; i++)
		if (memcmp(c->h_ymm[i], c->ymm_in[i], 32)) {
			fail(c, "%s: handler ymm%d differs from the live value", k->name, i);
			break;
		}
	/* what the resumed code saw */
	if (k->mode == MODE_REWRITE) {
		static const int MOD[15] = { 1, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0 };
		uint64_t modv[15];

		modv[0] = MARK_RAX; modv[2] = MARK_RCX; modv[3] = c->h_addr; modv[11] = MARK_R12;
		for (i = 0; i < 15; i++) {
			uint64_t want = MOD[i] ? modv[i] : (i == 7 ? addr : kval(i));

			CHK(c, c->out_gpr[i] == want, "%s: resumed gpr[%d] %#llx want %#llx", k->name, i, (unsigned long long)c->out_gpr[i], (unsigned long long)want);
		}
		CHK(c, c->out_rsp == (uint64_t)c->wtop, "%s: resumed rsp %#llx want %#llx", k->name, (unsigned long long)c->out_rsp, (unsigned long long)c->wtop);
		CHK(c, c->out_mxcsr == REWRITE_MXCSR, "%s: resumed mxcsr %#x", k->name, c->out_mxcsr);
		CHK(c, c->out_cw == REWRITE_CW, "%s: resumed fcw %#x", k->name, c->out_cw);
		for (i = 0; i < 16; i++) {
			uint8_t w[32];

			for (j = 0; j < 32; j++)
				w[j] = c->ymm_in[i][j] ^ 0xff;
			if (memcmp(c->ymm_out[i], w, 32)) {
				fail(c, "%s: resumed ymm%d is not the rewritten value", k->name, i);
				break;
			}
		}
	} else {
		for (i = 0; i < 15; i++) {
			uint64_t want = i == 7 ? addr : kval(i);

			if (i == 8 && k->ins == INS_READ)
				want = want_val;
			CHK(c, c->out_gpr[i] == want, "%s: retried gpr[%d] %#llx want %#llx", k->name, i, (unsigned long long)c->out_gpr[i], (unsigned long long)want);
		}
		CHK(c, c->out_rsp == c->saved_rsp, "%s: retried rsp %#llx want %#llx", k->name, (unsigned long long)c->out_rsp, (unsigned long long)c->saved_rsp);
		CHK(c, c->out_mxcsr == c->in_mxcsr, "%s: retried mxcsr %#x", k->name, c->out_mxcsr);
		CHK(c, c->out_cw == c->in_cw, "%s: retried fcw %#x", k->name, c->out_cw);
		for (i = 0; i < 16; i++)
			if (memcmp(c->ymm_out[i], c->ymm_in[i], 32)) {
				fail(c, "%s: retried ymm%d changed", k->name, i);
				break;
			}
		if (k->ins == INS_WRITE)
			CHK(c, *(volatile uint64_t *)addr == want_val, "%s: the retried store did not land (%#llx)", k->name, (unsigned long long)*(volatile uint64_t *)addr);
	}
	CHK(c, c->out_fs0 == (uint64_t)pthread_self(), "%s: %%fs:0 %#llx want %#llx", k->name, (unsigned long long)c->out_fs0, (unsigned long long)pthread_self());
	CHK(c, (c->out_flags & 0x8d5 & ~0x1) == (c->h_flags & 0x8d5 & ~0x1) || k->mode == MODE_REWRITE, "%s: flags %#llx vs %#llx", k->name, (unsigned long long)c->out_flags, (unsigned long long)c->h_flags);
	CHK(c, !(c->out_flags & 0x400), "%s: DF set after the resume", k->name);
	sigprocmask(SIG_BLOCK, NULL, &m);
	CHK(c, !sigismember(&m, SIGSEGV), "%s: SIGSEGV still blocked after sigreturn", k->name);
	syscall(SYS_arch_prctl, ARCH_GET_GS, &gs);
	CHK(c, gs == 0x6c6c6c6c6000ull + (uint64_t)c->tid, "%s: gs base %#llx", k->name, (unsigned long long)gs);
	if (verbose && c->bad != before)
		fprintf(stderr, "case %s failed (iteration %lu)\n", k->name, c->iters);
}

static void *worker(void *arg)
{
	struct thr *t = arg;
	struct sfctx *c = t->c;
	stack_t ss;
	uint64_t seed = 0x9e3779b97f4a7c15ull ^ ((uint64_t)t->id * 0x100000001b3ull) ^ rng_state;
	char *pn, *pr;
	int it, k;

	c->tid = t->id;
	sf_cur_g = c;
	c->altsz = 128 * 1024;
	c->alt = mmap(NULL, c->altsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	{
		char *w = mmap(NULL, 256 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		c->wtop = w + 256 * 1024 - 4096 - 8;		/* a Windows stack: 16-byte aligned minus the return slot */
	}
	pn = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pr = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (c->alt == MAP_FAILED || pn == MAP_FAILED || pr == MAP_FAILED)
		_exit(98);
	ss.ss_sp = c->alt;
	ss.ss_size = c->altsz;
	ss.ss_flags = 0;
	if (sigaltstack(&ss, NULL))
		_exit(96);
	syscall(SYS_arch_prctl, ARCH_SET_GS, 0x6c6c6c6c6000ull + (uint64_t)t->id);
	c->in_mxcsr = 0x3f80;			/* round down */
	c->in_cw = 0x077f;
	c->def_mxcsr = 0x1f80;
	c->def_cw = 0x037f;
	for (it = 0; it < t->iters; it++)
		for (k = 0; k < NCASES; k++)
			one(t, &CASES[k], k, pn, pr, &seed);
	return NULL;
}

int main(int argc, char **argv)
{
	int nt = 4, iters = 2000, i, k, a;
	struct sigaction sa;
	struct thr *th;
	unsigned long bad = 0, total = 0, runs[16] = { 0 };
	unsigned int eax, ebx, ecx, edx;

	for (a = 1; a < argc; a++) {
		if (!strcmp(argv[a], "-v"))
			verbose = 1;
		else if (a == 1)
			nt = atoi(argv[a]);
		else if (a == 2)
			iters = atoi(argv[a]);
	}
	if (nt < 1 || nt > 32)
		nt = 4;
	if (!__get_cpuid_count(0xd, 2, &eax, &ebx, &ecx, &edx) || ebx < 576 || ebx > 4096) {
		printf("{\"fixture\":\"sigfault_wine\",\"event\":\"result\",\"ok\":false,\"why\":\"no usable xsave ymm offset\"}\n");
		return 2;
	}
	ymm_off = (int)ebx;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	th = calloc(nt, sizeof(*th));
	for (i = 0; i < nt; i++) {
		th[i].id = i + 1;
		th[i].iters = iters;
		th[i].c = aligned_alloc(64, (sizeof(struct sfctx) + 63) & ~63ul);
		memset(th[i].c, 0, sizeof(struct sfctx));
		pthread_create(&th[i].th, NULL, worker, &th[i]);
	}
	for (i = 0; i < nt; i++) {
		pthread_join(th[i].th, NULL);
		bad += th[i].c->bad;
		total += th[i].c->iters;
		for (k = 0; k < NCASES; k++)
			runs[k] += th[i].per_case[k];
		for (k = 0; k < th[i].c->nerr; k++)
			printf("{\"fixture\":\"sigfault_wine\",\"event\":\"mismatch\",\"thread\":%d,\"what\":\"%s\"}\n", th[i].id, th[i].c->err[k]);
	}
	printf("{\"fixture\":\"sigfault_wine\",\"event\":\"result\",\"ok\":%s,\"threads\":%d,\"faults\":%lu,\"mismatches\":%lu,\"ymm_off\":%d,\"cases\":%d}\n",
	       bad == 0 && total == (unsigned long)nt * iters * NCASES ? "true" : "false", nt, total, bad, ymm_off, NCASES);
	return bad == 0 ? 0 : 1;
}
