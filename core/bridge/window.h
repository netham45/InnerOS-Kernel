/*
 * window.h - the shared-memory window of the socket bridge (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.7).
 *
 * A window SLOT is one FreeBSD shared-memory (SHM) object that a FreeBSD-side server sent over a bridged connection, mapped once into
 * kernel_map by FreeBSD's own shm_map() (wired; the object cannot shrink while mapped).  The kernel address of that mapping IS the "physical"
 * address Linux uses for the slot's pages (LKL physical == kernel virtual), so a Linux file over the slot installs PFNs
 * kva >> 12 + page into VM_PFNMAP mappings and the projection (mm_proj.c) resolves any offset beyond LKL RAM through lkl_win_page().
 * A slot may instead be resolved at an explicit Linux-visible address range (lkl_win_import_fd_at: the virtio-gpu host-visible region, whose guest-physical
 * addresses Linux's driver chooses itself); the kernel address is then only where the core reads the object, never what Linux sees.
 *
 * Lifetime (Linux owns it): the bridge creates a slot when it receives a descriptor, Linux makes a file over it and releases the slot when the
 * file dies, after zapping every Linux mapping (unmap_mapping_range -> synchronous native unmap).  A slot that Linux revoked is not
 * resolvable any more: a late MAP is refused and the task gets SIGBUS.  Nothing here parses what the object holds.
 *
 * OBJECTS (memfd side): the core can also CREATE an anonymous FreeBSD shared-memory object for a Linux memfd (shm_create), grow it (kern_ftruncate; never
 * shrunk) and map 64 KiB chunks of it on first touch (shm_map with an offset), so a sparse memfd wires only what is touched.  Each mapped chunk is an
 * ordinary slot that names its object.  An object is exportable over the bridge exactly like a slot.  Linux releases every chunk slot before the object;
 * the object's file reference is dropped when the object is released AND its last chunk is gone.
 * FreeBSD merges the kernel_map entries of chunks that are adjacent in both KVA and object offset, and shm_unmap() releases a whole entry only (EINVAL for a part of
 * one).  A released chunk is therefore DEAD but stays mapped (and counted live) until the unmap succeeds: alone, or together with its whole adjacent chain once every
 * chunk of the chain is dead (the last release of the chain flushes it, peeling shorter prefixes when the entries span only part of it).  Dead slots do not resolve
 * and cannot be released again; lkl_win_drain retries whatever is still pending; a slot that is refused even alone is counted in lkl_win_stats.unmap_stuck.
 *
 * Imports: shm_map, shm_unmap, pmap_kextract, shm_file_info (optional; without them every import fails with ENOSYS); objects add shm_create and
 * kern_ftruncate.
 */
#ifndef LKL_WINDOW_H
#define LKL_WINDOW_H

#include "lkl_core_abi.h"
#include "lkl_target.h"

#define LKL_WIN_MAX 16384u               /* mapped regions: imports and memfd chunks */
#define LKL_WIN_OBJ_MAX 2048u             /* memfd objects */
#define LKL_WIN_CHUNK 65536ull           /* memfd mapping granule */
#define LKL_WIN_OBJ_ID (1ull << 32)      /* set in an object handle, clear in a slot handle */
#define LKL_WIN_F_RO 1u                 /* the native file had no FWRITE: Linux must not map it writable */

struct lkl_win_info {
    lkl_u64 id;                         /* slot handle: generation << 16 | (index + 1) */
    lkl_u64 kva;                        /* kernel address of the object's first byte (page aligned) */
    lkl_u64 len;                        /* object size in bytes, rounded up to 4 KiB */
    lkl_u32 flags;                      /* LKL_WIN_F_* */
    lkl_u32 pad;
    lkl_u64 wbase;                      /* the address LINUX sees for the first byte (page aligned): = kva unless the slot was imported with lkl_win_import_fd_at() */
};

struct lkl_win_stats {
    lkl_u64 imported, released, refused;        /* objects mapped / unmapped / refused (not shm, too big, no slot) */
    lkl_u64 resolves, resolve_fail;             /* mm_proj lookups */
    lkl_u64 bytes_live;
    lkl_u32 slots_live;
    lkl_u64 objs_created, objs_released, obj_grows, obj_chunks;
    lkl_u32 objs_live;
    lkl_u64 unmap_stuck;                        /* shm_unmap refused a slot that must be unmappable on its own: the slot stays pending (wired) */
    lkl_u64 obj_bytes;                          /* of bytes_live, the chunks of memfd objects (the rest are imports) */
    lkl_u64 short_maps;                         /* chunk maps answered EAGAIN: the host had no page */
};

#if LKL_MM_DIAG
#define LKL_WIN_REFUSE_REASONS 13u
#define LKL_WIN_REFUSE_CALLERS 8u
struct lkl_win_refuse_sample {
    unsigned long caller;
    int err, fd;
};
struct lkl_win_refuse_diag {
    lkl_u64 reasons[LKL_WIN_REFUSE_REASONS];
    struct {
        unsigned long caller;
        lkl_u64 count;
    } callers[LKL_WIN_REFUSE_CALLERS];
    struct lkl_win_refuse_sample first[LKL_WIN_REFUSE_REASONS][2];
    lkl_u64 caller_overflow;
};
void lkl_win_refuse_diag_snapshot(struct lkl_win_refuse_diag *out);
#endif

/* BOOT/teardown.  fini returns LKL_EBUSY while a slot is live (its Linux file still exists). */
/* The wired-byte cap over all slots defaults to 1 GiB each time the window comes up; lkl_win_budget_raise lifts it to `bytes` (never lowers it; at most 8 GiB).  BOOT (core/entry/boot.c) calls it with the
 * virtio-gpu region size after the device was added: an operator who asks for a bigger host-visible region asks for that much wired FreeBSD shared memory. */
void lkl_win_budget_raise(lkl_u64 bytes);
int lkl_win_init(void);
int lkl_win_fini(void);
/* Take the descriptor `kfd` (in the CALLING kthread's process table; the caller keeps and closes its descriptor): shm_map the whole object and
 * record a slot.  0 or a FreeBSD errno (EINVAL: not an SHM object or empty; EFBIG: larger than the per-object cap; ENOSPC: no slot; ENOSYS: no imports).
 * The slot's Linux-visible address is its kva (wbase == kva). */
int lkl_win_import_fd(int kfd, struct lkl_win_info *out);
/* As lkl_win_import_fd, but the slot is resolved at the Linux-visible address range [wbase, wbase + wlen) instead of its kva (the virtio-gpu host-visible
 * region: Linux's driver picks the guest-physical address itself and maps it with io_remap_pfn_range, so the address Linux uses is not the kernel mapping's).
 * wbase and wlen are page aligned, wlen != 0 and at most the object's size rounded up to 4 KiB (a window over the first wlen bytes only), wbase + wlen must not
 * wrap.  EINVAL for a bad range or a bigger-than-object window; EEXIST when the range overlaps the Linux-visible range of ANY other slot (imports and memfd
 * chunks included; nothing stays mapped); the other errors as lkl_win_import_fd.  Everything else (release, revoke, stats, the R-4 order, the byte budget)
 * is unchanged: the slot owns the whole object mapping, only the address Linux resolves is different. */
int lkl_win_import_fd_at(int kfd, lkl_u64 wbase, lkl_u64 wlen, struct lkl_win_info *out);
#if LKL_TARGET_DMEM_POOL
/* A slot over PHYSICAL RUNS of a direct-memory pool the controller exported (LKL_CTL_DMEMPOOL): [poff, poff + wlen) of pool `pool`, resolved at the Linux-visible range [wbase, wbase + wlen) (4 KiB aligned;
 * `poff` and `wbase` 16 KiB aligned like every projector owner).  Nothing is mapped or wired and no descriptor exists: out->kva = 0, out->len = wlen, out->flags = 0 (writable), lkl_win_pa() answers run PA + offset,
 * lkl_win_page()/lkl_win_kva() fail ENODEV, lkl_win_export() ENOENT.  The slot holds a reference on the pool (RELEASE of the pool is EBUSY meanwhile); lkl_win_release()/lkl_win_drain() give it back.
 * Errors: EINVAL (alignment, range, pool unknown/stale, not the bound controller), EEXIST (the range overlaps another slot), ENOSPC (no free slot). */
int lkl_win_import_pool_at(lkl_u64 pool, lkl_u64 poff, lkl_u64 wbase, lkl_u64 wlen, struct lkl_win_info *out);
/* How many slots (live, or revoked and not yet unmapped) map any byte of [off, off + len) of pool `pool` (LKL_DMEMPOOL_BUSY): 0 = the owner may recycle that range.  Scans the table under the window lock. */
lkl_u32 lkl_win_pool_busy(lkl_u64 pool, lkl_u64 off, lkl_u64 len);
/* The target's pool table (core/target/ps5/ps5_ram.c; tests provide their own): reference the slice, give the reference back, resolve a pool offset to a physical address.  Positive errno / 0. */
int lkl_target_dmem_pool_ref(lkl_u64 handle, lkl_u64 off, lkl_u64 len);
void lkl_target_dmem_pool_unref(lkl_u64 handle);
int lkl_target_dmem_pool_pa(lkl_u64 handle, lkl_u64 off, lkl_u64 *pa);
#endif
/* Unmap the object and free the slot.  Linux must have removed every mapping first.  Idempotent for stale handles (returns ENOENT). */
int lkl_win_release(lkl_u64 id);
/* SEND side (slot or object handle): install the native file into the CALLING kthread's descriptor table (the caller sends it and closes the descriptor). */
int lkl_win_export(lkl_u64 id, int *kfd);
/* SEND side of LKL_BRIDGE_RIGHT_GPU (S2; core/dev/dev_gpu.c, declared there too): the same for the shared-memory object behind the live host-3D blob with virtio resource id `res_id`.
 * 0, or an errno-style code (ENOENT: no such blob, ENOSYS: no GPU device / no exporter). */
int lkl_gpu_blob_export(lkl_u32 res_id, int *kfd);
/* Teardown only (Linux is gone): release every live slot. */
void lkl_win_drain(void);
/* Revoke only: the slot stays mapped (Linux files still hold it) but lkl_win_page() refuses it from now on. */
int lkl_win_revoke(lkl_u64 id);
/* Memfd objects.  create: a new empty anonymous object (ENOSYS without the imports; ENOSPC when the table is full).  resize: grow the FreeBSD object to
 * at least `size` bytes (a smaller or equal request succeeds without doing anything: objects never shrink; ENOMEM/EFBIG/EINVAL from FreeBSD).  map: shm_map
 * [off, off+len) (page aligned, inside the object's grown size, at most one chunk) into a slot (ENOSPC over the byte budget or with no slot).  release: the
 * object handle is dead for new maps; its file reference is dropped with the last chunk.  A slot handle is released with lkl_win_release.  create and resize allocate and may
 * sleep (the bridge runs them on its thread); map never sleeps for host memory (on the PS5: ps5_ki_shm_map_nowait): EAGAIN (35) when there is no page. */
int lkl_win_obj_create(lkl_u64 *id);
int lkl_win_obj_resize(lkl_u64 id, lkl_u64 size);
int lkl_win_obj_map(lkl_u64 id, lkl_u64 off, lkl_u64 len, struct lkl_win_info *out);
int lkl_win_obj_release(lkl_u64 id);
/* mm_proj MAP: the vm_page behind the LINUX-VISIBLE address `addr` (page aligned; wbase + n pages of a LIVE slot; = kva + n pages for the slots that were not
 * imported with an explicit wbase, whose kernel address is the address Linux sees) -- the page is PHYS_TO_VM_PAGE(pmap_kextract(kva + (addr - wbase))); `prot` = the
 * access Linux asks for.  0, or a Linux-style negative errno (-ENODEV unknown/retired/revoked slot, -EACCES write to a read-only object or any execute).  The
 * page is NOT referenced: shm_map wired it, and FreeBSD removes every pmap mapping of a page it frees. */
int lkl_win_page(lkl_u64 addr, lkl_u32 prot, void **page);
/* The same lookup, for a target whose projector maps by PHYSICAL address (the PS5): the physical address of the page behind `addr` (= pmap_kextract(kva + (addr - wbase))), with the
 * same checks and the same lifetime as lkl_win_page(); 0, or a negative errno. */
int lkl_win_pa(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);
int lkl_win_is_phys(lkl_u64 addr);          /* 1 = `addr` is in the host-physical alias of /proc/host/phys (core/entry/host_ctl.c): lkl_win_page / lkl_win_pa resolve it through lkl_win_phys_hook, not a slot */
/* The kernel address (kva + (addr - wbase)) of the page behind the Linux-visible `addr` of a LIVE slot, for the guest's own copies (LKL_BRIDGE_OP_WIN_KADDR: a syscall buffer that lives in
 * a VM_PFNMAP blob mapping); the same checks and lifetime as lkl_win_page(); 0, or a negative errno. */
int lkl_win_kva(lkl_u64 addr, lkl_u32 prot, lkl_u64 *kva);
void lkl_win_stats_get(struct lkl_win_stats *out);

#endif
