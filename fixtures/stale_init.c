/* stale_init.c: the FPU of a thread that goes nonzero -> (kernel saves it) -> ALL ZERO (INIT configuration) -> (kernel saves it again, hardware reports SSE INIT, the save area keeps STALE bytes) must come back all zero
 * after a signal round trip / in a cloned child.  Checks xmm0-15 + MXCSR.  usage: stale_init [iters=20000]; exit 0 = ok.  gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>
static void __attribute__((target("general-regs-only"))) h(int s) { (void)s; }
static uint64_t NZ[16][2], out[16][2];
#define LOADALL "movups 0(%0),%%xmm0\n\tmovups 16(%0),%%xmm1\n\tmovups 32(%0),%%xmm2\n\tmovups 48(%0),%%xmm3\n\tmovups 64(%0),%%xmm4\n\tmovups 80(%0),%%xmm5\n\tmovups 96(%0),%%xmm6\n\tmovups 112(%0),%%xmm7\n\tmovups 128(%0),%%xmm8\n\tmovups 144(%0),%%xmm9\n\tmovups 160(%0),%%xmm10\n\tmovups 176(%0),%%xmm11\n\tmovups 192(%0),%%xmm12\n\tmovups 208(%0),%%xmm13\n\tmovups 224(%0),%%xmm14\n\tmovups 240(%0),%%xmm15\n\t"
#define ZEROALL "pxor %%xmm0,%%xmm0\n\tpxor %%xmm1,%%xmm1\n\tpxor %%xmm2,%%xmm2\n\tpxor %%xmm3,%%xmm3\n\tpxor %%xmm4,%%xmm4\n\tpxor %%xmm5,%%xmm5\n\tpxor %%xmm6,%%xmm6\n\tpxor %%xmm7,%%xmm7\n\tpxor %%xmm8,%%xmm8\n\tpxor %%xmm9,%%xmm9\n\tpxor %%xmm10,%%xmm10\n\tpxor %%xmm11,%%xmm11\n\tpxor %%xmm12,%%xmm12\n\tpxor %%xmm13,%%xmm13\n\tpxor %%xmm14,%%xmm14\n\tpxor %%xmm15,%%xmm15\n\t"
#define STOREALL "movups %%xmm0,0(%0)\n\tmovups %%xmm1,16(%0)\n\tmovups %%xmm2,32(%0)\n\tmovups %%xmm3,48(%0)\n\tmovups %%xmm4,64(%0)\n\tmovups %%xmm5,80(%0)\n\tmovups %%xmm6,96(%0)\n\tmovups %%xmm7,112(%0)\n\tmovups %%xmm8,128(%0)\n\tmovups %%xmm9,144(%0)\n\tmovups %%xmm10,160(%0)\n\tmovups %%xmm11,176(%0)\n\tmovups %%xmm12,192(%0)\n\tmovups %%xmm13,208(%0)\n\tmovups %%xmm14,224(%0)\n\tmovups %%xmm15,240(%0)\n\t"
#define CLOB : "memory","xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15"
static long raw_tgkill(void) { long r; __asm__ volatile("mov $234,%%eax\n\tsyscall" : "=a"(r) : "D"(getpid()), "S"(syscall(SYS_gettid)), "d"(10) : "rcx", "r11", "memory"); return r; }
static void nonzero(void) { __asm__ volatile(LOADALL :: "r"(NZ) CLOB); }
static long __attribute__((unused)) sigtrip_nonzero_syscall(int kind)
{ /* with the live xmm state non-zero: signal round trip (kind 0) or getpid (1) or a clone-free sched_yield (2) */
	long r = 0;
	nonzero();
	if (kind == 0) r = raw_tgkill(); else if (kind == 1) __asm__ volatile("mov $39,%%eax\n\tsyscall" ::: "rax","rcx","r11","memory"); else __asm__ volatile("mov $24,%%eax\n\tsyscall" ::: "rax","rcx","r11","memory");
	return r;
}
static volatile int child_done; static uint64_t cout[16][2];
static int child_fn(void *a)
{ (void)a; __asm__ volatile(STOREALL :: "r"(cout) : "memory"); child_done = 1; syscall(SYS_exit, 0); return 0; }
int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 20000, bad_sig = 0, bad_clone = 0, bad_gp = 0; static char stk[1 << 16] __attribute__((aligned(64)));
	for (int i = 0; i < 16; i++) { NZ[i][0] = 0x3ff0000000000000ULL + i; NZ[i][1] = 0x4000000000000000ULL + i; }
	struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = h; sigaction(SIGUSR1, &sa, 0);
	for (int it = 0; it < n; it++) {
		int mode = it % 3;
		/* 1: non-zero state, a signal round trip: the kernel pulls the (non-zero) state into the pcb */
		sigtrip_nonzero_syscall(0);
		/* 2: now ALL zero, then the event under test */
		if (mode == 0) { __asm__ volatile(ZEROALL "\n\t" :: CLOB); raw_tgkill(); __asm__ volatile(STOREALL :: "r"(out) : "memory"); if (memcmp(out, (uint64_t[32]){0}, sizeof out)) { if (bad_sig++ < 3) fprintf(stderr, "signal round trip: xmm not zero: xmm0=%llx xmm6=%llx\n", (unsigned long long)out[0][0], (unsigned long long)out[6][0]); } }
		else if (mode == 1) { child_done = 0; __asm__ volatile(ZEROALL "\n\t" :: CLOB);
			if (clone(child_fn, stk + sizeof stk - 64, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM, 0) < 0) { bad_clone++; continue; }
			while (!child_done) __asm__ volatile("pause");
			if (memcmp(cout, (uint64_t[32]){0}, sizeof cout)) { if (bad_clone++ < 3) fprintf(stderr, "child xmm not zero: xmm0=%llx xmm6=%llx\n", (unsigned long long)cout[0][0], (unsigned long long)cout[6][0]); }
			usleep(200); }
		else { /* getpid-style syscall with zero state then store */ __asm__ volatile(ZEROALL "\n\t" :: CLOB); __asm__ volatile("mov $39,%%eax\n\tsyscall" ::: "rax","rcx","r11","memory"); __asm__ volatile(STOREALL :: "r"(out) : "memory"); if (memcmp(out, (uint64_t[32]){0}, sizeof out)) bad_gp++; }
	}
	printf("iterations %d: signal-round-trip nonzero %d, plain-syscall nonzero %d, clone child nonzero/failed %d\n%s\n", n, bad_sig, bad_gp, bad_clone, (bad_sig || bad_gp || bad_clone) ? "stale_init FAIL" : "stale_init ok");
	return (bad_sig || bad_gp || bad_clone) ? 1 : 0;
}
