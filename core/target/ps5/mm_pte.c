/*
 * mm_pte.c - see mm_pte.h.  Position independent, no libc; every kernel call goes through ps5_mm_raw_get().
 */
#include "mm_pte.h"
#include "ps5_fw.h"

ps5_u64 ps5_pte_v, ps5_pte_rw, ps5_pte_u, ps5_pte_ps;
ps5_u64 ps5_pte_nx, ps5_pte_frame, ps5_pte_seen, ps5_pte_accessed;
ps5_u64 ps5_leaf_2m_frame;

void ps5_pte_fw_bind(void)
{
    ps5_pte_v = ps5_fw(PS5_FW_PS5_CONST_PTE_V);
    ps5_pte_rw = ps5_fw(PS5_FW_PS5_CONST_PTE_RW);
    ps5_pte_u = ps5_fw(PS5_FW_PS5_CONST_PTE_U);
    ps5_pte_ps = ps5_fw(PS5_FW_PS5_CONST_PTE_PS);
    ps5_pte_nx = ps5_fw(PS5_FW_PS5_CONST_PTE_NX);
    ps5_pte_frame = ps5_fw(PS5_FW_PS5_CONST_PTE_FRAME);
    ps5_pte_seen = ps5_fw(PS5_FW_PS5_CONST_PTE_SEEN);
    ps5_pte_accessed = ps5_fw(PS5_FW_PS5_CONST_PTE_ACCESSED);
    ps5_leaf_2m_frame = ps5_fw(PS5_FW_PS5_CONST_LEAF_2M_FRAME);
}

#define E_NOENT 2
#define E_2BIG 7
#define E_OPNOTSUPP 95
#define E_INVAL 22
#define E_EXIST 17

typedef ps5_u64 __attribute__((may_alias)) pte_t_;

unsigned ps5_pte_access(ps5_u64 pte)
{
    unsigned a;

    if ((pte & PS5_PTE_V) == 0 || (pte & PS5_PTE_U) == 0)
        return 0;
    a = PS5_ACC_R;
    if (pte & PS5_PTE_RW)
        a |= PS5_ACC_W;
    if ((pte & PS5_PTE_NX) == 0)
        a |= PS5_ACC_X;
    return a;
}

ps5_u64 ps5_pte_with_access(ps5_u64 pte, unsigned access)
{
    ps5_u64 n = (pte | PS5_PTE_V) & ~(PS5_PTE_RW | PS5_PTE_U | PS5_PTE_NX);

    if (access == 0)
        return n | PS5_PTE_NX;                    /* hole: valid, supervisor-only, read-only, no-exec */
    n |= PS5_PTE_U;
    if (access & PS5_ACC_W)
        n |= PS5_PTE_RW;
    if ((access & PS5_ACC_X) == 0)
        n |= PS5_PTE_NX;
    return n;
}

static int present(ps5_u64 e)
{
    return (e & PS5_PTE_SEEN) != 0;
}

static volatile ps5_u64 *pte_locate(void *pmap, ps5_u64 va, int *leaf)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp, *pd, *pt;
    ps5_u64 e;
    if (leaf)
        *leaf = 0;

    if (pmap == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0 || (va >> 47) != 0)
        return 0;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    e = pml4[(va >> 39) & 0x1ff];
    if (!present(e))
        return 0;
    pdp = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = pdp[(va >> 30) & 0x1ff];
    if (!present(e))
        return 0;
    if (e & PS5_PTE_PS) {
        if (leaf)
            *leaf = 2;             /* 1 GiB PDP leaf: cannot drop 2 MiB of it */
        return 0;
    }
    pd = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = pd[(va >> 21) & 0x1ff];
    if (!present(e))
        return 0;
    if (e & PS5_PTE_PS) {
        if (leaf)
            *leaf = 1;             /* 2 MiB PDE leaf */
        return 0;
    }
    pt = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    return &pt[(va >> 12) & 0x1fc];
}
volatile ps5_u64 *ps5_pte_locate(void *pmap, ps5_u64 va)
{
    return pte_locate(pmap, va, 0);
}


static void lock(void *pmap)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();

    r->mtx_lock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}

static void unlock(void *pmap)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();

    r->mtx_unlock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}
void ps5_pte_group_lock(void *pmap)
{
    lock(pmap);
}

void ps5_pte_group_unlock(void *pmap)
{
    unlock(pmap);
}


static unsigned accessible_mask(volatile ps5_u64 *g)
{
    unsigned i, m = 0;

    for (i = 0; i < 4; i++)
        if (ps5_pte_access(__atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED)) != 0)
            m |= 1u << i;
    return m;
}

int ps5_pte_read(void *pmap, ps5_u64 va, ps5_u64 pte[4], unsigned *accessible)
{
    volatile ps5_u64 *g;
    unsigned i;
    int err = 0;

    if (pmap == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0)
        return -E_INVAL;
    lock(pmap);
    g = ps5_pte_locate(pmap, va);
    if (g == 0 || (g[0] & PS5_PTE_V) == 0) {
        err = -E_NOENT;
    } else {
        for (i = 0; i < 4; i++)
            pte[i] = __atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED);
        if (accessible)
            *accessible = accessible_mask(g);
    }
    unlock(pmap);
    return err;
}
int ps5_pte_set_frames(void *pmap, ps5_u64 va, const ps5_u64 pa[4],
                       const unsigned char want[4])
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *g;
    unsigned i, changed = 0;

    if (!pmap || !pa || !want || (va & (PS5_GROUP_BYTES - 1)))
        return -E_INVAL;
    for (i = 0; i < 4; i++)
        if ((pa[i] & (PS5_SLOT_BYTES - 1)) ||
            (pa[i] & ~PS5_PTE_FRAME) ||
            (want[i] & ~7u) || (want[i] && !(want[i] & PS5_ACC_R)))
            return -E_INVAL;
    lock(pmap);
    g = ps5_pte_locate(pmap, va);
    if (!g) {
        unlock(pmap);
        return -E_NOENT;
    }
    for (i = 0; i < 4; i++) {
        ps5_u64 old = __atomic_load_n((volatile pte_t_ *)&g[i],
                                     __ATOMIC_RELAXED);
        ps5_u64 n;

        for (;;) {
            /* The dark Sony entry leaves a b52/b54 software marker and no
             * Accessed bit. Live unmanaged WB leaves have neither marker. */
            n = ps5_pte_with_access(
                ((old & ~(PS5_PTE_FRAME | (PS5_PTE_SEEN & ~PS5_PTE_V))) |
                 pa[i] | PS5_PTE_ACCESSED), want[i]);
            if (n == old)
                break;
            if (__atomic_compare_exchange_n((volatile pte_t_ *)&g[i],
                                            &old, n, 0,
                                            __ATOMIC_SEQ_CST,
                                            __ATOMIC_RELAXED)) {
                changed++;
                break;
            }
        }
    }
    if (changed) {
        r->invalidate_page(pmap, va);
        ps5_mm_stat_edit(changed, 1);
    }
    unlock(pmap);
    return (int)changed;
}


/* mode 0: access = want[i]; mode 1: access = old & want[0] */
static int edit(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned allowed, int mode, const ps5_u64 *frames, int unmanaged, unsigned *accessible)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *g;
    unsigned i, changed = 0, nchanged = 0, after = 0;
    int err = 0, leaf = 0;

    if (pmap == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0 || (slot_mask & ~0xfu) != 0)
        return -E_INVAL;
    lock(pmap);
    g = frames ? pte_locate(pmap, va, &leaf) : ps5_pte_locate(pmap, va);
    if (!g) {
        err = leaf == 2 ? -E_OPNOTSUPP : leaf ? -E_2BIG : -E_NOENT;
        goto out;
    }
    if (!(g[0] & PS5_PTE_V)) {
        err = -E_NOENT;
        if (frames) {
            /* A dark accounted scaffold is removable, not absent: never
             * enter over it. A group whose PTE0 lacks Sony's removal marker
             * must not be handed to pmap_remove either. */
            if (g[0] & PS5_PTE_SEEN)
                err = -E_EXIST;
            else
                for (i = 0; i < 4; i++)
                    if (__atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED)) {
                        err = -E_OPNOTSUPP;
                        break;
                    }
        }
        goto out;
    }
    if (frames) {
        const ps5_u64 managed = unmanaged ? ps5_fw(PS5_FW_PS5_CONST_PTE_MANAGED) : 0;

        for (i = 0; i < 4; i++) {
            const ps5_u64 pte = __atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED);

            if ((pte & PS5_PTE_FRAME) != frames[i] || (pte & managed)) {
                err = -E_EXIST;
                goto out;
            }
        }
    }
    for (i = 0; i < 4; i++) {
        if (slot_mask & (1u << i)) {
            ps5_u64 old = __atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED), n;
            unsigned cur, acc;

            for (;;) {
                cur = ps5_pte_access(old);
                acc = mode == 0 ? want[i] : (cur & allowed);
                if ((acc & PS5_ACC_R) == 0)
                    acc = 0;                                /* no READ: nothing is accessible on x86 */
                n = ps5_pte_with_access(old, acc);
                if (n == old)
                    break;
                if (__atomic_compare_exchange_n((volatile pte_t_ *)&g[i], &old, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                    changed |= 1u << i;
                    nchanged++;
                    break;
                }                                           /* the CPU set accessed/dirty: retry on the fresh value */
            }
        }
    }
    if (nchanged == 1) {
        for (i = 0; i < 4; i++)
            if (changed & (1u << i))
                r->invalidate_4k(pmap, va + i * PS5_SLOT_BYTES);
        ps5_mm_stat_edit(1, 1);
    } else if (nchanged > 1) {
        r->invalidate_page(pmap, va);
        ps5_mm_stat_edit(nchanged, 1);
    }
    if (accessible)
        after = accessible_mask(g);
out:
    unlock(pmap);
    if (accessible)
        *accessible = after;
    return err != 0 ? err : (int)nchanged;
}

int ps5_pte_set(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned *accessible)
{
    return edit(pmap, va, slot_mask, want, 0, 0, 0, 0, accessible);
}
/* The common re-fault into a mapped 16 KiB owner needs only one pmap lock
 * and one page-table walk: compare all four frames before changing access. */
int ps5_pte_set_if_frames(void *pmap, ps5_u64 va, const ps5_u64 pa[4],
                          const unsigned char want[4])
{
    if (!pa || !want)
        return -E_INVAL;
    return edit(pmap, va, 0xf, want, 0, 0, pa, 0, 0);
}


int ps5_pte_set_if_frames_unmanaged(void *pmap, ps5_u64 va,
                                     const ps5_u64 pa[4], const unsigned char want[4])
{
    if (!pa || !want)
        return -E_INVAL;
    return edit(pmap, va, 0xf, want, 0, 0, pa, 1, 0);
}

int ps5_pte_restrict(void *pmap, ps5_u64 va, unsigned slot_mask, unsigned allowed, unsigned *accessible)
{
    unsigned char unused[4] = { 0, 0, 0, 0 };

    return edit(pmap, va, slot_mask, unused, allowed, 1, 0, 0, accessible);
}

/* ---- 2 MiB leaves ----------------------------------------------------------------------------------------------------------------------------------------- */

int ps5_pde_probe(void *pmap, ps5_u64 va, ps5_u64 *e)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp, *pd;
    ps5_u64 x;
    int err = -E_NOENT;

    *e = 0;
    if (pmap == 0 || (va >> 47) != 0)
        return -E_INVAL;
    lock(pmap);
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 != 0 && present(x = pml4[(va >> 39) & 0x1ff])) {
        pdp = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
        x = pdp[(va >> 30) & 0x1ff];
        if (present(x) && (x & PS5_PTE_PS) == 0) {
            pd = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
            *e = __atomic_load_n((volatile pte_t_ *)&pd[(va >> 21) & 0x1ff], __ATOMIC_RELAXED);
            err = 0;
        }
    }
    unlock(pmap);
    return err;
}

ps5_u64 ps5_pde_next_leaf(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp, *pd;
    ps5_u64 x, a = sva & ~(PS5_WINDOW_BYTES - 1), found = PS5_WINDOW_NONE;
    unsigned i4, i3, i2;

    if (pmap == 0 || eva <= sva || eva > (1ull << 47))
        return PS5_WINDOW_NONE;
    lock(pmap);
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        goto out;
    for (i4 = (unsigned)(a >> 39); i4 < 256 && ((ps5_u64)i4 << 39) < eva && found == PS5_WINDOW_NONE; i4++) {
        x = pml4[i4];
        if (!present(x))
            continue;
        pdp = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
        for (i3 = (a >> 39) == i4 ? (unsigned)((a >> 30) & 0x1ff) : 0; i3 < 512 && (((ps5_u64)i4 << 39) | ((ps5_u64)i3 << 30)) < eva && found == PS5_WINDOW_NONE; i3++) {
            x = pdp[i3];
            if (!present(x) || (x & PS5_PTE_PS))
                continue;
            pd = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
            for (i2 = (a >> 30) == (((ps5_u64)i4 << 9) | i3) ? (unsigned)((a >> 21) & 0x1ff) : 0; i2 < 512; i2++) {
                const ps5_u64 w = ((ps5_u64)i4 << 39) | ((ps5_u64)i3 << 30) | ((ps5_u64)i2 << 21);

                if (w >= eva)
                    break;
                x = __atomic_load_n((volatile pte_t_ *)&pd[i2], __ATOMIC_RELAXED);
                if (present(x) && (x & PS5_PTE_PS) != 0) {
                    found = w;
                    break;
                }
            }
        }
    }
out:
    unlock(pmap);
    return found;
}

unsigned ps5_pde_drop_leaves(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    unsigned n = 0;
    ps5_u64 w, from = sva;

    while ((w = ps5_pde_next_leaf(pmap, from, eva)) != PS5_WINDOW_NONE) {
        (void)ps5_mm_remove(pmap, w, w + PS5_WINDOW_BYTES);
        n++;
        from = w + PS5_WINDOW_BYTES;
    }
    return n;
}

/* The first run of consecutive present PDE windows (a page table or a 2 MiB leaf; an absent PML4/PDP entry is a gap too) in [sva, eva): its base (>= the window of sva), *run_end = the end of the
 * run clipped to nothing (a multiple of the window size; the caller clips to eva).  PS5_WINDOW_NONE when [sva, eva) holds no present window.  One pass under the pmap lock; absent upper levels
 * are skipped, so a sparse 128 TiB address space costs a few hundred reads. */
ps5_u64 ps5_pde_next_run(void *pmap, ps5_u64 sva, ps5_u64 eva, ps5_u64 *run_end)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp, *pd;
    ps5_u64 x, a = sva & ~(PS5_WINDOW_BYTES - 1), start = PS5_WINDOW_NONE, end = 0;
    unsigned i4, i3, i2;

    *run_end = 0;
    if (pmap == 0 || eva <= sva || eva > (1ull << 47))
        return PS5_WINDOW_NONE;
    lock(pmap);
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        goto out;
    for (i4 = (unsigned)(a >> 39); i4 < 256 && ((ps5_u64)i4 << 39) < eva; i4++) {
        x = pml4[i4];
        if (!present(x)) {
            if (start != PS5_WINDOW_NONE)
                goto out;
            continue;
        }
        pdp = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
        for (i3 = (a >> 39) == i4 ? (unsigned)((a >> 30) & 0x1ff) : 0; i3 < 512 && (((ps5_u64)i4 << 39) | ((ps5_u64)i3 << 30)) < eva; i3++) {
            const ps5_u64 g = ((ps5_u64)i4 << 39) | ((ps5_u64)i3 << 30);

            x = pdp[i3];
            if (!present(x)) {
                if (start != PS5_WINDOW_NONE)
                    goto out;
                continue;
            }
            if (x & PS5_PTE_PS) {                                 /* a 1 GiB leaf (not made by this core): the whole gigabyte counts as present */
                if (start == PS5_WINDOW_NONE)
                    start = g > a ? g : a;
                end = g + (1ull << 30);
                continue;
            }
            pd = (volatile ps5_u64 *)r->dmap(x & PS5_PTE_FRAME);
            for (i2 = (a >> 30) == (((ps5_u64)i4 << 9) | i3) ? (unsigned)((a >> 21) & 0x1ff) : 0; i2 < 512; i2++) {
                const ps5_u64 w = g | ((ps5_u64)i2 << 21);

                if (w >= eva)
                    goto out;
                x = __atomic_load_n((volatile pte_t_ *)&pd[i2], __ATOMIC_RELAXED);
                if (present(x)) {
                    if (start == PS5_WINDOW_NONE)
                        start = w;
                    end = w + PS5_WINDOW_BYTES;
                } else if (start != PS5_WINDOW_NONE) {
                    goto out;
                }
            }
        }
    }
out:
    unlock(pmap);
    *run_end = start == PS5_WINDOW_NONE ? 0 : end;
    return start;
}
