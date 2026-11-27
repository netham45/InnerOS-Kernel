/* wine_dispatch.c: Wine's x86-64 __wine_syscall_dispatcher register save/restore sequence against the kernel under test (dlls/ntdll/unix/signal_x86_64.c, wine-9.0).
 * Per iteration: the frame xsave area is pre-filled with STALE data (1.0 doubles), xmm0-15 hold live values (xmm6/7/11 = 0: compiler zero registers inside a live SSE state),
 *   xsavec64 (xsave64 if no XSAVEC; eax=7 edx=0; the 64-byte header zeroed first, as Wine does) -> a unix-side syscall in the middle (getpid, sched_yield, pipe write+read,
 *   futex wait with timeout, nanosleep, a blocking read woken by a ticker thread) -> the unix code clobbers xmm6-15 -> the return path `movaps 0x1c0(%rcx)..0x250(%rcx),
 *   %xmm6..%xmm15` (frame image, XSTATE_BV ignored).  Every xmm must equal the live value afterwards, and the saved XSTATE_BV must have the SSE bit (bit 1) set.
 * Optional async SIGUSR1 storm (-s) from a kicker thread, with a handler that clobbers xmm0-15.  usage: wine_dispatch [threads=6] [seconds=20] [-s].  exit 0 = clean.
 * gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>

static volatile int stop, have_xsavec, storm, zero_mode, spin_n; static unsigned long long iters, bad_val, bad_bv, sig_hits;
struct W { pthread_t th; pid_t tid; int pp[2]; int bp[2]; uint8_t area[0x400] __attribute__((aligned(64))); uint64_t live[16][2], out[16][2]; uint32_t fx; };
static struct W Wk[32]; static int nthreads;
struct { long s, n; } g_ts = { 0, 30000 };
static const uint64_t ONE = 0x3ff0000000000000ULL;

static void on_usr1(int s) { (void)s; __atomic_add_fetch(&sig_hits, 1, __ATOMIC_RELAXED);
	__asm__ volatile("pxor %%xmm0,%%xmm0\n\tpxor %%xmm1,%%xmm1\n\tpxor %%xmm2,%%xmm2\n\tpxor %%xmm3,%%xmm3\n\tpxor %%xmm4,%%xmm4\n\tpxor %%xmm5,%%xmm5\n\tpxor %%xmm6,%%xmm6\n\tpxor %%xmm7,%%xmm7\n\t"
	                 "pxor %%xmm8,%%xmm8\n\tpxor %%xmm9,%%xmm9\n\tpxor %%xmm10,%%xmm10\n\tpxor %%xmm11,%%xmm11\n\tpxor %%xmm12,%%xmm12\n\tpxor %%xmm13,%%xmm13\n\tpxor %%xmm14,%%xmm14\n\tpxor %%xmm15,%%xmm15" :::
	                 "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15"); }

/* kind: 0 getpid 1 yield 2 pipe 3 futex 4 nanosleep 5 blocking read.  rdi = area (64-aligned), rsi = live, rdx = out, ecx = kind, r8 = &W */
long wd_run(uint8_t *area, uint64_t (*live)[2], uint64_t (*out)[2], int kind, struct W *w, int have_c);
__asm__(
	".text\n.globl wd_run\n.type wd_run,@function\nwd_run:\n"
	"	push %rbx\n	push %r12\n	push %r13\n	push %r14\n	push %r15\n	push %rbp\n"
	"	mov %rdi, %r12\n	mov %rdx, %r13\n	mov %ecx, %r14d\n	mov %r8, %r15\n	mov %r9d, %ebp\n"
#define L(i) "	movups " #i "*16(%rsi), %xmm" #i "\n"
	L(0) L(1) L(2) L(3) L(4) L(5) L(6) L(7) L(8) L(9) L(10) L(11) L(12) L(13) L(14) L(15)
#undef L
	"	cmpl $0, 0x3d4(%r12)\n	je 20f\n"
#define Z(i) "	pxor %xmm" #i ", %xmm" #i "\n"
	Z(0) Z(1) Z(2) Z(3) Z(4) Z(5) Z(6) Z(7) Z(8) Z(9) Z(10) Z(11) Z(12) Z(13) Z(14) Z(15)
#undef Z
	"20:	mov 0x3d0(%r12), %ecx\n	test %ecx, %ecx\n	jz 22f\n	cmp $-1, %ecx\n	jne 23f\n	mov $39, %eax\n	syscall\n	jmp 22f\n23:	cmp $-2, %ecx\n	jne 21f\n	mov 0x3d8(%r12), %edi\n	mov 0x3dc(%r12), %esi\n	mov $10, %edx\n	mov $234, %eax\n	syscall\n	jmp 22f\n21:	pause\n	dec %ecx\n	jnz 21b\n22:\n"
	"	xor %edx, %edx\n	mov %rdx, 0x200(%r12)\n	mov %rdx, 0x208(%r12)\n	mov %rdx, 0x210(%r12)\n	mov %rdx, 0x218(%r12)\n	mov %rdx, 0x220(%r12)\n	mov %rdx, 0x228(%r12)\n	mov %rdx, 0x230(%r12)\n	mov %rdx, 0x238(%r12)\n"
	"	mov $7, %eax\n	xor %edx, %edx\n	test %ebp, %ebp\n	jz 1f\n	.byte 0x49, 0x0f, 0xc7, 0x24, 0x24\n	jmp 2f\n"			/* xsavec64 (%r12) */
	"1:	xsave64 (%r12)\n2:\n"
	/* the unix-side syscall (registers other than xmm: free) */
	"	cmp $0, %r14d\n	jne 10f\n	mov $39, %eax\n	syscall\n	jmp 90f\n"
	"10:	cmp $1, %r14d\n	jne 11f\n	mov $24, %eax\n	syscall\n	jmp 90f\n"
	"11:	cmp $2, %r14d\n	jne 12f\n	mov 0x3e4(%r12), %edi\n	lea 0x3f8(%r12), %rsi\n	mov $1, %edx\n	mov $1, %eax\n	syscall\n	mov 0x3e0(%r12), %edi\n"
	"	lea 0x3f8(%r12), %rsi\n	mov $1, %edx\n	xor %eax, %eax\n	syscall\n	jmp 90f\n"
	"12:	cmp $3, %r14d\n	jne 13f\n	lea 0x3f0(%r12), %rdi\n	mov $202, %eax\n	mov $128, %esi\n	xor %edx, %edx\n	lea g_ts(%rip), %r10\n	xor %r8d, %r8d\n	xor %r9d, %r9d\n	syscall\n	jmp 90f\n"
	"13:	cmp $4, %r14d\n	jne 14f\n	lea g_ts(%rip), %rdi\n	xor %esi, %esi\n	mov $35, %eax\n	syscall\n	jmp 90f\n"
	"14:	mov 0x3e8(%r12), %edi\n	lea 0x3f8(%r12), %rsi\n	mov $1, %edx\n	xor %eax, %eax\n	syscall\n"
	"90:\n"
	/* the unix code clobbers the non-volatile (Windows) xmm6-15 */
#define Z(i) "	pxor %xmm" #i ", %xmm" #i "\n"
	Z(6) Z(7) Z(8) Z(9) Z(10) Z(11) Z(12) Z(13) Z(14) Z(15)
#undef Z
	/* the dispatcher return path: movaps 0x1c0(%rcx)..0x250(%rcx) = area + 0x100 + 16*(i-6) (frame 0xc0 + legacy xmm0 at 0xa0 + 16*i) */
#define R(i) "	movaps (0xa0+" #i "*16)(%r12), %xmm" #i "\n"
	R(6) R(7) R(8) R(9) R(10) R(11) R(12) R(13) R(14) R(15)
#undef R
#define S(i) "	movups %xmm" #i ", " #i "*16(%r13)\n"
	S(0) S(1) S(2) S(3) S(4) S(5) S(6) S(7) S(8) S(9) S(10) S(11) S(12) S(13) S(14) S(15)
#undef S
	"	pop %rbp\n	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n	pop %rbx\n	ret\n");

static uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33; return x; }

static void *worker(void *arg)
{
	struct W *w = arg; uint64_t seed = mix((uintptr_t)w->tid + 77);
	w->tid = syscall(SYS_gettid);
	while (!stop) {
		int i, kind = (int)(mix(seed++) % 6);
		((int *)(w->area + 0x3d0))[0] = spin_n; ((int *)(w->area + 0x3d0))[1] = zero_mode; ((int *)(w->area + 0x3d0))[2] = getpid(); ((int *)(w->area + 0x3d0))[3] = w->tid;
		for (i = 0; i < 16; i++) { w->live[i][0] = (i == 6 || i == 7 || i == 11) ? 0 : mix(seed + i * 3); w->live[i][1] = (i == 6 || i == 7 || i == 11) ? 0 : mix(seed * 7 + i); }
		if (zero_mode) memset(w->live, 0, sizeof w->live);
		for (i = 0; i < 0x300; i += 8) memcpy(w->area + i, &ONE, 8);          /* stale 1.0s: what an earlier syscall left in the frame */
		((int *)(w->area + 0x3e0))[0] = w->pp[0]; ((int *)(w->area + 0x3e0))[1] = w->pp[1]; ((int *)(w->area + 0x3e0))[2] = w->bp[0];
		wd_run(w->area, w->live, w->out, kind, w, have_xsavec);
		if (memcmp(w->out, w->live, sizeof w->out)) {
			for (i = 0; i < 16; i++)
				if (memcmp(w->out[i], w->live[i], 16)) { if (__atomic_add_fetch(&bad_val, 1, __ATOMIC_RELAXED) < 6) fprintf(stderr, "MISMATCH xmm%d = %016llx%016llx want %016llx%016llx (kind %d, XSTATE_BV=%llx)\n", i, (unsigned long long)w->out[i][1], (unsigned long long)w->out[i][0], (unsigned long long)w->live[i][1], (unsigned long long)w->live[i][0], kind, (unsigned long long)*(uint64_t *)(w->area + 0x200)); break; }
		}
		if (!(*(uint64_t *)(w->area + 0x200) & 2)) __atomic_add_fetch(&bad_bv, 1, __ATOMIC_RELAXED);
		iters++;
	}
	return 0;
}
static void *ticker(void *a) { (void)a; char b = 'x'; struct timespec t = { 0, 40000 }; while (!stop) { for (int i = 0; i < nthreads; i++) (void)!write(Wk[i].bp[1], &b, 1); nanosleep(&t, 0); } return 0; }
static void *kicker(void *a) { (void)a; struct timespec t = { 0, 25000 }; while (!stop) { for (int i = 0; i < nthreads; i++) if (Wk[i].tid) syscall(SYS_tgkill, getpid(), Wk[i].tid, SIGUSR1); nanosleep(&t, 0); } return 0; }

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 6, secs = argc > 2 ? atoi(argv[2]) : 20; pthread_t tk, ki;
	unsigned a, b, c, d;
	for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "-s")) storm = 1; if (!strcmp(argv[i], "-z")) zero_mode = 1; if (!strncmp(argv[i], "-n", 2)) spin_n = atoi(argv[i] + 2); }
	nthreads = n;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xd), "c"(1));
	have_xsavec = (a & 2) != 0;
	{ struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_usr1; sigaction(SIGUSR1, &sa, 0); }
	for (int i = 0; i < n; i++) { if (pipe(Wk[i].pp) || pipe(Wk[i].bp)) return 2; }
	/* layout expected by the asm: 4(%r15)=pp[0], 8(%r15)=pp[1], 16(%r15)=bp[0]: struct W { pthread_t(8) tid(4) pp[2] bp[2] }: pp at +12? fix offsets below */
	for (int i = 0; i < n; i++) pthread_create(&Wk[i].th, 0, worker, &Wk[i]);
	pthread_create(&tk, 0, ticker, 0);
	if (storm) pthread_create(&ki, 0, kicker, 0);
	sleep(secs); stop = 1;
	for (int i = 0; i < n; i++) pthread_join(Wk[i].th, 0);
	pthread_join(tk, 0); if (storm) pthread_join(ki, 0);
	printf("zero=%d spin=%d xsavec=%d storm=%d iterations %llu signals %llu; xmm mismatches %llu; XSTATE_BV[SSE] clear while xmm live: %llu\n%s\n", zero_mode, spin_n, have_xsavec, storm, iters, sig_hits, bad_val, bad_bv, (bad_val || bad_bv) ? "wine_dispatch FAIL" : "wine_dispatch ok");
	return (bad_val || bad_bv) ? 1 : 0;
}
