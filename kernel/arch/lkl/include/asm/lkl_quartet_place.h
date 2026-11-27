/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_QUARTET_PLACE_H
#define _ASM_LKL_QUARTET_PLACE_H

/*
 * Which page-cache colour the VA of a new mapping has to match.  A quartet slot
 * is a 4 KiB page of a 16 KiB granule whose backing pages are one aligned
 * physical block, so the VA slot (va >> 12) & 3 must equal the colour of the
 * page that backs it.  For a regular file (page cache, shmem/memfd) the backing
 * page index IS mmap's pgoff + (va - start) / 4 KiB: place by pgoff.  A device
 * node's mmap pgoff is only a lookup key (DRM hands out a fake GEM offset that
 * drm_gem_mmap() then rebases to 0 before the object's pages are faulted), so
 * the object-relative page k backs vma page k and the VA must start at colour 0.
 * Aligning those by the key put a virtio-gpu dumb buffer's page 0 at granule
 * slot 1 (pgoff colour 1): every granule was then a misaligned PFNMAP mix that
 * the rehome cannot repair (special PTEs) and Xorg died with SIGBUS (-EOPNOTSUPP).
 * Anonymous MAP_SHARED mappings are already placed at colour 0.
 */
static inline unsigned long lkl_quartet_place_pgoff(bool have_file, bool regular_file,
						    unsigned long pgoff)
{
	return have_file && regular_file ? pgoff : 0;
}

/*
 * The VA a placement has to reserve so that no other mapping can share a granule with it.  A granule that mixes a hostshm window page (a FreeBSD
 * shared-memory object; never copied or migrated) with RAM pages of another mapping cannot be one native owner: the projection lookup answers -ERANGE and
 * the access dies with SIGBUS (g24 m3be/m3bf: Qt/KWin wl_shm pools, a 4 KiB..12 KiB tail or head left free next to the pool was filled by the next small
 * anonymous mmap).  So every placement of a managed mm takes whole granules: the mapping starts at slot `colour` (pgoff & (slots - 1)) of its first granule
 * and the head slots before it and the tail slots after its end stay unmapped AND unusable, because every other placement is also whole-granule.  `colour`
 * is the slot index (0..slots-1) of the first page; the result is the length of the gap to ask the allocator for (a gap start is granule-aligned).
 */
static inline unsigned long lkl_quartet_reserve_len(unsigned long len, unsigned long colour_slot,
						    unsigned long page_size, unsigned long granule)
{
	return (colour_slot % (granule / page_size) * page_size + len + granule - 1) & ~(granule - 1);
}

#ifdef __KERNEL__
/*
 * The same rule for every check that equates a shared mapping's VA colour with its file offset (arch_get_unmapped_area, do_mmap's shared-alignment
 * test, mremap's move test): they must agree, or the placement result is rejected by the check (g23 m3av: `shared_unaligned_mmap`, the cursor dumb
 * buffer's mmap failed with -EINVAL, Xorg SIGSEGV).
 */
struct file;
static inline unsigned long lkl_quartet_file_pgoff(struct file *file, unsigned long pgoff)
{
	return lkl_quartet_place_pgoff(file, file && S_ISREG(file_inode(file)->i_mode), pgoff);
}
#endif

#endif /* _ASM_LKL_QUARTET_PLACE_H */
