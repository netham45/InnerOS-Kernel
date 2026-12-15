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
/* access = want[i] for every slot in slot_mask (V stays set whatever the access: the hole encoding is a V=1 PTE without access) */
static int edit(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned *accessible)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *g;
    unsigned i, changed = 0, nchanged = 0, after = 0;
    int err = 0;

    if (pmap == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0 || (slot_mask & ~0xfu) != 0)
        return -E_INVAL;
    lock(pmap);
    g = ps5_pte_locate(pmap, va);
    if (!g || !(g[0] & PS5_PTE_V)) {
        err = -E_NOENT;
        goto out;
    }
    for (i = 0; i < 4; i++) {
        if (slot_mask & (1u << i)) {
            ps5_u64 old = __atomic_load_n((volatile pte_t_ *)&g[i], __ATOMIC_RELAXED), n;
            unsigned acc;

            for (;;) {
                acc = want[i];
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
    return edit(pmap, va, slot_mask, want, accessible);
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
