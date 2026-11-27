/* fpu_ptrace.c: reading (and writing back) the FPU state of a RUNNING thread through ptrace (wineserver's get_thread_context/suspend path) must not disturb its registers.
 * Child A spins loading xmm0-15 with known patterns (xmm6/7/11 zero), makes a raw syscall (getpid / sched_yield / write to a pipe), and compares the registers afterwards; the
 * tracer repeatedly PTRACE_SEIZE+INTERRUPT, reads PTRACE_GETFPREGS and PTRACE_GETREGSET(NT_X86_XSTATE), optionally writes the SAME state back (SETFPREGS), then resumes it.
 * A counts mismatches in a shared counter.  usage: fpu_ptrace [rounds=3000] [setback=1]; exit 0 = no mismatch.  gcc -O2 -static */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef PTRACE_SEIZE
#define PTRACE_SEIZE 0x4206
#define PTRACE_INTERRUPT 0x4207
#endif
struct sh { volatile uint64_t bad, iters; volatile int stop; };
static struct { long s, n; } g_ts = { 0, 20000 };
static uint64_t P[16][2];

static void child(struct sh *s)
{
	int pp[2]; char b = 'x';
	for (int i = 0; i < 16; i++) { P[i][0] = (i == 6 || i == 7 || i == 11) ? 0 : 0x4000000000000000ULL + (uint64_t)i * 0x0101010101ULL + 1; P[i][1] = (i == 6 || i == 7 || i == 11) ? 0 : 0x3ff0000000000000ULL + (uint64_t)i; }
	if (pipe(pp)) _exit(2);
	while (!s->stop) {
		uint64_t out[16][2]; int k = (int)(s->iters & 3);
		__asm__ volatile(
			"movups 0(%[p]), %%xmm0\n\tmovups 16(%[p]), %%xmm1\n\tmovups 32(%[p]), %%xmm2\n\tmovups 48(%[p]), %%xmm3\n\tmovups 64(%[p]), %%xmm4\n\tmovups 80(%[p]), %%xmm5\n\t"
			"movups 96(%[p]), %%xmm6\n\tmovups 112(%[p]), %%xmm7\n\tmovups 128(%[p]), %%xmm8\n\tmovups 144(%[p]), %%xmm9\n\tmovups 160(%[p]), %%xmm10\n\tmovups 176(%[p]), %%xmm11\n\t"
			"movups 192(%[p]), %%xmm12\n\tmovups 208(%[p]), %%xmm13\n\tmovups 224(%[p]), %%xmm14\n\tmovups 240(%[p]), %%xmm15\n\t"
			:: [p] "r"(P) : "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15");
		/* the syscall (kind k) with the registers live: raw, so libc cannot clobber them */
		if (k == 0) __asm__ volatile("mov $39, %%eax\n\tsyscall" ::: "rax", "rcx", "r11", "memory");
		else if (k == 1) __asm__ volatile("mov $24, %%eax\n\tsyscall" ::: "rax", "rcx", "r11", "memory");
		else if (k == 2) __asm__ volatile("mov $1, %%eax\n\tmov %0, %%edi\n\tmov %1, %%rsi\n\tmov $1, %%edx\n\tsyscall\n\tmov $0, %%eax\n\tmov %2, %%edi\n\tmov %1, %%rsi\n\tmov $1, %%edx\n\tsyscall" :: "r"(pp[1]), "r"(&b), "r"(pp[0]) : "rax", "rdi", "rsi", "rdx", "rcx", "r11", "memory");
		else { __asm__ volatile("mov $35, %%eax\n\tmov %0, %%rdi\n\txor %%esi, %%esi\n\tsyscall" :: "r"(&g_ts) : "rax", "rdi", "rsi", "rcx", "r11", "memory"); }
		__asm__ volatile(
			"movups %%xmm0, 0(%[o])\n\tmovups %%xmm1, 16(%[o])\n\tmovups %%xmm2, 32(%[o])\n\tmovups %%xmm3, 48(%[o])\n\tmovups %%xmm4, 64(%[o])\n\tmovups %%xmm5, 80(%[o])\n\t"
			"movups %%xmm6, 96(%[o])\n\tmovups %%xmm7, 112(%[o])\n\tmovups %%xmm8, 128(%[o])\n\tmovups %%xmm9, 144(%[o])\n\tmovups %%xmm10, 160(%[o])\n\tmovups %%xmm11, 176(%[o])\n\t"
			"movups %%xmm12, 192(%[o])\n\tmovups %%xmm13, 208(%[o])\n\tmovups %%xmm14, 224(%[o])\n\tmovups %%xmm15, 240(%[o])\n\t" :: [o] "r"(out) : "memory");
		if (memcmp(out, P, sizeof out)) {
			for (int i = 0; i < 16; i++)
				if (memcmp(out[i], P[i], 16)) { if (s->bad < 4) fprintf(stderr, "A: xmm%d = %016llx%016llx want %016llx%016llx (kind %d)\n", i, (unsigned long long)out[i][1], (unsigned long long)out[i][0], (unsigned long long)P[i][1], (unsigned long long)P[i][0], k); break; }
			s->bad++;
		}
		s->iters++;
	}
	_exit(0);
}

int main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3000, setback = argc > 2 ? atoi(argv[2]) : 1;
	struct sh *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pid_t pid = fork();
	if (!pid) child(s);
	usleep(100000);
	int ok = 0, fail = 0;
	for (int r = 0; r < rounds; r++) {
		int st;
		if (ptrace(PTRACE_SEIZE, pid, 0, 0)) { fail++; continue; }
		ptrace(PTRACE_INTERRUPT, pid, 0, 0);
		if (waitpid(pid, &st, __WALL) != pid || !WIFSTOPPED(st)) { fail++; ptrace(PTRACE_DETACH, pid, 0, 0); continue; }
		struct user_fpregs_struct fp; static char xs[8192]; struct iovec iv = { xs, sizeof xs };
		int g1 = ptrace(PTRACE_GETFPREGS, pid, 0, &fp), g2 = ptrace(PTRACE_GETREGSET, pid, (void *)0x202, &iv);
		if (!g1 && !g2) ok++; else fail++;
		if (setback && !g1) ptrace(PTRACE_SETFPREGS, pid, 0, &fp);
		if (setback && !g2) ptrace(PTRACE_SETREGSET, pid, (void *)0x202, &iv);
		ptrace(PTRACE_DETACH, pid, 0, 0);
		usleep(300);
	}
	s->stop = 1; waitpid(pid, 0, 0);
	printf("tracer rounds ok %d failed %d; tracee iterations %llu, register mismatches %llu\n%s\n", ok, fail, (unsigned long long)s->iters, (unsigned long long)s->bad, s->bad ? "fpu_ptrace FAIL" : "fpu_ptrace ok");
	return s->bad ? 1 : 0;
}
