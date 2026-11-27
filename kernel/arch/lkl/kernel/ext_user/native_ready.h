/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LKL_EXT_USER_NATIVE_READY_H
#define LKL_EXT_USER_NATIVE_READY_H

/* Only scalar permission/state tests: the caller owns the mmap lock and PTL.
 * NEWPAGE/NEWPROT describe pending native bookkeeping, not Linux permissions;
 * the unchanged projection path must still drain that bookkeeping. With THP,
 * PSE identifies a PMD leaf and NX denies instruction access in either a PTE
 * or a PMD; neither bit changes the writable/dirty test.
 */
static inline bool lkl_ext_user_native_ready_bits(unsigned long bits,
	unsigned long vm_flags, unsigned int error_code)
{
	const unsigned long known = _PAGE_PRESENT | _PAGE_NEWPAGE |
		_PAGE_NEWPROT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY
#ifdef CONFIG_LKL_EXT_USER_THP
		| _PAGE_PSE | _PAGE_NX
#endif
		;
	const unsigned long required = _PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED;
	const unsigned long excluded = VM_SPECIAL | VM_HUGETLB | VM_UFFD_MISSING |
		VM_UFFD_WP | VM_UFFD_MINOR | VM_LOCKED | VM_LOCKONFAULT | VM_SYNC |
		VM_ARCH_1;
	const unsigned int allowed = LKL_EXT_USER_PF_PRESENT |
		LKL_EXT_USER_PF_WRITE | LKL_EXT_USER_PF_USER |
		LKL_EXT_USER_PF_INSTRUCTION;

	if ((error_code & ~allowed) || !(error_code & LKL_EXT_USER_PF_USER) ||
	    (vm_flags & excluded) || (bits & ~known) ||
	    (bits & required) != required)
		return false;
	if (error_code & LKL_EXT_USER_PF_WRITE) {
		/* A writable VMA does not grant a write through a COW PTE. */
		if ((error_code & LKL_EXT_USER_PF_INSTRUCTION) ||
		    !(vm_flags & VM_WRITE) ||
		    (bits & (_PAGE_RW | _PAGE_DIRTY)) != (_PAGE_RW | _PAGE_DIRTY))
			return false;
	} else if (error_code & LKL_EXT_USER_PF_INSTRUCTION) {
		if (!(vm_flags & VM_EXEC))
			return false;
#ifdef CONFIG_LKL_EXT_USER_THP
		if (bits & _PAGE_NX)
			return false;
#endif
	} else if (!(vm_flags & (VM_READ | VM_WRITE | VM_EXEC))) {	/* x86: any accessible page is readable (a PROT_WRITE-only VMA included) */
		return false;
	}
	return true;
}

#endif
