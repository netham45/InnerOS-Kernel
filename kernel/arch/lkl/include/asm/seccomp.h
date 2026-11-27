/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SECCOMP_H
#define _ASM_LKL_SECCOMP_H

/* Strict mode is defined by the native x86-64 syscall ABI, not asm-generic. */
#define __NR_seccomp_read		0
#define __NR_seccomp_write		1
#define __NR_seccomp_sigreturn		15
#define __NR_seccomp_exit		60

#ifdef CONFIG_COMPAT
static inline const int *get_compat_mode1_syscalls(void)
{
	static const int allowed[] = { 3, 4, 1, 119, 0 }; /* read/write/exit/sigreturn */
	return allowed;
}
#endif

#endif /* _ASM_LKL_SECCOMP_H */
