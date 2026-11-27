/* sig_rsp_stress.c: the stack pointer and the stack below/above it must be intact across a storm of ASYNC signals.
 *
 * One worker thread runs an assembly block with rsp held constant, while a kicker thread tgkill()s SIGUSR1 at it at a high rate; the block has
 *   - a live "frame" above rsp (a canary-filled local array of the C caller),
 *   - leaf-function RED ZONE use (rsp-8 .. rsp-128 written with patterns and verified after a spin),
 *   - raw syscalls (getpid) and a short futex wait, so signals also arrive at syscall entry/exit and in a blocked syscall.
 * The handler (a) checks uc_mcontext rsp == the block's rsp whenever rip is inside the block (the register image the kernel gives a handler must be the real
 * interruption state, not a stale one), (b) in the Wine-like mode (SA_ONSTACK + a sigaltstack, as Wine's x86-64 usr1/segv handlers run) behaves like Wine's
 * call_user_apc_dispatcher path: it WRITES a CONTEXT-sized block of sentinel bytes below the INTERRUPTED rsp (uc rsp - 128 - 4096 .., which is dead memory iff the
 * rsp image is right; a stale/high rsp would land on live frames), and returns.  After every run the live frame canaries and the red zone patterns are verified.
 * usage: sig_rsp_stress [seconds=10] [mode: 0 = handler on the thread stack, 1 = sigaltstack + Wine-like write below the interrupted rsp, 2 = both alternating]
 * exit 0 = no violation.  Build: gcc -O1 -static -pthread. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define FRAME_WORDS 1024
static volatile int stop, mode;
static volatile uint64_t block_rsp;			/* rsp inside the asm block */
static volatile int in_block;
static unsigned long long handled, in_block_seen, rsp_bad, below_writes, redzone_bad, canary_bad, iterations, sigs_sent;
extern char sr_block_start[], sr_block_end[];
static pid_t worker_tid;

static void handler(int sig, siginfo_t *si, void *u)
{
	ucontext_t *uc = u;
	uint64_t rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
	(void)sig; (void)si;
	__atomic_add_fetch(&handled, 1, __ATOMIC_RELAXED);
	if (rip >= (uint64_t)(uintptr_t)sr_block_start && rip <= (uint64_t)(uintptr_t)sr_block_end) {
		__atomic_add_fetch(&in_block_seen, 1, __ATOMIC_RELAXED);
		if (rsp != block_rsp) {
			if (__atomic_add_fetch(&rsp_bad, 1, __ATOMIC_RELAXED) < 4)
				fprintf(stderr, "RSP image wrong: handler sees %llx, block rsp %llx (rip %llx)\n", (unsigned long long)rsp, (unsigned long long)block_rsp, (unsigned long long)rip);
		}
	}
	if (mode == 1 || (mode == 2 && (handled & 1))) {
		/* Wine-like: a CONTEXT image is written below the interrupted rsp (past the red zone) by the handler, which runs on the alternate stack */
		if (rsp > 1UL << 20) {
			uint64_t *p = (uint64_t *)(uintptr_t)((rsp - 128 - 4096 - 1232) & ~15UL);
			for (int i = 0; i < 1232 / 8; i++)
				p[i] = 0x3ff0000000000000ULL;	/* 1.0: what an XMM image looks like */
			__atomic_add_fetch(&below_writes, 1, __ATOMIC_RELAXED);
		}
	}
}

__asm__(
	".text\n.globl sr_block\n.type sr_block,@function\nsr_block:\n"
	/* in: rdi = &block_rsp, rsi = &in_block, rdx = &redzone_bad counter, rcx = pattern; the C caller's live frame lies above the return address */
	"sr_block_start:\n"
	"	mov %rcx, %r10\n	mov %rsp, (%rdi)\n"
	"	movl $1, (%rsi)\n"
	"	mov %r10, -8(%rsp)\n	mov %r10, -16(%rsp)\n	mov %r10, -24(%rsp)\n	mov %r10, -32(%rsp)\n"
	"	mov %r10, -40(%rsp)\n	mov %r10, -48(%rsp)\n	mov %r10, -56(%rsp)\n	mov %r10, -64(%rsp)\n"
	"	mov %r10, -72(%rsp)\n	mov %r10, -80(%rsp)\n	mov %r10, -88(%rsp)\n	mov %r10, -96(%rsp)\n"
	"	mov %r10, -104(%rsp)\n	mov %r10, -112(%rsp)\n	mov %r10, -120(%rsp)\n	mov %r10, -128(%rsp)\n"
	"	mov $2000, %r8d\n1:	pause\n	dec %r8d\n	jnz 1b\n"			/* spin: a signal here lands with the red zone live */
	"	mov $39, %eax\n	syscall\n"						/* getpid: signals at syscall entry/exit */
	"	mov $2000, %r8d\n2:	pause\n	dec %r8d\n	jnz 2b\n"
	"	xor %r9d, %r9d\n"
	"	cmp %r10, -8(%rsp)\n	jne 9f\n	cmp %r10, -16(%rsp)\n	jne 9f\n	cmp %r10, -24(%rsp)\n	jne 9f\n	cmp %r10, -32(%rsp)\n	jne 9f\n"
	"	cmp %r10, -40(%rsp)\n	jne 9f\n	cmp %r10, -48(%rsp)\n	jne 9f\n	cmp %r10, -56(%rsp)\n	jne 9f\n	cmp %r10, -64(%rsp)\n	jne 9f\n"
	"	cmp %r10, -72(%rsp)\n	jne 9f\n	cmp %r10, -80(%rsp)\n	jne 9f\n	cmp %r10, -88(%rsp)\n	jne 9f\n	cmp %r10, -96(%rsp)\n	jne 9f\n"
	"	cmp %r10, -104(%rsp)\n	jne 9f\n	cmp %r10, -112(%rsp)\n	jne 9f\n	cmp %r10, -120(%rsp)\n	jne 9f\n	cmp %r10, -128(%rsp)\n	jne 9f\n"
	"	jmp 8f\n9:	mov $1, %r9d\n"
	"8:	movl $0, (%rsi)\n"
	"	mov %r9, %rax\n"
	"sr_block_end:\n	ret\n");
uint64_t sr_block(volatile uint64_t *rsp_out, volatile int *flag, void *unused, uint64_t pattern);

static void *kicker(void *a)
{
	(void)a;
	struct timespec ts = { 0, 15000 };
	while (!stop) {
		if (worker_tid && syscall(SYS_tgkill, getpid(), worker_tid, SIGUSR1) == 0)
			__atomic_add_fetch(&sigs_sent, 1, __ATOMIC_RELAXED);
		nanosleep(&ts, 0);
	}
	return NULL;
}

static void *worker(void *a)
{
	(void)a;
	static __thread volatile uint64_t frame[FRAME_WORDS];
	stack_t ss = { .ss_sp = malloc(1 << 17), .ss_size = 1 << 17 };
	uint32_t fx = 0; uint64_t round = 0;
	sigaltstack(&ss, 0);
	worker_tid = syscall(SYS_gettid);
	while (!stop) {
		uint64_t pat = 0xA5A5000000000000ULL | ++round;
		for (int i = 0; i < FRAME_WORDS; i++) frame[i] = pat ^ (uint64_t)i * 0x9e3779b97f4a7c15ULL;
		uint64_t bad = sr_block(&block_rsp, &in_block, 0, pat * 3 + 1);
		if (bad) { if (__atomic_add_fetch(&redzone_bad, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "red zone corrupted (round %llu)\n", (unsigned long long)round); }
		for (int i = 0; i < FRAME_WORDS; i++)
			if (frame[i] != (pat ^ (uint64_t)i * 0x9e3779b97f4a7c15ULL)) {
				if (__atomic_add_fetch(&canary_bad, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "live frame canary %d corrupted: %llx want %llx\n", i, (unsigned long long)frame[i], (unsigned long long)(pat ^ (uint64_t)i * 0x9e3779b97f4a7c15ULL));
				break;
			}
		struct timespec t = { 0, 3000 };
		syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, &t, 0, 0);	/* a blocked syscall: signals interrupt it (EINTR) */
		iterations++;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10;
	mode = argc > 2 ? atoi(argv[2]) : 2;
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = handler;
	sa.sa_flags = SA_SIGINFO | (mode ? SA_ONSTACK : 0);
	if (mode == 2) sa.sa_flags |= SA_ONSTACK;
	sigaction(SIGUSR1, &sa, 0);
	pthread_t w, k;
	pthread_create(&w, 0, worker, 0);
	while (!worker_tid) usleep(1000);
	pthread_create(&k, 0, kicker, 0);
	struct timespec ts = { secs, 0 };
	nanosleep(&ts, 0);
	stop = 1;
	pthread_join(k, 0); pthread_join(w, 0);
	printf("mode %d: signals sent %llu handled %llu (%llu inside the asm block), iterations %llu, Wine-like below-rsp writes %llu\n", mode, sigs_sent, handled, in_block_seen, iterations, below_writes);
	printf("rsp image wrong %llu, red zone corrupted %llu, live frame canary corrupted %llu\n", rsp_bad, redzone_bad, canary_bad);
	int bad = rsp_bad || redzone_bad || canary_bad;
	printf("sig_rsp_stress %s\n", bad ? "FAIL" : "ok");
	return bad;
}
