// SPDX-License-Identifier: GPL-2.0
/* External-user x86-64 layout; ordinary LKL library-call mms stay unchanged. */
#include <linux/elf-randomize.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/personality.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/security.h>
#include <linux/sizes.h>

#include <asm/elf.h>
#include <asm/exec.h>
#include <asm/processor.h>

/*
 * MAP_32BIT is an allocation constraint, not a replacement for the process's
 * normal layout. Both layout directions use x86's randomized 1--2 GiB search
 * window; valid low hints are honored and MAP_FIXED ignores the constraint.
 */
static unsigned long lkl_get_unmapped_area32(unsigned long addr,
		unsigned long len, unsigned long pgoff, unsigned long vm_flags)
{
	struct vm_unmapped_area_info info = {};
	struct vm_area_struct *vma;

	if (len > SZ_2G)
		return -ENOMEM;
	if (addr) {
		addr = PAGE_ALIGN(addr);
		vma = find_vma(current->mm, addr);
		if (SZ_2G - len >= addr &&
		    (!vma || addr + len <= vm_start_gap(vma)))
			return addr;
	}
	info.low_limit = SZ_1G;
	if (current->flags & PF_RANDOMIZE)
		info.low_limit = randomize_page(info.low_limit, SZ_32M);
	info.high_limit = SZ_2G;
	info.length = len;
	info.align_offset = pgoff << PAGE_SHIFT;
	if (vm_flags & VM_SHADOW_STACK)
		info.start_gap = PAGE_SIZE;
	return vm_unmapped_area(&info);
}


unsigned long arch_get_unmapped_area(struct file *file, unsigned long addr,
		unsigned long len, unsigned long pgoff, unsigned long flags,
		vm_flags_t vm_flags)
{
	if (lkl_ext_user_active() && !current->thread.ia32_process &&
	    (flags & MAP_32BIT) && !(flags & MAP_FIXED))
		return lkl_get_unmapped_area32(addr, len, pgoff, vm_flags);
	return generic_get_unmapped_area(file, addr, len, pgoff, flags, vm_flags);
}

unsigned long arch_get_unmapped_area_topdown(struct file *file,
		unsigned long addr, unsigned long len, unsigned long pgoff,
		unsigned long flags, vm_flags_t vm_flags)
{
	if (lkl_ext_user_active() && !current->thread.ia32_process &&
	    (flags & MAP_32BIT) && !(flags & MAP_FIXED))
		return lkl_get_unmapped_area32(addr, len, pgoff, vm_flags);
	return generic_get_unmapped_area_topdown(file, addr, len, pgoff, flags,
					       vm_flags);
}

unsigned long arch_mmap_rnd(void)
{
	if (!lkl_ext_user_active() || !(current->flags & PF_RANDOMIZE))
		return 0;
	return (get_random_long() & ((1UL << (current->thread.ia32_process ?
		8 : mmap_rnd_bits)) - 1)) << PAGE_SHIFT;
}

void arch_pick_mmap_layout(struct mm_struct *mm, struct rlimit *rlim_stack)
{
	unsigned long rnd, gap, pad, gap_max;

	/* The library ABI passes host pointers and has an unbounded TASK_SIZE.
	 * Its historical bottom-up layout must never use a guest-derived base.
	 */
	if (!lkl_ext_user_active()) {
		mm->mmap_base = CONFIG_LKL_TASK_UNMAPPED_BASE;
		clear_bit(MMF_TOPDOWN, &mm->flags);
		return;
	}

	rnd = arch_mmap_rnd();
	if ((current->personality & ADDR_COMPAT_LAYOUT) || sysctl_legacy_va_layout) {
		mm->mmap_base = PAGE_ALIGN(TASK_SIZE / 3) + rnd;
		clear_bit(MMF_TOPDOWN, &mm->flags);
		return;
	}

	/* Same gap and overflow handling as arch/x86/mm/mmap.c. The existing
	 * external stack ceiling is deliberately below the native user limit.
	 * An unlimited stack clamps the gap; it does not select legacy layout.
	 */
	gap = rlim_stack->rlim_cur;
	pad = stack_guard_gap;
	if (current->flags & PF_RANDOMIZE)
		pad += STACK_RND_MASK << PAGE_SHIFT;
	if (gap + pad > gap)
		gap += pad;
	gap_max = LKL_EXT_USER_STACK_TOP / 6 * 5;
	if (gap < SZ_128M)
		gap = SZ_128M;
	else if (gap > gap_max)
		gap = gap_max;
	mm->mmap_base = PAGE_ALIGN(LKL_EXT_USER_STACK_TOP - gap - rnd);
	set_bit(MMF_TOPDOWN, &mm->flags);
}

unsigned long arch_align_stack(unsigned long sp)
{
	if (!lkl_ext_user_active())
		return sp;
	if (!(current->personality & ADDR_NO_RANDOMIZE) && randomize_va_space)
		sp -= get_random_u32_below(8192);
	return sp & ~0xfUL;
}

unsigned long arch_randomize_brk(struct mm_struct *mm)
{
	if (!lkl_ext_user_active())
		return mm->brk;
	return randomize_page(mm->brk, current->thread.ia32_process ? SZ_32M : SZ_1G);
}
