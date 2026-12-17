/*
 * ps5_pasid.h - Sony's GPU-IOMMU PASID table, as far as the core's address spaces are concerned (docs/ps5_p3/endpoint_readiness.md 5.1 and N4; own disassembly of kernel_1060.bin).
 *
 * Every vmspace Sony creates after the GPU driver's process exists is bound to a PASID: vmspace_fork (0x31d950, the fork1 child's copy) and vmspace_exec (0x31f140) both end in
 * `if ([0x3424620] != NULL && [[0x3424620] + 0x200] != vm) sie_iommu_bind_pasid(pmap, &vm->pasid)` (0x31dac5-0x31dae4, 0x31f2bf-0x31f2e1).  There is no other way to make a vmspace
 * (they are the only two callers of pmap_pinit) and no flag that skips the bind.  The PASID table is three 64-bit words (192 entries, 0x51fff0-0x520047); with none free the bind answers
 * 35 and both callers free the vmspace WITHOUT pmap_release, so the PML4 page pmap_pinit took from domain 0 of Sony's page-table pool is lost for good.  The 2026-12-17 crash was
 * ~500 guest forks a second against that table: ~2800 failed calls, ~2800 lost pool pages, an empty pool, a kernel panic.
 *
 * The bind only writes [dev + 0x6040][pasid] = cr3 | 1 for every active GPU device and sets the bitmap bit; the guest never uses the GPU (the frontend does, through Venus), so a guest
 * vmspace has no use for it.  Sony's own inverse, sie_iommu_unbind_pasid (0x5201f0), is what pmap_release calls (0x8e42be-0x8e42c8: `edi = [pmap + 0x27c]; test edi, edi; je skip;
 * call 0x5201f0`): lkl_target_vmspace_pasid_drop() does that right after the vmspace exists and zeroes the field, so pmap_release finds nothing to unbind and pmap_remove's GPU TLB hook (gated by
 * the same field) never runs for a guest pmap.  A guest process then holds no PASID in steady state.  lkl_target_pasid_free() is the read-only precheck (the bitmap itself) the creation path
 * makes before it calls into vmspace_fork / vmspace_exec at all.
 */
#ifndef PS5_PASID_H
#define PS5_PASID_H

#include "ps5_fw.h"

/* Registry facts (ps5/fw/registry.d/pasid.json): the unbind function and the PASID field of the pmap are found by recipes in pmap_release; the allocator state, bitmap offset and word count
 * are the PASID ids the epladder already uses. */
#define PS5_PASID_UNBIND_TEXT(b) ps5_fw_text(PS5_FW_PS5_FUNC_PASID_UNBIND, (b))
#define PS5_PASID_PMAP_FIELD     ps5_fw(PS5_FW_PS5_OFF_PASID_PMAP)
#define PS5_PASID_STATE_GLOBAL   ps5_fw(PS5_FW_PS5_DATA_EL_G_PASID_STATE)
#define PS5_PASID_BITMAP_OFF     ps5_fw(PS5_FW_PS5_OFF_PASID_BITMAP)
#define PS5_PASID_WORDS          ps5_fw(PS5_FW_PS5_CONST_PASID_NQ)
#define PS5_PASID_VM_PMAP        ps5_fw(PS5_FW_KABI_OFFSET_VMSPACE_VM_PMAP)

/* Host-test seam: the one raw Sony entry, bound to text + offset by ps5_pasid_bind() and to a model by tests/ps5_pasid_host.c. */
struct ps5_pasid_raw {
    ps5_u64 text;                                       /* kernel text base: the allocator state global is read at text + PS5_PASID_STATE_GLOBAL */
    void (*unbind)(unsigned pasid);                     /* sie_iommu_unbind_pasid */
};
void ps5_pasid_bind_raw(const struct ps5_pasid_raw *r);
void ps5_pasid_bind(const struct ps5_bases *b);

/* Free PASIDs in Sony's table (a read of the bitmap with no lock: a racing bind makes it stale, never invalid), or -1 when it cannot be read (not bound, the state pointer is not a kernel
 * pointer). */
int lkl_target_pasid_free(void);
/* Give the PASID bound to `vmspace` back to Sony and clear the pmap's field.  Returns the PASID dropped, 0 when the vmspace holds none (also: PASID 0 is Sony's "none"). */
unsigned lkl_target_vmspace_pasid_drop(void *vmspace);

#endif
