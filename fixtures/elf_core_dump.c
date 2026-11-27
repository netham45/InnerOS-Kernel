/* SPDX-License-Identifier: MIT */
/* Deliberate SIGSEGV for core_pattern/ELF-core debugger qualification. */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static const uint64_t fp_marker[2] __attribute__((aligned(16))) = {
	UINT64_C(0x0123456789abcdef), UINT64_C(0x0fedcba987654321)
};

__attribute__((noinline, noreturn)) static void crash_fixture(void)
{
	volatile struct {
		uint64_t magic;
		char text[24];
	} payload = {UINT64_C(0x66778899aabbccdd), "lkl-core-anonymous-data"};

	/* No calls between establishing the marker registers and the fault. */
	__asm__ volatile(
		"movq %[payload], %%r13\n\t"
		"movdqu %[fp], %%xmm0\n\t"
		"movabsq $0x1122334455667788, %%r12\n\t"
		"xorl %%eax, %%eax\n\t"
		".globl lkl_core_crash\n"
		"lkl_core_crash:\n\t"
		"movq $1, (%%rax)\n\t"
		:
		: [payload] "r" (&payload), [fp] "m" (fp_marker)
		: "rax", "r12", "r13", "xmm0", "memory");
	__builtin_unreachable();
}

int main(void)
{
	printf("CORE_DUMP_FIXTURE pid=%ld\n", (long)getpid());
	fflush(stdout);
	crash_fixture();
}
