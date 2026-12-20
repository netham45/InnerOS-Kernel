/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_LKL_NOFAULT_H
#define _ASM_LKL_NOFAULT_H

/*
 * Which kernel addresses copy_from_kernel_nofault() / strncpy_from_kernel_nofault() may touch (shared by arch/lkl/kernel/stacktrace.c and the host test
 * tests/core_nofault_host.c; no kernel headers needed).
 *
 * The "nofault" accessors rely on an exception-table fixup to turn a bad load into -EFAULT.  This port has none: __get_kernel_nofault() (asm/uaccess.h) is a plain
 * load, and a fault in kernel code is a host page fault that the core treats as the death of the guest ("core: FAULT trap=c ... cr2=8", then core-state dead_reason=3
 * and the whole session halts).  The speculative readers that dump a task of unknown state hit exactly that: print_worker_info() (sched_show_task) reads
 * &worker->current_pwq->wq with current_pwq == NULL while a kworker is between work items, i.e. address offsetof(struct pool_workqueue, wq) == 8.
 *
 * Upstream's hook for this is copy_from_kernel_nofault_allowed(): x86 refuses everything below TASK_SIZE_MAX.  Here a kernel address is never inside the first
 * 64 KiB (the null-pointer guard, the same floor as mmap_min_addr), and a range that wraps is not an address at all.  Both are answered -ERANGE, which every
 * caller treats as "unreadable".
 */
#define LKL_NOFAULT_FLOOR	0x10000ul

static inline int lkl_nofault_addr_ok(unsigned long addr, unsigned long size)
{
	return addr >= LKL_NOFAULT_FLOOR && addr + size >= addr;
}

#endif /* _ASM_LKL_NOFAULT_H */
