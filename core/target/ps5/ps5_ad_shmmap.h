/*
 * ps5_ad_shmmap.h - adapters for the core's shm_map / shm_unmap imports on the Sony 10.60 kernel (package shmmap).
 * Evidence for every constant: docs/ps5_ad/shmmap.md (instruction offsets of kernel_1060.bin, raw image offsets relative to the kernel TEXT base).
 *
 * The image has NO shm_map / shm_unmap (docs/ps5_ad/shmkq.md "shm_map"), and the FreeBSD 11.0 algorithm (vm_map_find into kernel_map + vm_map_wire) needs primitives that are
 * not located (kernel_map, vm_object_reference/deallocate, vm_map_lookup).  This package builds the same CONTRACT from the object-page route that Sony's own code uses twice:
 * `uiomove_object` (0x818000: how a shared-memory page is grabbed, paged in or zero-filled) and `vm_thread_new` / `vm_thread_dispose` (0x560900 / 0x560a10: kva_alloc + a
 * guard page + wired grabbed pages + pmap_qenter, torn down by pmap_qremove + unwire + kva_free).
 *
 *   shm_map(fp, size, offset, &mem):  fp must be a DTYPE_SHM file; [offset, offset+size) must lie inside shm_size (EINVAL); shm_kmappings++ under the object lock (the shrink of
 *   shm_dotruncate then answers EBUSY: dis 0x818563); every 16 KiB page of the range is grabbed from the shmfd's object, filled (swap-in or zero fill), dirtied, WIRED and mapped
 *   at a kva_alloc window with pmap_qenter.  There is no object reference: the caller's file reference pins the shmfd and the shmfd owns the object, and shm_unmap needs that
 *   file anyway (the core holds it across the mapping in window.c, dev_gpu_scanout.c, dev_gpu_wl.c).
 *   shm_unmap(fp, mem, size): EINVAL unless (shmfd, mem, size) is exactly one live shm_map entry (a part of one, another object's file, a non-shm file, a second unmap); then
 *   pmap_qremove, unwire every page (back on the inactive queue), shm_kmappings--, kva_free.  Each window is followed by one unmapped 16 KiB guard (as vm_thread_new's), so two
 *   mappings are never adjacent: nothing FreeBSD's kernel_map entry merging would join.
 *
 * Request shapes the Sony kernel cannot express are REFUSED (the import's failure errno, ONE lkl_printf ring line, nothing mapped): an offset that is not a multiple of 16 KiB,
 * a full mapping table, an object pager whose function pointer is outside its CFI thunk table, a failed page-in.  Raw entries are reached through `struct ps5_shmmap_raw`
 * (bound to text base + raw offset by ps5_ad_shmmap_bind(), to mocks by tests/ps5_ad_shmmap_host.c).
 */
#ifndef PS5_AD_SHMMAP_H
#define PS5_AD_SHMMAP_H

#include "ps5_abi.h"

struct lkl_kimports;

/* Raw 10.60 entries (raw image offsets; the proof of each is in docs/ps5_ad/shmmap.md). */
/* data (also raw image offsets, `data` == `text`) */

struct ps5_shmmap_raw {
    void (*rw_wlock)(void *lock, const char *file, int line);
    void (*rw_wunlock)(void *lock, const char *file, int line);
    void (*mtx_lock)(void *word, int opts, const char *file, int line);
    void (*mtx_unlock)(void *word, int opts, const char *file, int line);
    void *(*page_lookup)(void *obj, ps5_u64 pindex);
    void *(*page_grab)(void *obj, ps5_u64 pindex, int allocflags);
    void (*page_wire)(void *m);
    int (*page_unwire)(void *m, int queue);
    void (*page_free)(void *m);
    void (*page_xunbusy)(void *m);
    void (*page_zero_invalid)(void *m, int setvalid);
    int (*pager_getpages)(void *obj, void **ma, int count, void *rbehind, void *rahead);
    ps5_u64 (*kva_alloc)(ps5_u64 size);
    void (*kva_free)(ps5_u64 va, ps5_u64 size);
    void (*qenter)(ps5_u64 va, void **groups, int count);
    void (*qremove)(ps5_u64 va, int count);
    ps5_u64 (*pmap_kextract)(ps5_u64 va);
    ps5_u64 pager_ops;                  /* address of the pager table */
    ps5_u64 page_locks;                 /* address of the page lock array */
    ps5_u64 cfi_haspage_lo;
    ps5_u64 cfi_unswapped_lo;
    ps5_u32 cfi_haspage_n;
    ps5_u32 cfi_unswapped_n;
};

/* Fills the raw table from text (+ data) + raw offsets and installs it. */
void ps5_ad_shmmap_bind(const struct ps5_bases *b);
/* Tests bind mocks here. */
void ps5_ad_shmmap_bind_raw(const struct ps5_shmmap_raw *raw);
/* The table currently bound (tests check ps5_ad_shmmap_bind() against text + raw offsets). */
void ps5_ad_shmmap_raw_get(struct ps5_shmmap_raw *out);
/* Stores shm_map / shm_unmap / pmap_kextract into the kimports table. */
void ps5_ad_shmmap_install(struct lkl_kimports *imp);

/* kimports-shaped adapters (lkl_kimports.h signatures; lki_ptr = void *, lki_ulong = unsigned long, lkl_s64 = long long). */
int ps5_ki_shm_map(void *fp, unsigned long size, long long offset, void **memp);
int ps5_ki_shm_map_nowait(void *fp, unsigned long size, long long offset, void **memp);
int ps5_ki_shm_unmap(void *fp, void *mem, unsigned long size);
ps5_u64 ps5_ki_pmap_kextract(ps5_u64 va);

#define PS5_SHMMAP_EIO     5
#define PS5_SHMMAP_ENOMEM  12
#define PS5_SHMMAP_EINVAL  22
#define PS5_SHMMAP_EAGAIN  35
#define PS5_SHMMAP_MAX     16384u       /* live mappings (one table entry each; = LKL_WIN_MAX, the window table: every chunk of a hostshm memfd is one entry); a full table answers ENOMEM.  4096 filled once in g24 m3bm (684 refusals) */

/* Counters (diagnostics; read by the host test). */
struct ps5_shmmap_stats {
    ps5_u32 maps;               /* shm_map calls that succeeded */
    ps5_u32 unmaps;             /* shm_unmap calls that succeeded */
    ps5_u32 refused;            /* ring lines written */
    ps5_u32 live;               /* mappings in the table */
    ps5_u32 pagein;             /* pages filled by the pager */
    ps5_u32 zerofill;           /* pages zero-filled (no backing store) */
    ps5_u32 lost_pages;         /* shm_unmap found no page where a wired one had to be (never expected) */
};
void ps5_ad_shmmap_stats(struct ps5_shmmap_stats *out);

#endif
