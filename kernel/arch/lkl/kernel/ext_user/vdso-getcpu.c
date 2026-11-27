// SPDX-License-Identifier: GPL-2.0-only
#include <linux/compiler.h>
#include <linux/getcpu.h>
#include <vdso/datapage.h>
#include <asm/vvar.h>

/*
 * The CPU a native thread runs on is the HOST's CPU (FreeBSD schedules it; asm/vcpu.h), which nothing in the vvar page can follow: ask the kernel.  The syscall is one of
 * the core's raw fast paths (it never enters Linux; about a syscall instruction's cost).
 */
notrace long __vdso_getcpu(unsigned int *cpu, unsigned int *node,
			   struct getcpu_cache *unused)
{
	long ret;

	asm volatile("syscall"
		     : "=a" (ret)
		     : "0" (309L), "D" (cpu), "S" (node), "d" (unused)
		     : "rcx", "r11", "memory");
	return ret;
}

long getcpu(unsigned int *cpu, unsigned int *node,
	    struct getcpu_cache *unused)
	__attribute__((weak, alias("__vdso_getcpu")));
