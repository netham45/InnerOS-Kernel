/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>

#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
struct mm_struct { int id; };
struct vm_area_struct { struct mm_struct *vm_mm; unsigned long vm_start, vm_end; };
struct task_struct { struct { struct vm_area_struct *fault_vma; } thread; };
static struct task_struct task, *current = &task;

static struct vm_area_struct tree_vma, held_vma;
static unsigned lookups;
static struct vm_area_struct *vma_lookup(struct mm_struct *mm, unsigned long address)
{
	lookups++;
	return mm == tree_vma.vm_mm && address >= tree_vma.vm_start && address < tree_vma.vm_end ? &tree_vma : NULL;
}

#include "vma_at_extract.h"

int main(void)
{
	struct mm_struct a = { 1 }, b = { 2 };

	tree_vma = (struct vm_area_struct){ &a, 0x10000, 0x20000 };
	held_vma = (struct vm_area_struct){ &a, 0x40000, 0x50000 };
	/* nothing held: the tree lookup, whatever the address */
	assert(lkl_kernel_vma_at(&a, 0x10000) == &tree_vma && lookups == 1);
	assert(lkl_kernel_vma_at(&a, 0x20000) == NULL && lookups == 2);
	assert(lkl_kernel_vma_at(&b, 0x10000) == NULL && lookups == 3);
	/* a VMA held under the per-VMA lock: it for its own addresses, NULL (and never the tree) for the rest */
	current->thread.fault_vma = &held_vma;
	lookups = 0;
	assert(lkl_kernel_vma_at(&a, 0x40000) == &held_vma);
	assert(lkl_kernel_vma_at(&a, 0x4ffff) == &held_vma);
	assert(lkl_kernel_vma_at(&a, 0x50000) == NULL);             /* one past the end */
	assert(lkl_kernel_vma_at(&a, 0x3ffff) == NULL);             /* one before the start */
	assert(lkl_kernel_vma_at(&a, 0x10000) == NULL);             /* inside a VMA of the tree, but not the held one: must not be walked */
	assert(lkl_kernel_vma_at(&b, 0x40000) == NULL);             /* another mm */
	assert(lookups == 0);
	current->thread.fault_vma = NULL;
	assert(lkl_kernel_vma_at(&a, 0x10000) == &tree_vma && lookups == 1);
	puts("vma_at: ok");
	return 0;
}
