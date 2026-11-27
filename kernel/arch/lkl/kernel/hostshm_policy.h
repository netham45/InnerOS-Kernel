/* SPDX-License-Identifier: GPL-2.0 */
/*
 * hostshm_policy.h - which mappings of a hostshm file are exec-capable (pure: host-tested by tests/hostshm_policy_host.c).  The includer provides VM_READ, VM_WRITE, VM_EXEC,
 * VM_SHARED, VM_MAYWRITE, EPERM and bool.
 *
 * A mapping OF the object (shared, an import, a read-only private view, a private range that already has content) is never executable: the object is writable by a FreeBSD server.
 * The anonymous private mapping hostshm_mmap makes of an untouched memfd range is NOT a mapping of the object: ordinary anonymous pages in guest RAM that never reach the FreeBSD
 * object, so it keeps stock Linux's exec semantics (mprotect(PROT_EXEC) allowed): Qt 5's QML JIT maps its JS stack / code pages as memfd_create + mmap(MAP_PRIVATE, RW or NONE) and
 * later mprotect()s them executable (console: `mprotect failed in ExecutableAllocator::makeExecutable: Permission denied` came from VM_MAYEXEC being cleared here).
 */
#ifndef LKL_HOSTSHM_POLICY_H
#define LKL_HOSTSHM_POLICY_H

/* A private mapping that can be (or become) writable of a memfd range nobody has touched is served as anonymous memory (the object's content there is zero, like the anonymous pages). */
static inline bool hostshm_private_anon(unsigned long vm_flags, bool memfd, bool untouched)
{
	return !(vm_flags & VM_SHARED) && (vm_flags & VM_MAYWRITE) && (vm_flags & (VM_WRITE | VM_READ)) != VM_READ && memfd && untouched;
}

/* 0, or -EPERM: PROT_EXEC at mmap time is refused for every mapping of the object, allowed for the anonymous private one. */
static inline int hostshm_exec_check(unsigned long vm_flags, bool private_anon)
{
	return ((vm_flags & VM_EXEC) && !private_anon) ? -EPERM : 0;
}

#endif
