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
 * The gap the preferred quartet-coloured placement asks the allocator for.
 * Reserving head and tail keeps unrelated mappings out of one native granule,
 * so ordinary accesses take the contiguous-owner fast path. Linux still
 * permits fixed shared mappings at arbitrary page-aligned addresses: if two
 * mappings occupy one granule, MAP_SLOTS projects their actual frames without
 * moving or copying either page. `colour_slot` is the first page's slot.
 */
static inline unsigned long lkl_quartet_reserve_len(unsigned long len, unsigned long colour_slot,
						    unsigned long page_size, unsigned long granule)
{
	return (colour_slot % (granule / page_size) * page_size + len + granule - 1) & ~(granule - 1);
}

#ifdef __KERNEL__
/* Match the file offset to the preferred VA colour for non-fixed mappings.
 * A fixed mapping need not be congruent: MAP_SLOTS handles its PTEs. */
struct file;
static inline unsigned long lkl_quartet_file_pgoff(struct file *file, unsigned long pgoff)
{
	return lkl_quartet_place_pgoff(file, file && S_ISREG(file_inode(file)->i_mode), pgoff);
}
#endif

#endif /* _ASM_LKL_QUARTET_PLACE_H */
