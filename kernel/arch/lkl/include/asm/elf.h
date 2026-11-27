#ifndef _ASM_LKL_ELF_H
#define _ASM_LKL_ELF_H

#define elf_check_arch(x) ((x)->e_machine == EM_X86_64)
#define ELF_ARCH EM_X86_64
#define ELF_DATA ELFDATA2LSB
#define ARCH_HAS_SETUP_ADDITIONAL_PAGES
#define ARCH_DLINFO						\
do {								\
	if (current->mm->context.vdso)				\
		NEW_AUX_ENT(AT_SYSINFO_EHDR,			\
		    (elf_addr_t)(unsigned long)current->mm->context.vdso); \
} while (0)
#ifndef __ASSEMBLY__
struct linux_binprm;
int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp);
#endif

#ifdef CONFIG_COMPAT
struct pt_regs;
#define compat_elf_check_arch(x) ((x)->e_machine == EM_386)
#define COMPAT_ELF_PLATFORM "i686"
#define COMPAT_ELF_HWCAP 0L
#define COMPAT_ELF_ET_DYN_BASE (TASK_UNMAPPED_BASE + 0x1000000)
#define SET_PERSONALITY(ex) lkl_set_personality(false)
#define COMPAT_SET_PERSONALITY(ex) lkl_set_personality(true)
#define compat_start_thread lkl_compat_start_thread
void lkl_set_personality(bool compat);
void lkl_compat_start_thread(struct pt_regs *regs, unsigned long ip,
			     unsigned long sp);
unsigned long lkl_ia32_vsyscall(void);
#define COMPAT_ARCH_DLINFO					\
do {								\
	if (current->mm->context.vdso) {				\
		NEW_AUX_ENT(AT_SYSINFO, lkl_ia32_vsyscall());	\
		NEW_AUX_ENT(AT_SYSINFO_EHDR,			\
		    (elf_addr_t)(unsigned long)current->mm->context.vdso); \
	}							\
} while (0)
typedef u32 compat_elf_gregset_t[17];
typedef struct { u32 regs[27]; } compat_elf_fpregset_t;
#endif

#ifdef CONFIG_64BIT
#define ELF_CLASS ELFCLASS64
#else
#define ELF_CLASS ELFCLASS32
#endif

#ifdef CONFIG_MMU
#define ELF_EXEC_PAGESIZE 4096
#define ELF_PLATFORM "x86_64"
#define ELF_HWCAP 0L
/*
 * External-user PIE programs use the x86-64 two-thirds base; interpreter-less
 * ET_DYN loaders instead use the mmap layout. Never derive a guest address
 * from the library-call ABI's unbounded TASK_SIZE.
 */
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
#define ELF_ET_DYN_BASE (lkl_ext_user_active() ? \
		       LKL_EXT_USER_TASK_SIZE / 3 * 2 : STACK_TOP / 3 * 2)
#define STACK_RND_MASK (lkl_ext_user_active() && !current->thread.ia32_process ? 0x3fffffUL : 0x7ffUL)
#else
#define ELF_ET_DYN_BASE (STACK_TOP / 3 * 2)
#endif
#endif // CONFIG_MMU

#if defined(CONFIG_LKL_HOST_FREEBSD_KERNEL) && defined(CONFIG_MMU)
#define CORE_DUMP_USE_REGSET
#ifndef __ASSEMBLY__
#include <asm/user.h>
typedef unsigned long elf_greg_t;
#define ELF_NGREG (sizeof(struct user_regs_struct) / sizeof(elf_greg_t))
typedef elf_greg_t elf_gregset_t[ELF_NGREG];
typedef struct user_i387_struct elf_fpregset_t;
/* The regset view supplies full task-specific notes. Keep the generic
 * pt_regs helper valid too, with Linux-visible (not native BSD) selectors.
 */
#define ELF_CORE_COPY_REGS(pr_reg, regs)					\
do {									\
	__builtin_memcpy((pr_reg), (regs), sizeof(*(regs)));		\
	(pr_reg)[21] = current->thread.fs_base;				\
	(pr_reg)[22] = current->thread.gs_base;				\
	(pr_reg)[23] = 0;						\
	(pr_reg)[24] = 0;						\
	(pr_reg)[25] = current->thread.fs_sel;				\
	(pr_reg)[26] = current->thread.gs_sel;				\
} while (0);
#endif
#else
#define elf_gregset_t long
#define elf_fpregset_t double
#endif
#endif /* _ASM_LKL_ELF_H */

