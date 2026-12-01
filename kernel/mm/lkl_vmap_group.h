/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host-granule vmap() planning (mm/vmalloc.c, tests/ps5_vmap_group_host.py).
 *
 * On a host whose native mapping container is larger than PAGE_SIZE (the PS5: 16 KiB) a hosted alias publishes whole containers, so vmap() of an
 * array of `count` pages needs `total` = count rounded up to whole containers, a container-aligned area, and the physical neighbours of the last
 * container's first page to complete it (the pages beyond `count` are RAM that the mapping never touches).
 */
#ifndef LKL_VMAP_GROUP_H
#define LKL_VMAP_GROUP_H

/* Pages in the area: `count` rounded up to a multiple of `group` (pages per native container). */
static inline unsigned int lkl_vmap_total(unsigned int count, unsigned int group)
{
	return (count + group - 1) / group * group;
}

/* PFN of padding slot i (count <= i < total): the neighbours of the last container's first page, `head_pfn` = pfn of pages[total - group]. */
static inline unsigned long lkl_vmap_pad_pfn(unsigned long head_pfn, unsigned int total, unsigned int group, unsigned int i)
{
	return head_pfn + (i - (total - group));
}

/* A single page, or a physically contiguous run starting inside a native
 * container, can use LKL's existing RAM direct map instead of an impossible
 * hosted alias. The caller must also check all PFNs and mapping protection. */
static inline int lkl_vmap_direct_candidate(unsigned long first_pfn,
					    unsigned int count, unsigned int group)
{
	return count == 1 || first_pfn % group != 0;
}

#endif
