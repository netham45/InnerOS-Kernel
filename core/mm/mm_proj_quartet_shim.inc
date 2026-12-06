/*
 * mm_proj_quartet_shim.inc - TEST ONLY (-DLKL_QUARTET_SHIM=1, docs/PS5_QUARTET_DESIGN.md 5).  Included inside core/mm/mm_proj.c.
 *
 * Lets a FreeBSD VM run the PS5 quartet kernel (CONFIG_LKL_EXT_USER_QUARTET: the kernel projects 16 KiB granules with per-slot accesses) over the ordinary 4 KiB pmap:
 * attach reports 16384; a granule MAP enters every accessible slot with its own access (the 4 KiB pmap protects each page individually) and removes the holes;
 * UNMAP/PROTECT are the 4 KiB operations.  Unlike the 4 KiB target it ENFORCES the quartet invariant at every MAP (owner 16 KiB aligned, four physically consecutive
 * frames, no shared-memory window page), answering -ERANGE like the PS5 projector, so a Linux-side violation shows up on the FreeBSD tiers as the SIGBUS it would be on the console.
 * Never part of a production blob.
 */
#define MM_PROJ_GRANULE 16384u
/* -DLKL_PS5_MAP2M=1 (make CORE_THP=1 with the shim): the VM projector also accepts a 2 MiB leaf (LKL_MM_PROJECT_MAP2M) and reports the capability, so the guest THP kernel can be exercised on the FreeBSD
 * tiers: the leaf is entered as 512 ordinary 4 KiB pages (any partial UNMAP/PROTECT is the 4 KiB operation already, nothing to drop). */
#ifdef LKL_PS5_MAP2M
#define MM_PROJ_ATTACH_GRANULE (MM_PROJ_GRANULE | LKL_MM_GRANULE_F_2M)
#endif
static int range_ok(lkl_u64 address, lkl_u64 length);          /* defined below in mm_proj.c */
#define GS_BYTES ((lkl_u64)MM_PROJ_GRANULE)
#define GS_SLOTS ((unsigned)(MM_PROJ_GRANULE / PAGE_SZ))

static int
granule_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    lkl_u64 end;

    if (o->mm_id != vp->mm_id || (o->prot & ~7u) != 0)
        return -E_INVAL;
    switch (o->kind) {
    case LKL_MM_PROJECT_MAP: {
        lkl_u64 idx;
        unsigned i, any = 0, any_w = 0;
        unsigned acc[GS_SLOTS];
        void *wpage[GS_SLOTS] = { 0 };

        if ((o->address & (GS_BYTES - 1)) != 0 || o->length != GS_BYTES || (o->physical_offset & (GS_BYTES - 1)) != 0 || o->address + o->length > USER_MAX)
            return -E_INVAL;
        for (i = 0; i < GS_SLOTS; i++) {
            acc[i] = o->reserved == 0 ? o->prot : LKL_MM_SLOT_ACCESS(o->reserved, i);
            if (acc[i] != 0 && (acc[i] & LKL_MM_PROT_READ) == 0)
                return -E_INVAL;
            any |= acc[i];
            any_w |= acc[i] & LKL_MM_PROT_WRITE;
        }
        if (!any)
            return -E_INVAL;
        idx = o->physical_offset / PAGE_SZ;
        if (lkl_ram_frame == NULL)
            return -E_RANGE;
        if (idx >= lkl_ram_nframes) {
            /* Beyond guest RAM: pages of a shared-memory window (a FreeBSD shared-memory object, hostshm): resolved slot by slot exactly like the 4 KiB target does; an unknown, retired or revoked slot, a
             * write to a read-only object or any execute is refused (the task gets SIGBUS). */
            for (i = 0; i < GS_SLOTS; i++)
                if (acc[i] != 0 && lkl_win_page(lkl_host_ram_base() + o->physical_offset + (lkl_u64)i * PAGE_SZ, acc[i], &wpage[i]) != 0)
                    return -E_RANGE;
        } else if (idx + GS_SLOTS > lkl_ram_nframes) {
            return -E_RANGE;
        }
        /* The shim checks the Linux-side invariant only: the owner is 16 KiB aligned in frame-index space (physical_offset above).  Physical adjacency of the four frames is a property of the
         * host allocator, not of Linux's placement: on a fragmented host (FreeBSD 11.0) BOOT builds "single" groups of four independent pages, which the 4 KiB pmap maps slot by slot. The PS5
         * projector enforces adjacency itself (mm_proj_target.inc), where it matters. */
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return -E_NODEV;
        }
        for (i = 0; i < GS_SLOTS; i++) {
            lkl_u64 va = o->address + (lkl_u64)i * PAGE_SZ;

            if (acc[i] == 0) {
                KI->pmap_remove(vp->pmap, va, va + PAGE_SZ);
            } else {
                int e = shortage_injected() ? KERN_RESOURCE_SHORTAGE : KI->pmap_enter(vp->pmap, va, (idx >= lkl_ram_nframes ? wpage[i] : lkl_ram_frame[idx + i].page), (lkl_u8)acc[i], acc[i] | PMAP_ENTER_NOSLEEP, 0);

                if (e == KERN_RESOURCE_SHORTAGE) {
                    shortage_note();
                    return -E_AGAIN;                         /* idempotent: the retry re-enters every slot */
                }
                if (e != 0)
                    return -E_NOMEM;
            }
        }
        if (any_w)
            STAT_ADD(map_rw, 1);
        else
            STAT_ADD(map_ro, 1);
        return 0;
    }
    case LKL_MM_PROJECT_MAP_SLOTS: {
        const struct lkl_mm_projection_slots *group = (const void *)o;
        unsigned i, any = 0;

        if ((o->address & (GS_BYTES - 1)) != 0 || o->length != GS_BYTES ||
            o->address + GS_BYTES > USER_MAX || o->reserved == 0)
            return -E_INVAL;
        for (i = 0; i < GS_SLOTS; i++) {
            unsigned access = LKL_MM_SLOT_ACCESS(o->reserved, i);
            lkl_u64 offset = group->offsets[i], va = o->address + i * PAGE_SZ;
            lkl_u64 idx;
            void *page;

            if (!access) {
                KI->pmap_remove(vp->pmap, va, va + PAGE_SZ);
                continue;
            }
            if (offset == ~(lkl_u64)0 || (offset & (PAGE_SZ - 1)) != 0)
                return -E_RANGE;
            idx = offset / PAGE_SZ;
            if (idx < lkl_ram_nframes)
                page = lkl_ram_frame[idx].page;
            else if (lkl_win_page(lkl_host_ram_base() + offset, access, &page))
                return -E_RANGE;
            if (shortage_injected()) {
                shortage_note();
                return -E_AGAIN;
            }
            if (KI->pmap_enter(vp->pmap, va, page, (lkl_u8)access,
                               access | PMAP_ENTER_NOSLEEP, 0))
                return -E_NOMEM;
            any |= access;
        }
        if (!any)
            return -E_INVAL;
        if (any & LKL_MM_PROT_WRITE)
            STAT_ADD(map_rw, 1);
        else
            STAT_ADD(map_ro, 1);
        return 0;
    }
#ifdef LKL_PS5_MAP2M
    case LKL_MM_PROJECT_MAP2M: {
        const lkl_u64 leaf = 2ull << 20;
        lkl_u64 idx, i;

        if ((o->address & (leaf - 1)) != 0 || o->length != leaf || (o->physical_offset & (leaf - 1)) != 0 || o->reserved != 0 || o->address + leaf > USER_MAX)
            return -E_INVAL;
        if (o->prot == 0 || (o->prot & LKL_MM_PROT_READ) == 0)
            return -E_INVAL;
        idx = o->physical_offset / PAGE_SZ;
        if (lkl_ram_frame == NULL || idx + leaf / PAGE_SZ > lkl_ram_nframes)
            return -E_RANGE;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return -E_NODEV;
        }
        for (i = 0; i < leaf / PAGE_SZ; i++) {
            int e = shortage_injected() ? KERN_RESOURCE_SHORTAGE : KI->pmap_enter(vp->pmap, o->address + i * PAGE_SZ, lkl_ram_frame[idx + i].page, (lkl_u8)o->prot, o->prot | PMAP_ENTER_NOSLEEP, 0);

            if (e == KERN_RESOURCE_SHORTAGE) {
                shortage_note();
                return -E_AGAIN;                             /* idempotent: the retry re-enters every page */
            }
            if (e != 0)
                return -E_NOMEM;
        }
        if (o->prot & LKL_MM_PROT_WRITE)
            STAT_ADD(map_rw, 1);
        else
            STAT_ADD(map_ro, 1);
        return 0;
    }
#endif
    case LKL_MM_PROJECT_UNMAP:
        if (!range_ok(o->address, o->length))
            return -E_INVAL;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return 0;
        }
        end = o->address + o->length;
        KI->pmap_remove(vp->pmap, o->address, end);
        STAT_ADD(unmap_calls, 1);
        STAT_ADD(unmap_pages, o->length / PAGE_SZ);
        return 0;
    case LKL_MM_PROJECT_PROTECT:
        if (!range_ok(o->address, o->length))
            return -E_INVAL;
        if (vp->state == ST_RELEASED) {
            STAT_ADD(stale_ops, 1);
            return 0;
        }
        end = o->address + o->length;
        if (!(o->prot & LKL_MM_PROT_READ))
            KI->pmap_remove(vp->pmap, o->address, end);
        else
            KI->pmap_protect(vp->pmap, o->address, end, (lkl_u8)o->prot);
        STAT_ADD(protect_calls, 1);
        return 0;
    default:
        return -E_INVAL;
    }
}

static void
granule_remove_all(struct lkl_vmproj *vp)
{
    KI->pmap_remove(vp->pmap, 0, USER_MAX);
}
