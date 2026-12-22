/*
 * ext_user_if.h - the kernel (lkl.o) entry points core/vec calls.  Signatures are the CURRENT
 * kernel/arch/lkl/include/asm/ext_user.h ones; see local://ext-user-kernel-interface.md for the exact
 * semantics and for what the ext_user adaptation must add.  `task` is struct lkl_external_task *.
 */
#ifndef LKL_VEC_EXT_USER_IF_H
#define LKL_VEC_EXT_USER_IF_H

#include "lkl_vec.h"

/* enum lkl_ext_user_action */
#define LKL_EXT_USER_RESUME              0
#define LKL_EXT_USER_EXIT                1
#define LKL_EXT_USER_EXEC_IMAGE_READY    2
#define LKL_EXT_USER_NEW_THREAD          3
#define LKL_EXT_USER_FORK_CHILD          4

long lkl_ext_user_syscall(void *task, struct lkl_vec_regs *regs);
long lkl_ext_user_resume(void *task, struct lkl_vec_regs *regs);
unsigned long lkl_ext_user_vdso32_entry(void *task, unsigned int *cs32);
#define LKL_SCLAT_OUT 8                                           /* out[0..5] step stamps, [6] ns the task itself ran Linux code in the entry (0 = unknown), [7] 1 = the microbenchmark thread (comm "sclat"); mirror of asm/cpu_acct.h */
int  lkl_external_task_phase(void *task, lkl_u64 *since);             /* lease-free entry phase: 1 lkl_cpu_get, 2 bind, 3 body, 4 not in an entry (ps5: ept stuck) */
int  lkl_external_task_sclat_get(void *task, lkl_u64 *out);           /* the last syscall entry of a task while profiling bit 3 is on (once; 0 = none): the per-syscall held time and the sclat per-stage recorder */
int  lkl_external_task_acct_stamps(void *task, void *out);        /* enter/acquired/released TSC of the task's last entry (lease-free read) */
void lkl_external_task_note_user_ns(void *task, lkl_u64 ns, unsigned int cpu); /* native user time and sampled host CPU */
unsigned int lkl_external_task_vcpu(void *task);                  /* lease-free: the virtual CPU the task last ran Linux on */
int  lkl_ext_user_vfork_wait(void *parent);                   /* 0, -EINVAL (nothing pending), -EINTR (fatal signal) */
long lkl_ext_user_fault(void *task, int signal, int code, lkl_u64 address, lkl_u32 trap_number,
                        lkl_u32 error_code, struct lkl_vec_regs *regs);
long lkl_ext_user_page_fault(void *task, lkl_u64 address, lkl_u32 error_code, struct lkl_vec_regs *regs);

/* Segment emulation (struct lkl_ext_user_segemu, kernel/arch/lkl/include/asm/ext_user.h): the core decoded one faulting instruction, Linux completes it for its own selector
 * numbers 0x23 / 0x63 or declines (LKL_EXT_USER_SEGEMU_DECLINED, nothing changed). */
long lkl_ext_user_segemu(void *task, const struct lkl_vec_segemu *rq, struct lkl_vec_regs *regs);
/* Linux's SLDT dummy is 0x50 only when this mm has an LDT. */
int lkl_ext_user_umip_ldt(void *task);
/* Entry ABI transport tag; never reachable from an ordinary x86-64 syscall. */
#define LKL_NR_PRIVATE_BASE 0x10000ull
#define LKL_NR_IA32_TAG     0x100000000ull

/* struct lkl_external_siginfo (external_tasks.h): natural 8-byte alignment, address at offset 32, size 40. */
struct lkl_vec_siginfo {
    lkl_s32 signo, error, code;
    lkl_u32 pid, uid;
    lkl_s32 status, value;
    lkl_u64 address;
};
_Static_assert(__builtin_offsetof(struct lkl_vec_siginfo, address) == 32 && sizeof(struct lkl_vec_siginfo) == 40,
               "lkl_external_siginfo layout");
/* 0 or -Linux errno.  Existing kernel entry; targets the tgid under CONFIG_LKL_HOST_FREEBSD_KERNEL. */
int lkl_external_task_queue_signal(void *task, const struct lkl_vec_siginfo *info);

#endif
