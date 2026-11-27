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
#ifdef CONFIG_LKL_EXT_USER_QUARTET
#include <asm/ext_user_mm.h>
#include <asm/lkl_quartet.h>
#include <asm/lkl_quartet_place.h>
#endif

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

#ifdef CONFIG_LKL_EXT_USER_QUARTET
/*
 * Every placement of a managed mm takes whole 16 KiB granules (see lkl_quartet_reserve_len): the gap is granule-aligned, the mapping starts at the slot
 * its backing colour needs, and the unmapped head/tail slots of its granules cannot be taken by another placement (which also asks for whole granules).
 */
static unsigned long lkl_quartet_unmapped_area(unsigned long addr,
	unsigned long len, unsigned long pgoff, unsigned long flags,
	vm_flags_t vm_flags, bool topdown)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma, *prev;
	const unsigned long colour = (pgoff & ((LKL_QUARTET_SIZE >> PAGE_SHIFT) - 1)) << PAGE_SHIFT;
	const unsigned long reserve = lkl_quartet_reserve_len(len, pgoff & ((LKL_QUARTET_SIZE >> PAGE_SHIFT) - 1),
							      PAGE_SIZE, LKL_QUARTET_SIZE);
	struct vm_unmapped_area_info info = {
		.align_mask = LKL_QUARTET_SIZE - 1,
		.align_offset = 0,
	};
	unsigned long mmap_end = arch_get_mmap_end(addr, len, flags);

	if (len > mmap_end - mmap_min_addr || reserve < len || reserve > mmap_end - mmap_min_addr)
		return -ENOMEM;
	if (flags & MAP_FIXED)
		return addr;
	if (addr) {
		unsigned long gap;

		addr = PAGE_ALIGN(addr);
		addr += (colour - addr) & info.align_mask;
		gap = addr - colour;
		vma = find_vma_prev(mm, gap, &prev);
		if (mmap_end - reserve >= gap && gap >= mmap_min_addr &&
		    (!vma || gap + reserve <= vm_start_gap(vma)) &&
		    (!prev || gap >= vm_end_gap(prev)))
			return addr;
	}

	info.length = reserve;
	if ((flags & MAP_32BIT) && !current->thread.ia32_process) {
		info.low_limit = SZ_1G;
		if (current->flags & PF_RANDOMIZE)
			info.low_limit = randomize_page(info.low_limit, SZ_32M);
		info.high_limit = SZ_2G;
		addr = reserve > SZ_2G ? -ENOMEM : vm_unmapped_area(&info);
		return IS_ERR_VALUE(addr) ? addr : addr + colour;
	}
	if (!topdown) {
		info.low_limit = mm->mmap_base;
		info.high_limit = mmap_end;
		info.start_gap = vm_flags & VM_SHADOW_STACK ? PAGE_SIZE : 0;
		addr = vm_unmapped_area(&info);
		return IS_ERR_VALUE(addr) ? addr : addr + colour;
	}

	info.flags = VM_UNMAPPED_AREA_TOPDOWN;
	info.low_limit = PAGE_SIZE;
	info.high_limit = arch_get_mmap_base(addr, mm->mmap_base);
	info.start_gap = vm_flags & VM_SHADOW_STACK ? PAGE_SIZE : 0;
	addr = vm_unmapped_area(&info);
	if (offset_in_page(addr)) {
		info.flags = 0;
		info.low_limit = TASK_UNMAPPED_BASE;
		info.high_limit = mmap_end;
		addr = vm_unmapped_area(&info);
	}
	return IS_ERR_VALUE(addr) ? addr : addr + colour;
}
#endif

unsigned long arch_get_unmapped_area(struct file *file, unsigned long addr,
		unsigned long len, unsigned long pgoff, unsigned long flags,
		vm_flags_t vm_flags)
{
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	if (lkl_ext_user_mm_managed(current->mm))
		return lkl_quartet_unmapped_area(addr, len,
						 lkl_quartet_file_pgoff(file, pgoff),
						 flags, vm_flags, false);
#endif
	if (lkl_ext_user_active() && !current->thread.ia32_process &&
	    (flags & MAP_32BIT) && !(flags & MAP_FIXED))
		return lkl_get_unmapped_area32(addr, len, pgoff, vm_flags);
	return generic_get_unmapped_area(file, addr, len, pgoff, flags, vm_flags);
}

unsigned long arch_get_unmapped_area_topdown(struct file *file,
		unsigned long addr, unsigned long len, unsigned long pgoff,
		unsigned long flags, vm_flags_t vm_flags)
{
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	if (lkl_ext_user_mm_managed(current->mm))
		return lkl_quartet_unmapped_area(addr, len,
						 lkl_quartet_file_pgoff(file, pgoff),
						 flags, vm_flags, true);
#endif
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
