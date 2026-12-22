/*
 * ps5_ram.c - see ps5_ram.h.  Position independent, no libc; kernel calls only through ps5_mm_adapt (ps5_mm_raw_get) and ps5_adapt (page_block_alloc/free for the template).
 */
#include "ps5_ram.h"
#include "ps5_exit.h"
#include "ps5_fw.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_adapt.h"
#include "ps5_ptpool.h"
#include "ps5_ownpt.h"
#include "ps5_kmap.h"
#include "lkl_host.h"
#include "lkl_keep.h"
#include "lkl_core_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_mm.h"
#include "pgown.h"
#include "balloon_track.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) u64a;
typedef ps5_u32 __attribute__((may_alias)) u32a;

#define E_INVAL   22
#define E_NOMEM   12
#define E_BUSY    16
#define E_FAULT   14
#define E_FBIG    27
#define E_EXIST   17
#define E_NOTSUP  95
#define E_ACCES   13
#define E_PERM    1
#define E_NOENT   2
#define E_NODEV   19

#define USER_END ram_user_end
#define PTE_PWT ram_pte_pwt
#define PTE_PCD ram_pte_pcd
#define PTE_PAT_4K ram_pte_pat_4k
#define PTE_PAT_LARGE ram_pte_pat_large
#define PTE_MANAGED ram_pte_managed
#define LEAF_2M_FRAME ram_leaf_2m_frame
#define LEAF_1G_FRAME ram_leaf_1g_frame
#define LEAF_2M       (2ull << 20)
#define LEAF_1G       (1ull << 30)
#define CHUNK_GROUPS  256u
#define PS5_NOLEAF_PIECE ram_noleaf_piece
static ps5_u64 ram_user_end, ram_leaf_2m_frame, ram_leaf_1g_frame, ram_noleaf_piece;
static ps5_u64 domain_base, domain_stride, domain_valid, domain_recsz, domain_end_off;
static ps5_u32 resident_count_off;
static ps5_u64 ram_pte_pwt, ram_pte_pcd, ram_pte_pat_4k, ram_pte_pat_large, ram_pte_managed;
static ps5_u32 domain_count, domain_recs, resident_count_per_large_page;
#define DOMAIN_BASE domain_base
#define DOMAIN_STRIDE domain_stride
#define DOMAIN_VALID domain_valid
#define DOMAIN_COUNT domain_count
#define DOMAIN_RECS domain_recs
#define DOMAIN_RECSZ domain_recsz

static struct {
    struct ps5_ram_run runs[PS5_RAM_MAX_RUNS];
    struct { ps5_u64 sdk_offset; ps5_u32 valid; } sdk[PS5_RAM_MAX_RUNS];
    unsigned n;
    ps5_u64 total, taken;
    ps5_u64 text;
    ps5_u32 lock;
    ps5_u32 donating;                        /* one donation walk at a time (the walk takes the donor's pmap mutex: never under the spin lock) */
    struct ps5_ram_stats st;
    ps5_u32 mode;                            /* kernel view of the donated RAM: 0 = 4 KiB-PTE groups (default, console-proven), 1 = 2 MiB leaves removed by the core itself (KLEAVES), 2 = the DMAP (no mapping) */
    struct { ps5_u64 kva, bytes; } hist[32]; /* every kernel arena region mapped since the last fresh donation: what the F5 audit probes */
    unsigned nhist, hist_lost;
    int (*probe)(void *pmap, ps5_u64 va);
    void (*donor_free)(void);
    void *dproc;                             /* the process whose DMAP-mode donation this is: its process_exit handler must be bound (see donor_bound) */
    ps5_u64 stack_pa, stack_bytes;           /* DMAP mode: donated memory behind the guest and its page tables, for task stacks (lkl_target_stack_region) */
} S;
static struct bt bt;                                  /* the balloon's group tracker (core/dev/balloon_track.h); every access under lock() */
static struct lkl_ram_frame *balloon_frames; /* exact frame table populated by the successful RAM claim */
/* RAMMAP / balloon gauges (metrics R1): the ctl path only, relaxed adds.  Refusals by errno class, high-water marks and window open/close counts survive until the core is unloaded. */
static ps5_u64 g_hw_bytes, g_ref_nomem, g_ref_busy, g_win_open, g_win_close;
static ps5_u32 g_hw_slots;

#define XHASH 16384u                                 /* buckets of the (pmap, va) -> slot index (a power of two) */
static struct export_ent {
    void *pmap;
    ps5_u64 va, bytes;
    ps5_u32 live;
    ps5_u32 next;                                    /* live: next slot of the same bucket + 1; free: next free slot + 1 (0 = end) */
} X[PS5_RAM_MAX_EXPORTS];
static ps5_u32 xhead[XHASH];                         /* bucket heads (slot + 1) */
static ps5_u32 xfree;                                /* free-slot stack head (slot + 1); built lazily on the first export (xinit) */
static ps5_u32 xinit, xcount;
static ps5_u64 xbytes;                               /* mapped bytes of every live slot: the byte cap is one compare, not a scan */
static ps5_u64 xmaps_total, xforgets_total;          /* cumulative exports mapped / forgotten: the vitals line (ps5_vitals.c) shows export churn, which the live count hides */
static ps5_u32 xbusy;

#ifdef LKL_SMP
static void xlock(void);
static void xunlock(void);
#endif

static unsigned xbucket(const void *pmap, ps5_u64 va)
{
    ps5_u64 h = (va >> 12) * 0x9e3779b97f4a7c15ull ^ (ps5_u64)(unsigned long)pmap * 0xc2b2ae3d27d4eb4full;

    return (unsigned)(h >> 40) & (XHASH - 1u);
}

/* The slot tables are touched under xlock only.  xslot_peek names the next free slot (it stays free until xslot_commit). */
static int xslot_peek(unsigned *out)
{
    unsigned s;

    if (!xinit) {                                    /* first use, or after a full revoke: every slot is free */
        for (s = 0; s < PS5_RAM_MAX_EXPORTS; s++)
            X[s].next = s + 1u < PS5_RAM_MAX_EXPORTS ? s + 2u : 0u;
        xfree = 1u;
        xinit = 1;
    }
    if (xfree == 0)
        return 0;
    *out = xfree - 1u;
    return 1;
}

static void xslot_commit(unsigned s, void *pmap, ps5_u64 va, ps5_u64 bytes)
{
    const unsigned b = xbucket(pmap, va);

    xfree = X[s].next;
    X[s].pmap = pmap;
    X[s].va = va;
    X[s].bytes = bytes;
    X[s].live = 1;
    X[s].next = xhead[b];
    xhead[b] = s + 1u;
    __atomic_store_n(&xcount, xcount + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&xmaps_total, xmaps_total + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&xbytes, xbytes + bytes, __ATOMIC_RELAXED);
    if (xbytes > g_hw_bytes)
        __atomic_store_n(&g_hw_bytes, xbytes, __ATOMIC_RELAXED);
    if (xcount > g_hw_slots)
        __atomic_store_n(&g_hw_slots, xcount, __ATOMIC_RELAXED);
}

static int xfind(const void *pmap, ps5_u64 va)
{
    ps5_u32 i = xhead[xbucket(pmap, va)];

    while (i != 0) {
        if (X[i - 1u].pmap == pmap && X[i - 1u].va == va)
            return (int)(i - 1u);
        i = X[i - 1u].next;
    }
    return -1;
}
ps5_u64 ps5_ram_export_cap = PS5_RAM_EXPORT_MAX_BYTES;

/* DMAP mode changes a kernel mapping for as long as the guest lives, and the kernel frees the donor's direct memory when the donor exits: only a donor whose process_exit handler is BOUND (ps5_exit.c,
 * FLAG_BIND) gets it, because that handler restores the DMAP before the memory goes back.  ps5_exit.c registers the check (NULL = nobody is bound: DMAP mode is refused). */
static int (*bound_check)(void *proc);

void ps5_ram_set_bound_check(int (*is_bound)(void *proc))
{
    bound_check = is_bound;
}

static int donor_bound(void *proc)
{
    return proc != 0 && bound_check != 0 && bound_check(proc) != 0;
}
int ps5_ram_balloon_bound(void *td)
{
    void *proc;

    if (td == 0)
        return 0;
    proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    return donor_bound(proc);
}


static void lock(void)
{
    while (__atomic_exchange_n(&S.lock, 1, __ATOMIC_ACQUIRE))
        ;
}

static void unlock(void)
{
    __atomic_store_n(&S.lock, 0, __ATOMIC_RELEASE);
}

void ps5_ram_bind(ps5_u64 text_base)
{
    S.text = text_base;
    ram_user_end = ps5_fw(PS5_FW_PS5_CONST_USER_END);
    ram_leaf_2m_frame = ps5_fw(PS5_FW_PS5_CONST_LEAF_2M_FRAME);
    ram_leaf_1g_frame = ps5_fw(PS5_FW_PS5_CONST_LEAF_1G_FRAME);
    ram_noleaf_piece = ps5_fw(PS5_FW_PS5_CONST_NOLEAF_PIECE);
    domain_base = ps5_fw(PS5_FW_PS5_DATA_VM_DOMAINS);
    domain_stride = ps5_fw(PS5_FW_PS5_SIZE_DOMAIN_STRIDE);
    domain_valid = ps5_fw(PS5_FW_PS5_OFF_VM_DOMAIN_VALID);
    domain_recsz = ps5_fw(PS5_FW_PS5_SIZE_DOMAIN_RECSZ);
    domain_end_off = ps5_fw(PS5_FW_PS5_OFF_VM_DOMAIN_RECORD_END);
    resident_count_off = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_RESIDENT_COUNT);
    ram_pte_pwt = ps5_fw(PS5_FW_PS5_CONST_PTE_PWT);
    ram_pte_pcd = ps5_fw(PS5_FW_PS5_CONST_PTE_PCD);
    ram_pte_pat_4k = ps5_fw(PS5_FW_PS5_CONST_PTE_PAT_4K);
    ram_pte_pat_large = ps5_fw(PS5_FW_PS5_CONST_PTE_PAT_LARGE);
    ram_pte_managed = ps5_fw(PS5_FW_PS5_CONST_PTE_MANAGED);
    domain_count = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_DOMAIN_COUNT);
    domain_recs = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_DOMAIN_RECS);
    resident_count_per_large_page = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_RESIDENT_COUNT_PER_LARGE_PAGE);
#ifndef PS5_HOST_TEST
    ps5_ptpool_bind(text_base);                 /* the host tests run on a scripted image: they bind the pool guard themselves when they model a pool */
#endif
}

/* ---- ownership by the kernel's page allocator ------------------------------------------------------------------------------------------------- */

int ps5_ram_kernel_owns(ps5_u64 pa, ps5_u64 bytes)
{
    unsigned d, r;

    if (S.text == 0)
        return 1;                                   /* unbound: refuse everything rather than guess */
    for (d = 0; d < DOMAIN_COUNT; d++) {
        const ps5_u64 dom = S.text + DOMAIN_BASE + (ps5_u64)d * DOMAIN_STRIDE;

        if (*(const volatile int *)(dom + DOMAIN_VALID) != 1)
            continue;
        for (r = 0; r < DOMAIN_RECS; r++) {
            const ps5_u64 s = *(const volatile u64a *)(dom + (ps5_u64)r * DOMAIN_RECSZ);
            const ps5_u64 e = *(const volatile u64a *)(dom + (ps5_u64)r * DOMAIN_RECSZ + domain_end_off);

            if (e <= s)
                break;
            if (pa < e && pa + bytes > s)
                return 1;
        }
    }
    return 0;
}

/* ---- the donor's page tables ------------------------------------------------------------------------------------------------------------------ */

/*
 * Write-back test of a PTE/PDE/PDPE.  Sony programs the PAT MSR (0x277) at 0x8e22f0 with one of two values chosen by a boot flag: 0x0001050600070406 or 0x0007040600010406.  In BOTH, index 0 (no cache
 * bits) AND index 4 (PAT bit alone) are write-back (type 06); PWT (index 1) is 04 = write-through, PCD (index 2) 07/01 = UC-/WC, PWT|PCD is UC.  So write-back = PWT and PCD clear, PAT either way.
 * (The first version rejected PAT outright; that was not what d0g refused: the real DMAP entry for direct memory is 0x1000001fb = PWT|PCD, PAT clear = index 3 = UC, console m3x g6.)
 */
static int wb_cache(ps5_u64 e)
{
    return (e & (PTE_PWT | PTE_PCD)) == 0;
}

static ps5_u64 last_entry;                         /* the raw entry the last walk_one refusal was about (ring diagnostics) */
static unsigned last_lvl;                          /* page-size shift of the entry walk_one last looked at: 30 (1 GiB), 21 (2 MiB), 12 (4 KiB): what the DMAP map of direct memory is made of */

static ps5_u64 ld(const volatile ps5_u64 *p)
{
    return __atomic_load_n((const volatile u64a *)p, __ATOMIC_RELAXED);
}

static int why_set(ps5_u64 va, unsigned why)
{
    PS5_STAT_SET(S.st.last_refusal, why);
    PS5_STAT_SET(S.st.last_refusal_va, va);
    return why;
}

/*
 * Verify the mapping that starts at `va` (16 KiB aligned, `remaining` bytes left in the extent).  On success *pa = the physical address at va and *span = how many bytes
 * from va share ONE verified leaf (16 KiB for a 4 KiB-PTE group, up to the leaf end for a 2 MiB / 1 GiB leaf), 0 returned.  Otherwise a PS5_RAM_WHY_* (never 0).
 */
static unsigned walk_one(void *pmap, ps5_u64 va, ps5_u64 remaining, ps5_u64 *pa, ps5_u64 *span)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp, *pd, *pt;
    ps5_u64 e, base, leaf_end, lowmask;
    unsigned i;

    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return PS5_RAM_WHY_NOT_MAPPED;
    e = ld(&pml4[(va >> 39) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return PS5_RAM_WHY_NOT_MAPPED;
    pdp = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = ld(&pdp[(va >> 30) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return PS5_RAM_WHY_NOT_MAPPED;
    if (e & PS5_PTE_PS) {
        PS5_STAT_SET(last_lvl, 30);
        base = e & LEAF_1G_FRAME;
        lowmask = LEAF_1G - 1;
        leaf_end = (va & ~lowmask) + LEAF_1G;
        goto large;
    }
    pd = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = ld(&pd[(va >> 21) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return PS5_RAM_WHY_NOT_MAPPED;
    if (e & PS5_PTE_PS) {
        PS5_STAT_SET(last_lvl, 21);
        base = e & LEAF_2M_FRAME;
        lowmask = LEAF_2M - 1;
        leaf_end = (va & ~lowmask) + LEAF_2M;
        goto large;
    }
    pt = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    PS5_STAT_SET(last_lvl, 12);
    {
        ps5_u64 pte[4], pa0;

        for (i = 0; i < 4; i++)
            pte[i] = ld(&pt[((va >> 12) & 0x1fc) + i]);
        for (i = 0; i < 4; i++) {
            if ((pte[i] & PS5_PTE_V) == 0)
                return PS5_RAM_WHY_NOT_MAPPED;
            if ((pte[i] & PS5_PTE_RW) == 0 || (pte[i] & PTE_MANAGED) != 0)
                return PS5_RAM_WHY_NOT_PLAIN;
            if (!wb_cache(pte[i])) {
                PS5_STAT_SET(last_entry, pte[i]);
                return PS5_RAM_WHY_CACHE;
            }
        }
        pa0 = pte[0] & PS5_PTE_FRAME;
        if ((pa0 & (PS5_GROUP_BYTES - 1)) != 0)
            return PS5_RAM_WHY_NOT_PLAIN;
        for (i = 1; i < 4; i++)
            if ((pte[i] & PS5_PTE_FRAME) != pa0 + (ps5_u64)i * PS5_SLOT_BYTES)
                return PS5_RAM_WHY_NOT_PLAIN;
        *pa = pa0;
        *span = PS5_GROUP_BYTES;
        return 0;
    }
large:
    if ((e & PS5_PTE_V) == 0 || (e & PS5_PTE_RW) == 0 || (e & PTE_MANAGED) != 0)
        return PS5_RAM_WHY_NOT_PLAIN;
    if (!wb_cache(e)) {
        PS5_STAT_SET(last_entry, e);
        return PS5_RAM_WHY_CACHE;
    }
    *pa = base + (va & lowmask);
    if ((*pa & (PS5_GROUP_BYTES - 1)) != 0)
        return PS5_RAM_WHY_NOT_PLAIN;
    *span = leaf_end - va;
    if (*span > remaining)
        *span = remaining;
    return 0;
}

/* READ-ONLY: how the 16 KiB group at va is mapped in this pmap: level (12/21/30, 0 = not mapped), the raw entry (PTE0 / the leaf), the physical address it maps (0 when not). */
static void probe_one(void *pmap, ps5_u64 va, ps5_u32 *lvl, ps5_u64 *entry, ps5_u64 *pa)
{
    volatile ps5_u64 *pml4, *pdp, *pd, *pt;
    ps5_u64 e;
    const struct ps5_mm_raw *r = ps5_mm_raw_get();

    *lvl = 0; *entry = 0; *pa = 0;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return;
    e = ld(&pml4[(va >> 39) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return;
    pdp = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = ld(&pdp[(va >> 30) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return;
    if (e & PS5_PTE_PS) {
        *lvl = 30; *entry = e; *pa = (e & LEAF_1G_FRAME) + (va & (LEAF_1G - 1));
        return;
    }
    pd = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = ld(&pd[(va >> 21) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return;
    if (e & PS5_PTE_PS) {
        *lvl = 21; *entry = e; *pa = (e & LEAF_2M_FRAME) + (va & (LEAF_2M - 1));
        return;
    }
    pt = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    e = ld(&pt[(va >> 12) & 0x1fc]);
    if ((e & PS5_PTE_SEEN) == 0)
        return;
    *lvl = 12; *entry = e; *pa = e & PS5_PTE_FRAME;
}

static void pmap_lock(void *pmap)
{
    ps5_mm_raw_get()->mtx_lock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}

static void pmap_unlock(void *pmap)
{
    ps5_mm_raw_get()->mtx_unlock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}

struct collect {
    struct ps5_ram_run run[PS5_RAM_MAX_RUNS];
    unsigned n;
    ps5_u64 bytes;
    struct { ps5_u64 sdk_offset; ps5_u32 valid; } sdk[PS5_RAM_MAX_RUNS];
    unsigned boundary;
};

static int collect_add(struct collect *c, ps5_u64 pa, ps5_u64 bytes)
{
    if (c->n != 0 && c->n != c->boundary && c->run[c->n - 1].pa + c->run[c->n - 1].bytes == pa) {
        c->run[c->n - 1].bytes += bytes;
    } else {
        if (c->n == PS5_RAM_MAX_RUNS)
            return -1;
        c->run[c->n].pa = pa;
        c->run[c->n].bytes = bytes;
        c->n++;
    }
    c->bytes += bytes;
    return 0;
}

static int dpool_overlaps(ps5_u64 pa, ps5_u64 bytes);

static unsigned collect_extent(void *pmap, const struct ps5_ram_extent *x, struct collect *c)
{
    ps5_u64 va = x->va, end = x->va + x->len;

    while (va < end) {
        unsigned groups = 0;

        pmap_lock(pmap);
        while (va < end && groups < CHUNK_GROUPS) {
            ps5_u64 pa = 0, span = 0;
            unsigned why = walk_one(pmap, va, end - va, &pa, &span);

            if (why != 0) {
                pmap_unlock(pmap);
                return why_set(va, why);
            }
            if (collect_add(c, pa, span) != 0) {
                pmap_unlock(pmap);
                return why_set(va, PS5_RAM_WHY_FULL);
            }
            va += span;
            groups++;
        }
        pmap_unlock(pmap);
    }
    return 0;
}

int ps5_ram_donate(void *pmap, const struct ps5_ram_extent *ext, unsigned count, unsigned flags, ps5_u64 *total_out)
{
    const unsigned flags_in = flags;

    flags &= ~(PS5_RAM_F_DMAP | PS5_RAM_F_KLEAVES);
    static struct collect c;                 /* one donation at a time (the lock below); ~1 KiB, kept off the LKL stack */
    unsigned i, j, why = 0;
    int e = 0;

    if (total_out)
        *total_out = 0;
    if (pmap == 0 || ext == 0 || count == 0 || count > PS5_RAM_MAX_EXTENTS || (flags & ~PS5_RAM_F_OWN_PAGES) != 0) {
        PS5_STAT_INC(S.st.refused);
        return E_INVAL;
    }
    for (i = 0; i < count; i++)
        if ((ext[i].va & (PS5_GROUP_BYTES - 1)) != 0 || (ext[i].len & (PS5_GROUP_BYTES - 1)) != 0 || ext[i].len == 0 || ext[i].va + ext[i].len < ext[i].va ||
            ext[i].va + ext[i].len > USER_END || ext[i].sdk_valid > 1 ||
            (ext[i].sdk_valid && ((ext[i].sdk_offset & (PS5_GROUP_BYTES - 1)) != 0 ||
             ext[i].sdk_offset + ext[i].len < ext[i].sdk_offset || ext[i].sdk_offset + ext[i].len > (1ull << 63)))) {
            PS5_STAT_INC(S.st.refused);
            why_set(ext[i].va, PS5_RAM_WHY_ARGS);
            return E_INVAL;
        }
    if (__atomic_exchange_n(&S.donating, 1, __ATOMIC_ACQUIRE) != 0) {
        PS5_STAT_INC(S.st.refused);
        why_set(0, PS5_RAM_WHY_BUSY);
        return E_BUSY;
    }
#ifdef LKL_SMP
    lock();
    const int taken = S.taken != 0;
    unlock();
    if (taken) {
#else
    if (__atomic_load_n(&S.taken, __ATOMIC_ACQUIRE) != 0) {
#endif
        PS5_STAT_INC(S.st.refused);
        why_set(0, PS5_RAM_WHY_BUSY);
        __atomic_store_n(&S.donating, 0, __ATOMIC_RELEASE);
        return E_BUSY;
    }
    c.n = 0;
    c.bytes = 0;
    c.boundary = 0;
    for (i = 0; i < count && why == 0; i++) {
        unsigned start = c.n, k;
        ps5_u64 offset = ext[i].sdk_offset;

        c.boundary = start; /* never merge separate SDK allocations */
        why = collect_extent(pmap, &ext[i], &c);
        for (k = start; k < c.n; k++) {
            c.sdk[k].sdk_offset = offset;
            c.sdk[k].valid = (ps5_u32)ext[i].sdk_valid;
            offset += c.run[k].bytes;
        }
    }
    lock();                                  /* the table commit (short, no sleeping call inside) */
    if (why == 0 && S.taken != 0)
        why = why_set(0, PS5_RAM_WHY_BUSY);
    if (why == 0 && S.n + c.n > PS5_RAM_MAX_RUNS)
        why = why_set(0, PS5_RAM_WHY_FULL);
    for (i = 0; why == 0 && i < c.n; i++) {
        if ((flags & PS5_RAM_F_OWN_PAGES) == 0 && ps5_ram_kernel_owns(c.run[i].pa, c.run[i].bytes))
            why = why_set(c.run[i].pa, PS5_RAM_WHY_KERNEL_RAM);
        for (j = 0; why == 0 && j < S.n; j++)
            if (c.run[i].pa < S.runs[j].pa + S.runs[j].bytes && c.run[i].pa + c.run[i].bytes > S.runs[j].pa)
                why = why_set(c.run[i].pa, PS5_RAM_WHY_OVERLAP);
        if (why == 0 && dpool_overlaps(c.run[i].pa, c.run[i].bytes))
            why = why_set(c.run[i].pa, PS5_RAM_WHY_OVERLAP);
        for (j = 0; why == 0 && j < i; j++)
            if (c.run[i].pa < c.run[j].pa + c.run[j].bytes && c.run[i].pa + c.run[i].bytes > c.run[j].pa)
                why = why_set(c.run[i].pa, PS5_RAM_WHY_OVERLAP);
        if (c.sdk[i].valid) {
            for (j = 0; why == 0 && j < S.n; j++)
                if (S.sdk[j].valid && c.sdk[i].sdk_offset < S.sdk[j].sdk_offset + S.runs[j].bytes &&
                    c.sdk[i].sdk_offset + c.run[i].bytes > S.sdk[j].sdk_offset)
                    why = why_set(c.run[i].pa, PS5_RAM_WHY_OVERLAP);
            for (j = 0; why == 0 && j < i; j++)
                if (c.sdk[j].valid && c.sdk[i].sdk_offset < c.sdk[j].sdk_offset + c.run[j].bytes &&
                    c.sdk[i].sdk_offset + c.run[i].bytes > c.sdk[j].sdk_offset)
                    why = why_set(c.run[i].pa, PS5_RAM_WHY_OVERLAP);
        }
    }
    if (why != 0) {
        PS5_STAT_INC(S.st.refused);
        e = why == PS5_RAM_WHY_BUSY ? E_BUSY : why == PS5_RAM_WHY_FULL ? E_FBIG : why == PS5_RAM_WHY_OVERLAP ? E_EXIST : why == PS5_RAM_WHY_NOT_MAPPED ? E_FAULT :
            why == PS5_RAM_WHY_KERNEL_RAM ? 1 : why == PS5_RAM_WHY_CACHE ? E_NOTSUP : E_INVAL;
        lkl_printf("ps5: ram donate refused why=%u at %llx (errno %d)\n", why, PS5_STAT_GET(S.st.last_refusal_va), e);
    } else {
        if (S.n == 0) {                      /* a fresh donation: the last one's arena history is obsolete */
            S.nhist = 0;
            S.hist_lost = 0;
        }
        for (i = 0; i < c.n; i++) {
            S.runs[S.n + i] = c.run[i];
            S.sdk[S.n + i].sdk_offset = c.sdk[i].sdk_offset;
            S.sdk[S.n + i].valid = c.sdk[i].valid;
            S.total += c.run[i].bytes;
        }
        S.n += c.n;
        S.mode = (flags_in & PS5_RAM_F_DMAP) ? 2u : (flags_in & PS5_RAM_F_KLEAVES) ? 1u : 0u;
        PS5_STAT_INC(S.st.donations);
        lkl_printf("ps5: ram donated %llx bytes in %u runs (table: %u runs, %llx bytes)\n", c.bytes, c.n, S.n, S.total);
#ifndef LKL_SMP
        ps5_ptpool_sample("donation");
#endif
    }
    if (total_out)
        *total_out = S.total;
    unlock();
#ifdef LKL_SMP
    if (!e)
        ps5_ptpool_sample("donation");          /* native pool mutex: never under S.lock */
#endif
    __atomic_store_n(&S.donating, 0, __ATOMIC_RELEASE);
    return e;
}

static unsigned dmap_wb_switched(void);

int ps5_ram_exports_live(void);

static void kleaf_forget(void);

int ps5_ram_return(void)
{
    int e = 0;

#ifdef LKL_SMP
    xlock();                            /* exclude a RAMMAP MAP / window operation while the donation table is judged */
#endif
    lock();
    if (S.taken != 0 || bt.lent != 0 || dmap_wb_switched() != 0 || ps5_ptres_active() || ps5_ram_exports_live() != 0) {
        e = E_BUSY;
    } else {
        S.n = 0;
        S.total = 0;
        S.mode = 0;
        kleaf_forget();
        PS5_STAT_INC(S.st.returns);
    }
    unlock();
#ifdef LKL_SMP
    xunlock();
#endif
    return e;
}

static int sdk_lookup_locked(ps5_u64 guest_off, ps5_u64 *sdk_offset, ps5_u64 *pa)
{
    ps5_u64 frame, physical;
    unsigned i, k;

    if (balloon_frames == 0 || guest_off >= S.taken ||
        S.taken - guest_off < PS5_GROUP_BYTES)
        return E_INVAL;
    frame = guest_off / PS5_SLOT_BYTES;
    physical = balloon_frames[frame].pa;
    if ((physical & (PS5_GROUP_BYTES - 1)) != 0)
        return E_INVAL;
    for (k = 0; k < 4; k++)
        if (balloon_frames[frame + k].page != 0 ||
            balloon_frames[frame + k].pa != physical + k * PS5_SLOT_BYTES)
            return E_INVAL;
    for (i = 0; i < S.n; i++)
        if (S.sdk[i].valid && physical >= S.runs[i].pa &&
            physical - S.runs[i].pa <= S.runs[i].bytes - PS5_GROUP_BYTES) {
            *sdk_offset = S.sdk[i].sdk_offset + physical - S.runs[i].pa;
            *pa = physical;
            return 0;
        }
    return E_INVAL;
}

int ps5_ram_sdk_lookup(ps5_u64 guest_off, ps5_u64 *sdk_offset, ps5_u64 *pa)
{
    int result;

    if ((guest_off & (PS5_GROUP_BYTES - 1)) != 0 || sdk_offset == 0 || pa == 0)
        return E_INVAL;
    lock();
    result = sdk_lookup_locked(guest_off, sdk_offset, pa);
    unlock();
    return result;
}


int ps5_ram_balloon_available(void)
{
    int available;

    lock();
    available = S.taken != 0 && bt.g != 0 && balloon_frames != 0;
    unlock();
    return available;
}

static int balloon_check_locked(ps5_u64 frame_index, int inflate)
{
    if ((inflate != 0 && inflate != 1) || S.taken == 0 || frame_index >= S.taken / PS5_SLOT_BYTES)
        return E_INVAL;
    return bt_page_check(&bt, frame_index, inflate);
}

int ps5_ram_balloon_check(ps5_u64 frame_index, int inflate)
{
    int result;

    lock();
    result = balloon_check_locked(frame_index, inflate);
    unlock();
    return result;
}

int ps5_ram_balloon_page(ps5_u64 frame_index, int inflate)
{
    int result;

    lock();
    result = balloon_check_locked(frame_index, inflate);
    if (result == 0) {
        ps5_u64 sdk, pa;
        /* A group on a non-SDK run is counted but never queued for a loan. */
        const int lendable = inflate != 0 && sdk_lookup_locked((frame_index & ~(ps5_u64)3) * PS5_SLOT_BYTES, &sdk, &pa) == 0;

        result = bt_page(&bt, frame_index, inflate, lendable);
    }
    unlock();
    return result;
}

void ps5_ram_balloon_quiesce_begin(void)
{
    lock();
    bt.draining = 1;
    unlock();
}
void lkl_target_ram_quiesce_begin(void)
{
    ps5_ram_balloon_quiesce_begin();
}


int ps5_ram_balloon_get(ps5_u64 requested_off, ps5_u64 *guest_off, ps5_u64 *epoch,
                        ps5_u64 *sdk_offset, ps5_u64 *pa)
{
    ps5_u64 chosen = 0;
    int result = E_BUSY;

    if (guest_off == 0 || epoch == 0 || sdk_offset == 0 || pa == 0 ||
        (requested_off != ~(ps5_u64)0 && (requested_off & (PS5_GROUP_BYTES - 1)) != 0))
        return E_INVAL;
    lock();
    /* The oldest complete group (balloon_track.h). */
    if (bt_pick(&bt, requested_off == ~(ps5_u64)0 ? ~(ps5_u64)0 : requested_off / PS5_GROUP_BYTES, &chosen) == 0 &&
        sdk_lookup_locked(chosen * PS5_GROUP_BYTES, sdk_offset, pa) == 0) {
        *epoch = bt_lend(&bt, chosen);
        *guest_off = chosen * PS5_GROUP_BYTES;
        result = 0;
    }
    unlock();
    if (result == 0)
        lkl_pgown_claim("balloon-lend", *pa, PS5_GROUP_BYTES, PGO_GUEST, PGO_LENT, 0, PGO_HERE);
    return result;
}

int ps5_ram_balloon_put(ps5_u64 guest_off, ps5_u64 epoch)
{
    int result = E_INVAL;
    ps5_u64 lent_pa = 0, lent_sdk;

    if ((guest_off & (PS5_GROUP_BYTES - 1)) != 0 || epoch == 0 || epoch > 0xffffffffu)
        return E_INVAL;
    lock();
    result = bt_put(&bt, guest_off / PS5_GROUP_BYTES, epoch);
    if (result == 0) {
        if (sdk_lookup_locked(guest_off, &lent_sdk, &lent_pa) != 0)
            lent_pa = 0;
    } else {
        result = result == BT_E_BUSY ? E_BUSY : E_INVAL;     /* BUSY: a registered export still maps the group */
    }
    unlock();
    if (result == 0 && lent_pa != 0)
        lkl_pgown_release("balloon-return", lent_pa, PS5_GROUP_BYTES, PGO_LENT, PGO_GUEST, 0, PGO_HERE);
    return result;
}

/* ---- runs: consecutive groups lent as one unit (core/dev/balloon_track.h) ---- */

/* The index of the donated run holding `pa`, and the group's guest offset: frames are filled run by run, in order (ram claim above). */
static int run_of_pa_locked(ps5_u64 pa, unsigned *run, ps5_u64 *guest_off)
{
    ps5_u64 before = 0;
    unsigned r;

    for (r = 0; r < S.n; r++) {
        if (pa >= S.runs[r].pa && pa - S.runs[r].pa < S.runs[r].bytes) {
            if (before + (pa - S.runs[r].pa) >= S.taken)
                return E_INVAL;
            *run = r;
            *guest_off = before + (pa - S.runs[r].pa);
            return 0;
        }
        before += S.runs[r].bytes;
    }
    return E_INVAL;
}

/* One run is lendable when its first and last groups resolve, in ONE donated run (so every group between is consecutive in physical memory and in the SDK's offsets). */
static int balloon_run_ok(void *ctx, bt_u64 first, bt_u32 k)
{
    ps5_u64 sdk0, pa0, sdk1, pa1, off;
    unsigned r0, r1;

    (void)ctx;
    if (sdk_lookup_locked(first * PS5_GROUP_BYTES, &sdk0, &pa0) != 0 ||
        sdk_lookup_locked((first + k - 1) * PS5_GROUP_BYTES, &sdk1, &pa1) != 0)
        return 0;
    if (pa1 - pa0 != (ps5_u64)(k - 1) * PS5_GROUP_BYTES || sdk1 - sdk0 != pa1 - pa0)
        return 0;
    return run_of_pa_locked(pa0, &r0, &off) == 0 && run_of_pa_locked(pa1, &r1, &off) == 0 && r0 == r1;
}

#define LKL_BALLOON_RUN_MAX_GROUPS ((1ull << 30) / PS5_GROUP_BYTES)   /* one run: at most 1 GiB (the largest buffer Mesa 0120 builds from the balloon) */

int ps5_ram_balloon_get_run(ps5_u64 groups, ps5_u64 *guest_off, ps5_u64 *epoch, ps5_u64 *sdk_offset, ps5_u64 *pa)
{
    ps5_u64 first = 0;
    int result = E_BUSY;

    if (guest_off == 0 || epoch == 0 || sdk_offset == 0 || pa == 0 || groups == 0 || groups > 0xffffffffu || groups > LKL_BALLOON_RUN_MAX_GROUPS)
        return E_INVAL;
    lock();
    if (bt_find_run(&bt, (bt_u32)groups, balloon_run_ok, 0, &first) == 0 &&
        sdk_lookup_locked(first * PS5_GROUP_BYTES, sdk_offset, pa) == 0) {
        *epoch = bt_lend_run(&bt, first, (bt_u32)groups);
        *guest_off = first * PS5_GROUP_BYTES;
        result = 0;
    }
    unlock();
    if (result == 0)
        lkl_pgown_claim("balloon-lend-run", *pa, groups * PS5_GROUP_BYTES, PGO_GUEST, PGO_LENT, 0, PGO_HERE);
    return result;
}

int ps5_ram_balloon_put_run(ps5_u64 guest_off, ps5_u64 groups, ps5_u64 epoch)
{
    ps5_u64 lent_pa = 0, lent_sdk;
    int result;

    if ((guest_off & (PS5_GROUP_BYTES - 1)) != 0 || groups == 0 || groups > 0xffffffffu || epoch == 0 || epoch > 0xffffffffu)
        return E_INVAL;
    lock();
    result = bt_put_run(&bt, guest_off / PS5_GROUP_BYTES, (bt_u32)groups, epoch);
    if (result == 0) {
        if (sdk_lookup_locked(guest_off, &lent_sdk, &lent_pa) != 0)
            lent_pa = 0;
    } else {
        result = result == BT_E_BUSY ? E_BUSY : E_INVAL;
    }
    unlock();
    if (result == 0 && lent_pa != 0)
        lkl_pgown_release("balloon-return-run", lent_pa, groups * PS5_GROUP_BYTES, PGO_LENT, PGO_GUEST, 0, PGO_HERE);
    return result;
}

void ps5_ram_balloon_runs(ps5_u64 *longest, ps5_u64 *ready)
{
    bt_u32 l = 0, r = 0;

    lock();
    bt_runs(&bt, &l, &r);
    unlock();
    *longest = l;
    *ready = r;
}

/* LKL_CTL_DMEMPOOL EXPORT_BO of a mapping that lies in a donated run: allowed only when every group of it is a lent balloon group; the export pins them (no PUT while it exists).  Lock held. */
static int balloon_pin_pa_locked(ps5_u64 pa, ps5_u64 bytes, int pin)
{
    ps5_u64 off;
    unsigned r;

    if (bt.g == 0 || balloon_frames == 0 || (pa & (PS5_GROUP_BYTES - 1)) != 0 || (bytes & (PS5_GROUP_BYTES - 1)) != 0 || bytes == 0)
        return E_INVAL;
    if (run_of_pa_locked(pa, &r, &off) != 0 || pa + bytes > S.runs[r].pa + S.runs[r].bytes || off + bytes > S.taken)
        return E_INVAL;
    if (!pin) {
        bt_unpin_range(&bt, off / PS5_GROUP_BYTES, (bt_u32)(bytes / PS5_GROUP_BYTES));
        return 0;
    }
    return bt_pin_range(&bt, off / PS5_GROUP_BYTES, (bt_u32)(bytes / PS5_GROUP_BYTES)) == 0 ? 0 : E_BUSY;
}

ps5_u64 ps5_ram_balloon_floor(void)
{
    ps5_u64 floor;

    lock();
    floor = bt_floor(&bt);
    unlock();
    return floor;
}

unsigned ps5_ram_balloon_lent_count(void)
{
    unsigned count;

    lock();
    count = bt.lent;
    unlock();
    return count;
}

const struct ps5_ram_run *ps5_ram_runs(unsigned *n)
{
    if (n)
        *n = S.n;
    return S.runs;
}

void ps5_ram_stats_get(struct ps5_ram_stats *out)
{
    lock();
#ifdef LKL_SMP
    out->donations = PS5_STAT_GET(S.st.donations);
    out->refused = PS5_STAT_GET(S.st.refused);
    out->returns = PS5_STAT_GET(S.st.returns);
    out->maps = PS5_STAT_GET(S.st.maps);
    out->unmaps = PS5_STAT_GET(S.st.unmaps);
    out->last_refusal = PS5_STAT_GET(S.st.last_refusal);
    out->last_refusal_va = PS5_STAT_GET(S.st.last_refusal_va);
#else
    *out = S.st;
#endif
    out->nruns = S.n;
    out->total = S.total;
    out->taken = S.taken;
    unlock();
}

/* ---- the host_mem hooks (core/host/lkl_host.h) ------------------------------------------------------------------------------------------------- */

int lkl_target_ram_have(unsigned long bytes)
{
    int ok;

    lock();
    ok = S.total != 0 && S.taken == 0 && (ps5_u64)bytes <= S.total;
    unlock();
    return ok;
}

int lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes)
{
    ps5_u64 want = ((ps5_u64)bytes + PS5_GROUP_BYTES - 1) & ~(PS5_GROUP_BYTES - 1), left, i;
    const ps5_u64 groups = want / PS5_GROUP_BYTES;
    struct bt_group *fresh = 0;
    int sdk_needed;
    unsigned r;

    if (groups == 0 || groups > 0xffffffffu)
        return -1;
    lock();
    for (r = 0; r < S.n && !S.sdk[r].valid; r++)
        ;
    sdk_needed = r != S.n;
    unlock();
    if (sdk_needed) {
        fresh = lkl_core_host_ops.mem_alloc(groups * sizeof(*fresh));
        if (fresh == 0)
            return -1;
        for (i = 0; i < groups; i++)
            bt_group_clear(&fresh[i]);
    }
#ifdef LKL_SMP
    xlock();
    if (xcount != 0) {
        xunlock();
        if (fresh != 0)
            lkl_core_host_ops.mem_free(fresh);
        return -1;
    }
#endif
    lock();
    for (r = 0; r < S.n && !S.sdk[r].valid; r++)
        ;
    if (S.taken != 0 || bt.g != 0 || (r != S.n) != sdk_needed ||
        want > S.total || (ps5_u64)nframes * PS5_SLOT_BYTES != want || f == 0) {
        unlock();
#ifdef LKL_SMP
        xunlock();
#endif
        if (fresh != 0)
            lkl_core_host_ops.mem_free(fresh);
        return -1;
    }
    bt_start(&bt, fresh, groups);
#ifdef LKL_SMP
    /* Publishing taken freezes the run table until BOOT gives it back.
     * Filling millions of frames does not need the spin or export lock. */
    S.taken = want;
    unlock();
    xunlock();
#endif
    {
        struct lkl_pgown_run pr[PS5_RAM_MAX_RUNS];

        for (r = 0; r < S.n; r++) {
            pr[r].pa = S.runs[r].pa;
            pr[r].bytes = S.runs[r].bytes;
        }
        lkl_pgown_arm(pr, S.n);
    }
    left = want;
    i = 0;
    for (r = 0; r < S.n && left != 0; r++) {
        ps5_u64 take = S.runs[r].bytes < left ? S.runs[r].bytes : left, o;

        for (o = 0; o < take; o += PS5_SLOT_BYTES, i++) {
            f[i].pa = S.runs[r].pa + o;
            f[i].page = 0;
        }
        lkl_pgown_claim("ram-take", S.runs[r].pa, take, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
        left -= take;
    }
#ifdef LKL_SMP
    lock();
#endif
    balloon_frames = fresh != 0 ? f : 0; /* exact frame table; only SDK-backed donations may lend */
#ifndef LKL_SMP
    S.taken = want;
#endif
    unlock();
    return 0;
}

static void hist_note(ps5_u64 kva, ps5_u64 bytes)
{
    unsigned i;

    lock();
    for (i = 0; i < S.nhist; i++)
        if (S.hist[i].kva == kva && S.hist[i].bytes == bytes) {
            unlock();
            return;
        }
    if (S.nhist < sizeof(S.hist) / sizeof(S.hist[0])) {
        S.hist[S.nhist].kva = kva;
        S.hist[S.nhist].bytes = bytes;
        S.nhist++;
    } else {
        S.hist_lost++;
    }
    unlock();
}

static int kleaf_save(ps5_u64 va, ps5_u64 bytes);
static void kleaf_forget(void);

#define KMAP_BATCH 128u

/* Map the physical run [pa, pa + bytes) at kva (4 KiB aligned) in the kernel pmap, with the core's own page-table writes (ps5_kmap.h): 2 MiB leaves in the KLEAVES view where kva and pa are congruent, 4 KiB PTEs
 * everywhere else.  0, or -1 with what was mapped left for the caller's unmap. */
static int map_run(ps5_u64 kva, ps5_u64 pa, ps5_u64 bytes)
{
    ps5_u64 pas[KMAP_BATCH];
    /* 2 MiB leaves only where the page-table page behind every whole region could be saved (kleaf_save): a leaf whose PDE cannot be restored would hand Sony an empty PDE when the window is freed; those regions get 4 KiB PTEs */
    const int leaves = S.mode == 1 && ((kva - pa) & (LEAF_2M - 1)) == 0 && kleaf_save(kva, bytes);

    lkl_pgown_expect("ram-map", pa, bytes, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
    while (bytes != 0) {
        if (leaves && (kva & (LEAF_2M - 1)) == 0 && (pa & (LEAF_2M - 1)) == 0 && bytes >= LEAF_2M) {
            if (ps5_kmap_leaf2m(kva, pa) != 0)
                return -1;
            kva += LEAF_2M;
            pa += LEAF_2M;
            bytes -= LEAF_2M;
        } else {
            const ps5_u64 region = LEAF_2M - (kva & (LEAF_2M - 1));        /* never across a 2 MiB boundary: the next region may be a leaf */
            const ps5_u64 left = bytes < region ? bytes : region;
            const unsigned n = left / PS5_KMAP_PAGE < KMAP_BATCH ? (unsigned)(left / PS5_KMAP_PAGE) : KMAP_BATCH;
            unsigned i;

            for (i = 0; i < n; i++)
                pas[i] = pa + (ps5_u64)i * PS5_KMAP_PAGE;
            if (ps5_kmap_map(kva, pas, n) != 0)
                return -1;
            kva += (ps5_u64)n * PS5_KMAP_PAGE;
            pa += (ps5_u64)n * PS5_KMAP_PAGE;
            bytes -= (ps5_u64)n * PS5_KMAP_PAGE;
        }
    }
    return 0;
}

int lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes)
{
    ps5_u64 pos = 0, a = off, end = off + bytes;
    unsigned r;
    int rc = 0;

    if (S.taken == 0 || (kva & (PS5_KMAP_PAGE - 1)) != 0 || (off & (PS5_KMAP_PAGE - 1)) != 0 || (bytes & (PS5_KMAP_PAGE - 1)) != 0 || end > S.taken || bytes == 0)
        return -1;
    for (r = 0; r < S.n && a < end; r++) {
        const ps5_u64 rs = pos, re = pos + S.runs[r].bytes;

        pos = re;
        if (a >= re)
            continue;
        {
            const ps5_u64 lo = a > rs ? a : rs, hi = end < re ? end : re;

            if (map_run(kva + (lo - off), S.runs[r].pa + (lo - rs), hi - lo) != 0) {
                rc = -1;
                break;
            }
#ifdef LKL_SMP
            __atomic_add_fetch(&S.st.maps, 1, __ATOMIC_RELAXED);
#else
            PS5_STAT_INC(S.st.maps);
#endif
            hist_note(kva + (lo - off), hi - lo);
            a = hi;
        }
    }
    if (rc == 0)
        ps5_ptpool_sample("ram mapped");
    return rc;
}

/* Map nframes frames by their own physical addresses (RAM that is not donated: the guest's frames come from the page allocator, in any order).  0, or -1 with the pages already mapped left for the caller's unmap. */
int lkl_target_kmap_frames(unsigned long long kva, const struct lkl_ram_frame *f, unsigned long n)
{
    ps5_u64 pas[KMAP_BATCH];

    while (n != 0) {
        const unsigned k = n < KMAP_BATCH ? (unsigned)n : KMAP_BATCH;
        unsigned i;

        for (i = 0; i < k; i++) {
            pas[i] = f[i].pa;
            lkl_pgown_expect("kmap-frame", pas[i], PS5_KMAP_PAGE, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
        }
        if (ps5_kmap_map(kva, pas, k) != 0)
            return -1;
        kva += (ps5_u64)k * PS5_KMAP_PAGE;
        f += k;
        n -= k;
    }
    return 0;
}

void lkl_target_kmap_unmap(unsigned long long kva, unsigned long long bytes)
{
    (void)ps5_kmap_unmap(kva, bytes);
}

/* ---- kernel-pmap views: manual 2 MiB leaf removal (KLEAVES) and the DMAP (mode 2) -------------------------------------------------------------------- */


/* Is [pa, pa + 2 MiB) inside a donated run? (the only physical memory the core may unmap by hand) */
static int pa_in_runs(ps5_u64 pa, ps5_u64 bytes)
{
    unsigned i;

    for (i = 0; i < S.n; i++)
        if (pa >= S.runs[i].pa && pa + bytes <= S.runs[i].pa + S.runs[i].bytes)
            return 1;
    return 0;
}

/* The page-table pages that stood behind the arena's 2 MiB regions before a leaf replaced their PDEs (index = 2 MiB region from the first saved region; 0 = nothing to restore: the PDE was
 * empty already, e.g. orphaned by an earlier core, or the arena is larger than the table). */
#define PS5_SV_PDES 8192u                       /* 16 GiB of arena */
static ps5_u64 sv_pde[PS5_SV_PDES];
static ps5_u64 sv_base;
static unsigned sv_used;

static void kleaf_forget(void)
{
    unsigned i;

    for (i = 0; i < sv_used && i < PS5_SV_PDES; i++)
        sv_pde[i] = 0;
    sv_used = 0;
    sv_base = 0;
}

/* Save the page-table page behind every whole 2 MiB region of [va, va + bytes) before a leaf replaces its PDE.  0 = refused (nothing saved): a region below the first saved one or beyond the table has nowhere to keep
 * its PDE, and a leaf there could only be removed by writing an EMPTY PDE back, which Sony's pmap_enter / pmap_qenter cannot survive once the window is freed; the caller maps such a range with 4 KiB PTEs. */
static int kleaf_save(ps5_u64 va, ps5_u64 bytes)
{
    const ps5_u64 first = (va + LEAF_2M - 1) & ~(LEAF_2M - 1), end = (va + bytes) & ~(LEAF_2M - 1);
    ps5_u64 a;

    if (first >= end)
        return 1;                                                  /* no whole region: no leaf */
    if (sv_used != 0 && first < sv_base)
        return 0;
    if (((end - LEAF_2M) - (sv_used == 0 ? first : sv_base)) >> 21 >= PS5_SV_PDES)
        return 0;
    if (sv_used == 0)
        sv_base = first;
    for (a = first; a < end; a += LEAF_2M) {
        volatile ps5_u64 *pde = ps5_kmap_pde(a);
        const ps5_u64 idx = (a - sv_base) >> 21;
        ps5_u64 e = pde == 0 ? 0 : ld(pde);

        sv_pde[idx] = ((e & PS5_PTE_V) != 0 && (e & PS5_PTE_PS) == 0) ? e : 0;
        if (idx + 1 > sv_used)
            sv_used = (unsigned)idx + 1;
    }
    return 1;
}

static ps5_u64 kleaf_saved(ps5_u64 va, int consume)
{
    const ps5_u64 idx = (va - sv_base) >> 21;
    ps5_u64 e;

    if (sv_used == 0 || va < sv_base || idx >= PS5_SV_PDES)
        return 0;
    e = sv_pde[idx];
    if (consume)
        sv_pde[idx] = 0;
    return e;
}

static int pa_in_leaf(ps5_u64 pa)
{
    return pa_in_runs(pa, LEAF_2M);
}

/*
 * Remove one 2 MiB leaf the core installed in the kernel pmap (ps5_kmap_leaf2m).  The core owns the PDE it wrote: it puts the kernel's own page-table page back (pmap_growkernel pre-creates one per 2 MiB of
 * kernel VA, and kernel_map still believes the range has them; once the window is freed the kernel hands the range to anyone, and the first 4 KiB pmap_enter there on an EMPTY PDE is Sony's "pmap_enter:
 * invalid page directory va=%#lx" panic, 0x8e7c50 -> 0x8e81ba, taken for every kernel VA) and invalidates the region on every CPU.  The core never made Sony account for the leaf (no resident_count, no
 * wire count), so it takes nothing back.  Only a PDE that is a leaf (PS) whose frame lies inside a donated run is touched; anything else is left alone and reported.  0 = removed, 1 = not a leaf of ours.
 */
static int kleaf_remove(ps5_u64 va)
{
    if (ps5_kmap_leaf_restore(va, kleaf_saved(va, 0), pa_in_leaf) != 0)
        return 1;
    (void)kleaf_saved(va, 1);
    return 0;
}

void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes)
{
    ps5_u64 end = kva + bytes;

    if (S.mode == 1) {
        /* 2 MiB leaves may exist in the whole 2 MiB regions of the range: take those out by hand; heads, tails and 4 KiB pages are PTEs */
        ps5_u64 span = kva, a = (kva + LEAF_2M - 1) & ~(LEAF_2M - 1);

        for (; a + LEAF_2M <= end; a += LEAF_2M) {
            if (kleaf_remove(a) == 0) {
                if (a > span)
                    (void)ps5_kmap_unmap(span, a - span);          /* the 4 KiB pages before this leaf */
                span = a + LEAF_2M;
                PS5_STAT_INC(S.st.unmaps);
            }
        }
        if (span < end) {
            (void)ps5_kmap_unmap(span, end - span);
            PS5_STAT_INC(S.st.unmaps);
        }
        return;
    }
    (void)ps5_kmap_unmap(kva, bytes);
    PS5_STAT_INC(S.st.unmaps);
}

/*
 * The DMAP as the guest's RAM (mode 2).  dmap_cover walks the KERNEL page tables for the DMAP address of [pa, pa + bytes) and requires every entry to be present, writable, write-back
 * (PWT/PCD/PAT clear), unmanaged and linear (the walk's physical address equals pa): the read-only check that replaces the dangerous "touch it and see".  It never dereferences the DMAP.
 * 1 = covered; *why / *where tell the first failure.
 */
static int dmap_cover(ps5_u64 pa, ps5_u64 bytes, unsigned *why, ps5_u64 *where)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    ps5_u64 off = 0;

    while (off < bytes) {
        ps5_u64 got = 0, span = 0;
        const ps5_u64 va = (ps5_u64)(unsigned long)ps5_mm_raw_get()->dmap(pa + off);
        const unsigned w = walk_one(kpmap, va, bytes - off, &got, &span);

        if (w != 0 || got != pa + off || span == 0) {
            *why = w != 0 ? w : PS5_RAM_WHY_NOT_PLAIN;
            *where = pa + off;
            return 0;
        }
        off += span;
    }
    return 1;
}

/*
 * DMAP-WB: the DMAP of direct memory is a set of 1 GiB PDPE leaves with PWT|PCD (UNCACHED; console g20 `leaf shift 30`).  RAM through the DMAP needs write-back, so the PDPEs of the donated run are switched
 * (PWT|PCD cleared, under the kernel pmap lock), the translation dropped on every CPU (0x8e2a40) and the caches flushed globally (0x8e3140), and put back by the same steps when the guest's RAM is
 * released (lkl_target_ram_revoke: HALT, failed BOOT, process exit, crash).  A 1 GiB leaf covers its neighbours, so only runs that cover WHOLE, 1 GiB-aligned leaves qualify.  The donor's own view of the
 * pages was write-back already (type-12 direct memory) while this alias was UC: the donor's views are gone before BOOT, so afterwards the DMAP is the ONE mapping, write-back.  No page-table page and no
 * kernel KVA is needed: the cost of a 12 GiB guest in the pool is zero.
 */
#define PS5_DMAP_SW_MAX 16u
static struct {
    ps5_u64 va[PS5_DMAP_SW_MAX], old[PS5_DMAP_SW_MAX];
    unsigned n;
} DW;

/* Memory-type change events for the last-gasp stream (ps5_hwdiag.c ps5_mt_event: PF ring `pf core mt` lines: step, physical range, old/new entry and type, CPU, TSC).  Weak: host tests link without it. */
extern void ps5_mt_event(const char *op, const char *step, unsigned long long pa, unsigned long long bytes, unsigned long long old, unsigned long long nw) __attribute__((weak));
#define MT_EVENT(op, step, pa, bytes, old, nw) do { if (ps5_mt_event) ps5_mt_event(op, step, pa, bytes, old, nw); } while (0)

static unsigned dmap_wb_switched(void)
{
    return DW.n;
}

/* Pointer to the PDPE of a KERNEL va (the DMAP), or 0 when the PML4 slot is empty. */
static volatile ps5_u64 *kpdpe_locate(void *kpmap, ps5_u64 va)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp;
    ps5_u64 e;

    pml4 = *(volatile ps5_u64 *const *)((char *)kpmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    e = ld(&pml4[(va >> 39) & 0x1ff]);
    if ((e & PS5_PTE_SEEN) == 0)
        return 0;
    pdp = (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
    return &pdp[(va >> 30) & 0x1ff];
}

/* 0 = the DMAP of [pa, pa + bytes) is write-back now (switched, or it was); -1 = refused, nothing changed. */
static int dmap_wb_switch(ps5_u64 pa, ps5_u64 bytes)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    void *kpmap = r->kernel_pmap;
    volatile ps5_u64 *pe[PS5_DMAP_SW_MAX];
    ps5_u64 va[PS5_DMAP_SW_MAX], cur[PS5_DMAP_SW_MAX];
    unsigned n = bytes >> 30, i, uc = 0;

    if (DW.n != 0 || bytes == 0 || (pa & (LEAF_1G - 1)) != 0 || (bytes & (LEAF_1G - 1)) != 0 || n > PS5_DMAP_SW_MAX || r->invalidate_cache == 0)
        return -1;
    for (i = 0; i < n; i++) {
        va[i] = (ps5_u64)(unsigned long)r->dmap(pa + ((ps5_u64)i << 30));
        pe[i] = kpdpe_locate(kpmap, va[i]);
        if (pe[i] == 0)
            return -1;
        cur[i] = ld(pe[i]);
        if ((cur[i] & PS5_PTE_V) == 0 || (cur[i] & PS5_PTE_PS) == 0 || (cur[i] & PS5_PTE_RW) == 0 || (cur[i] & PTE_MANAGED) != 0 || (cur[i] & LEAF_1G_FRAME) != pa + ((ps5_u64)i << 30) ||
            (cur[i] & PTE_PAT_LARGE) != 0)
            return -1;
        if ((cur[i] & (PTE_PWT | PTE_PCD)) == (PTE_PWT | PTE_PCD))
            uc++;
        else if ((cur[i] & (PTE_PWT | PTE_PCD)) != 0)
            return -1;                                     /* write-through / UC-minus: not what we know how to restore */
    }
    if (uc == 0)
        return 0;                                          /* already write-back */
    MT_EVENT("dmap-switch", "begin", pa, bytes, cur[0], cur[0] & ~(PTE_PWT | PTE_PCD));
    pmap_lock(kpmap);
    for (i = 0; i < n; i++) {
        if ((cur[i] & (PTE_PWT | PTE_PCD)) != (PTE_PWT | PTE_PCD))
            continue;
        DW.va[DW.n] = va[i];
        DW.old[DW.n] = cur[i];
        DW.n++;
        (void)__atomic_exchange_n((volatile u64a *)pe[i], cur[i] & ~(PTE_PWT | PTE_PCD), __ATOMIC_SEQ_CST);
    }
    pmap_unlock(kpmap);
    MT_EVENT("dmap-switch", "stored", pa, bytes, cur[0], cur[0] & ~(PTE_PWT | PTE_PCD));
    for (i = 0; i < DW.n; i++)
        r->invalidate_4k(kpmap, DW.va[i]);
    MT_EVENT("dmap-switch", "tlb", pa, bytes, cur[0], cur[0] & ~(PTE_PWT | PTE_PCD));
    r->invalidate_cache();
    MT_EVENT("dmap-switch", "flushed", pa, bytes, cur[0], cur[0] & ~(PTE_PWT | PTE_PCD));
    lkl_printf("ps5: ram dmap: %u of %u GiB switched UC -> write-back (pa %llx)\n", DW.n, n, pa);
    return 0;
}

/* Put the switched PDPEs back (UC) and flush: before the pages go back to the system.  Safe to call when nothing is switched. */
static void dmap_wb_restore(void)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    void *kpmap = r->kernel_pmap;
    unsigned i, n = DW.n;

    if (n == 0)
        return;
    MT_EVENT("dmap-restore", "begin", DW.old[0] & LEAF_1G_FRAME, (ps5_u64)n << 30, DW.old[0] & ~(PTE_PWT | PTE_PCD), DW.old[0]);
    pmap_lock(kpmap);
    for (i = 0; i < n; i++) {
        volatile ps5_u64 *pe = kpdpe_locate(kpmap, DW.va[i]);

        if (pe != 0)
            (void)__atomic_exchange_n((volatile u64a *)pe, DW.old[i], __ATOMIC_SEQ_CST);
    }
    pmap_unlock(kpmap);
    MT_EVENT("dmap-restore", "stored", DW.old[0] & LEAF_1G_FRAME, (ps5_u64)n << 30, DW.old[0] & ~(PTE_PWT | PTE_PCD), DW.old[0]);
    for (i = 0; i < n; i++)
        r->invalidate_4k(kpmap, DW.va[i]);
    MT_EVENT("dmap-restore", "tlb", DW.old[0] & LEAF_1G_FRAME, (ps5_u64)n << 30, DW.old[0] & ~(PTE_PWT | PTE_PCD), DW.old[0]);
    if (r->invalidate_cache != 0)
        r->invalidate_cache();                             /* lines of the write-back period must not linger in front of an uncached alias */
    MT_EVENT("dmap-restore", "flushed", DW.old[0] & LEAF_1G_FRAME, (ps5_u64)n << 30, DW.old[0] & ~(PTE_PWT | PTE_PCD), DW.old[0]);
    DW.n = 0;
    lkl_printf("ps5: ram dmap: %u GiB restored to the original (UC) entries\n", n);
}

/* host_mem hook: 1 = the donation does not ask for the DMAP view (use the arena), 0 = RAM [*kva, +bytes) is the DMAP address of the donated frames (nothing to map, nothing to unmap),
 * negative = the DMAP view was asked for but cannot be honoured: BOOT must fail (ENOMEM when the mandatory page-table reserve is unavailable). */
int lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva)
{
    ps5_u64 need = ((ps5_u64)bytes + PS5_GROUP_BYTES - 1) & ~(PS5_GROUP_BYTES - 1), have = 0, expect, res_bytes, res_pa, cover, stack_bytes;
    unsigned i, why = 0;
    ps5_u64 where = 0;
    int ok;

    if (S.mode != 2)
        return 1;
    if (S.n == 0 || S.runs[0].bytes == 0)
        return -1;
    if (!donor_bound(S.dproc)) {             /* detached/unbound since DONATE: nothing would restore the DMAP when the donor exits */
        lkl_printf("ps5: ram direct: the donor is no longer BOUND: DMAP mode refused\n");
        return -1;
    }
    expect = S.runs[0].pa;
    for (i = 0; i < S.n; i++) {
        if (S.runs[i].pa != expect) {
            if (have >= need)
                break;                       /* the contiguous span already covers the guest: later runs are not part of the view */
            lkl_printf("ps5: ram direct: runs are not physically contiguous (run %u at %llx, expected %llx)\n", i, S.runs[i].pa, expect);
            return -1;
        }
        have += S.runs[i].bytes;
        expect += S.runs[i].bytes;
    }
    if (have < need)
        return -1;
    /* The private page-table reserve follows the guest RAM in the contiguous donation.
     * It must be write-back through the DMAP before its pages become hardware tables. */
    res_bytes = ps5_ptres_want(need);
    if (have - need < res_bytes || ps5_ptres_active()) {
        lkl_printf("ps5: ram direct: mandatory page-table reserve unavailable (slack %llx, need %llx, active %d)\n",
                   have - need, res_bytes, ps5_ptres_active());
        return -12;
    }
    res_pa = S.runs[0].pa + need;
    /* What the donation holds beyond the guest and its page tables, inside the same GiB (no further leaf is switched), becomes task stacks (host_stack.c). */
    stack_bytes = (need + res_bytes + LEAF_1G - 1) & ~(LEAF_1G - 1);
    stack_bytes = ((have < stack_bytes ? have : stack_bytes) - need - res_bytes) & ~((ps5_u64)PS5_GROUP_BYTES - 1);
    cover = need + res_bytes + stack_bytes;
    ok = dmap_cover(S.runs[0].pa, cover, &why, &where);
    lkl_printf("ps5: ram direct: %llx bytes at pa %llx (+%llx bytes page-table reserve, +%llx task stacks): DMAP %s (why %u at %llx)\n", need, S.runs[0].pa, res_bytes, stack_bytes, ok ? "covers it" : "DOES NOT cover it", why, where);
    if (!ok) {
        /* UC DMAP (why CACHE): switch whole 1 GiB leaves to write-back for the guest's lifetime, when the donated run covers them */
        ps5_u64 gib = (cover + LEAF_1G - 1) & ~(LEAF_1G - 1);

        if (have < gib) {
            lkl_printf("ps5: ram direct: mandatory reserve needs a whole write-back GiB\n");
            return -12;
        }
        if (why != PS5_RAM_WHY_CACHE || dmap_wb_switch(S.runs[0].pa, gib) != 0) {
            lkl_printf("ps5: ram direct: no write-back switch possible (needs a run of whole, 1 GiB-aligned GiB of UC DMAP leaves)\n");
            return -1;
        }
    }
    {
        struct ps5_ptres_plan plan;
        int pe = ps5_ptres_plan(res_pa, res_bytes, &plan);

        if (pe == 0)
            pe = ps5_ptres_install(&plan);
        if (pe != 0) {
            lkl_printf("ps5: ptres: mandatory reserve installation failed (errno %d)\n", pe);
            dmap_wb_restore();
            return -12;
        }
    }
    {   /* Upper tables (PD/PDP) only come from domain 0: give it a permanent second array, once per boot.  Best effort. */
        int xe = ps5_ptpool_extend0();

        if (xe != 0)
            lkl_printf("ps5: ptpool: domain 0 extension not installed (errno %d)\n", xe);
    }
    lock();
    S.stack_pa = res_pa + res_bytes;
    S.stack_bytes = stack_bytes;
    unlock();
    *kva = (ps5_u64)(unsigned long)ps5_mm_raw_get()->dmap(S.runs[0].pa);
    return 0;
}

int lkl_target_stack_region(unsigned long long *pa, unsigned long long *bytes)
{
    int have;

    lock();
    have = S.taken != 0 && S.stack_bytes != 0;
    if (have) {
        *pa = S.stack_pa;
        *bytes = S.stack_bytes;
    }
    unlock();
    return have;
}

int lkl_target_stack_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes)
{
    ps5_u64 frame[32], off;
    unsigned i, n;

    for (off = 0; off < bytes; off += (ps5_u64)n * PS5_KMAP_PAGE) {
        n = bytes - off < sizeof(frame) / sizeof(frame[0]) * PS5_KMAP_PAGE ? (unsigned)((bytes - off) / PS5_KMAP_PAGE) : (unsigned)(sizeof(frame) / sizeof(frame[0]));
        for (i = 0; i < n; i++)
            frame[i] = pa + off + (ps5_u64)i * PS5_KMAP_PAGE;
        if (n == 0 || ps5_kmap_map(kva + off, frame, n) != 0) {
            (void)ps5_kmap_unmap(kva, off);
            return -1;
        }
    }
    return 0;
}

void lkl_target_stack_unmap(unsigned long long kva, unsigned long long bytes)
{
    (void)ps5_kmap_unmap(kva, bytes);
}

int lkl_target_ram_give_back(void)
{
    struct bt_group *old;

    lock();
    if (bt.lent != 0) {
        unlock();
        return E_BUSY;
    }
    S.taken = 0;
    S.stack_bytes = 0;
    old = bt.g;
    bt_stop(&bt);
    balloon_frames = 0;
    unlock();
    if (old != 0)
        lkl_core_host_ops.mem_free(old);
    lkl_pgown_disarm();
    ps5_ptpool_sample("ram given back");
    return 0;
}

/* The caller's unmap of every mapping of the arena is complete (every leaf is back to the kernel's own page-table page): forget the saved PDEs.  This is NOT part of give_back: the PDEs are needed until the last
 * lkl_target_ram_unmap has restored them, and give_back runs before the release's unmap loop. */
void lkl_target_ram_unmap_done(void)
{
    kleaf_forget();
}

/* ---- LKL_CTL_RAM -------------------------------------------------------------------------------------------------------------------------------- */

extern struct lkl_kimports lkl_core_imports;
extern struct lkl_kabi lkl_core_kabi;
extern void lkl_mm_stats(struct lkl_mm_stats *out) __attribute__((weak));        /* absent in the staged bring-up image (no projector linked): then nothing can be attached */

static void ram_fill(struct lkl_ctl_ram_args *a)
{
    struct ps5_ram_stats st;

    ps5_ram_stats_get(&st);
    a->donated = st.total;
    a->taken = st.taken;
    a->nruns = st.nruns;
    a->why = st.last_refusal;
    a->why_va = st.last_refusal_va;
}

/* ---- LKL_RAM_ARENA: the staged arena self-test on donated runs (no guest) ------------------------------------------------------------------------------ */

static struct {
    ps5_u64 raw, base, bytes;
    int mapped;
    int claimed;                       /* this test took the table's frames (and must give them back) */
    struct lkl_ram_frame *frames;      /* not used: the test works on the runs directly */
} AR;

static int ram_arena_step(unsigned step)
{
    const ps5_u64 want = S.total;
    ps5_u64 g, bad = 0;
    int e = 0;

    lkl_printf("ps5: ram arena step %u: begin (donated %llx bytes in %u runs, view %s)\n", step, S.total, S.n, S.mode == 2 ? "dmap" : S.mode == 1 ? "leaves" : "groups");
    if (S.total == 0)
        return E_INVAL;
    switch (step) {
    case LKL_RAM_ARENA_DMAPWALK: {
        unsigned run, why = 0;
        ps5_u64 where = 0, covered = 0;

        for (run = 0; run < S.n; run++) {
            const int ok = dmap_cover(S.runs[run].pa, S.runs[run].bytes, &why, &where);

            lkl_printf("ps5: ram arena dmapwalk: run %u pa=%llx bytes=%llx dmap va=%llx: %s (why %u at %llx, entry %llx, leaf shift %u)\n", run, S.runs[run].pa, S.runs[run].bytes,
                       (ps5_u64)(unsigned long)ps5_mm_raw_get()->dmap(S.runs[run].pa), ok ? "COVERED" : "not covered", ok ? 0u : why, ok ? 0ull : where, ok ? 0ull : PS5_STAT_GET(last_entry), PS5_STAT_GET(last_lvl));
            if (ok)
                covered += S.runs[run].bytes;
            else
                e = E_INVAL;
        }
        lkl_printf("ps5: ram arena dmapwalk: %llx of %llx bytes covered\n", covered, S.total);
        break;
    }
    case LKL_RAM_ARENA_MAP:
        if (AR.mapped || S.taken != 0)
            return E_BUSY;
        AR.raw = lkl_core_imports.kva_alloc(want + (2ull << 20));
        if (AR.raw == 0)
            return E_NOMEM;
        AR.base = (AR.raw + (2ull << 20) - 1) & ~((2ull << 20) - 1);
        AR.bytes = want;
        lock();
        S.taken = want;                                   /* the table is the arena's while it is mapped (the same claim BOOT makes) */
        unlock();
        AR.claimed = 1;
        e = lkl_target_ram_map(AR.base, 0, want) == 0 ? 0 : E_NOMEM;
        if (e != 0) {
            lkl_target_ram_unmap(AR.base, want);
            kleaf_forget();
            lkl_core_imports.kva_free(AR.raw, want + (2ull << 20));
            AR.raw = 0;
            if (lkl_target_ram_give_back() == 0)
                AR.claimed = 0;
            else
                e = E_BUSY;
        } else {
            AR.mapped = 1;
        }
        break;
    case LKL_RAM_ARENA_TOUCH:
        if (!AR.mapped)
            return E_INVAL;
        for (g = 0; g < AR.bytes; g += PS5_GROUP_BYTES) {
            volatile u64a *p = (volatile u64a *)(AR.base + g);

            *p = 0x5053524d41524e41ull ^ g;
            if (*p != (0x5053524d41524e41ull ^ g))
                bad++;
        }
        lkl_printf("ps5: ram arena touch: %llu groups, %llu mismatches\n", AR.bytes / PS5_GROUP_BYTES, bad);
        e = bad ? E_INVAL : 0;
        break;
    case LKL_RAM_ARENA_DMAP: {
        const struct ps5_mm_raw *r = ps5_mm_raw_get();
        ps5_u64 pos = 0, a = 0;
        unsigned run;

        if (!AR.mapped)
            return E_INVAL;
        for (run = 0; run < S.n; run++) {                 /* one probe per 16 KiB group through the DMAP: the first group of every run, then every 64th */
            for (g = 0; g < S.runs[run].bytes; g += PS5_GROUP_BYTES, a += PS5_GROUP_BYTES) {
                if (g != 0 && ((g / PS5_GROUP_BYTES) & 63) != 0)
                    continue;
                if (*(volatile u64a *)r->dmap(S.runs[run].pa + g) != (0x5053524d41524e41ull ^ a))
                    bad++;
            }
            pos += S.runs[run].bytes;
        }
        (void)pos;
        lkl_printf("ps5: ram arena dmap check: %llu mismatches\n", bad);
        e = bad ? E_INVAL : 0;
        break;
    }
    case LKL_RAM_ARENA_UNMAP:
        if (!AR.mapped)
            return E_INVAL;
        if (bt.lent != 0)
            return E_BUSY;
        lkl_target_ram_unmap(AR.base, AR.bytes);
        kleaf_forget();                                   /* every leaf is restored (kleaf_remove): the saved page-table pages are no longer needed, and the kva_free below hands the range back */
        lkl_core_imports.kva_free(AR.raw, AR.bytes + (2ull << 20));
        AR.mapped = 0;
        AR.raw = 0;
        if (AR.claimed) {
            e = lkl_target_ram_give_back();
            if (e == 0)
                AR.claimed = 0;
        }
        break;
    default:
        return E_INVAL;
    }
    lkl_printf("ps5: ram arena step %u: done rc %d\n", step, e);
    return e;
}

int lkl_target_ram_ctl(void *td, struct lkl_ctl_ram_args *a)
{
    int e = 0;

    switch (a->cmd) {
    case LKL_RAM_DONATE: {
        struct ps5_ram_extent ext[PS5_RAM_MAX_EXTENTS];

        /* 2 MiB leaves in the KERNEL pmap are refused for good: Sony's pmap_remove of such a leaf ends in `pmap_remove_kernel_pde` (0x8f7650, FreeBSD's routine), which re-installs the page-table
         * page that existed before the leaf was made and panics "pmap_remove_kernel_pde: Missing pt page." (0x8f77b1) when the kernel pmap's page-table-page tree has none: the physical-range mapper
         * (0x8f2d80) makes a leaf without keeping one.  Console proof: ladder rung d0e (leaf donation, UNMAP of the arena never returned; docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 12). */
        if (a->flags & LKL_RAM_F_LEAVES) {
            lkl_printf("ps5: ram donate: 2 MiB leaves in the kernel pmap are not supported (their removal panics: pmap_remove_kernel_pde)\n");
            e = E_NOTSUP;
            break;
        }
        void *vm, *proc;
        ps5_u64 total = 0;
        unsigned i;

        if (a->count == 0 || a->count > PS5_RAM_MAX_EXTENTS) {
            e = LKL_EINVAL;
            break;
        }
        for (i = 0; i < a->count; i++) {
            ext[i].va = a->ext[i].va;
            ext[i].len = a->ext[i].len;
            ext[i].sdk_offset = a->ext[i].sdk_offset;
            ext[i].sdk_valid = a->ext[i].sdk_valid;
        }
        proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
        for (i = 0; i < a->count; i++)
            if (ext[i].sdk_valid && !donor_bound(proc)) {
                e = E_ACCES;
                break;
            }
        if (e != 0)
            break;
        if ((a->flags & LKL_RAM_F_DMAP) != 0 && !donor_bound(proc)) {
            lkl_printf("ps5: ram donate: DMAP mode refused: the donor is not BOUND (attach with FLAG_BIND: its process_exit handler restores the DMAP before the kernel frees the donated memory)\n");
            e = E_ACCES;
            break;
        }
        vm = lkl_core_imports.vmspace_acquire_ref(proc);
        if (vm == 0) {
            e = LKL_EINVAL;
            break;
        }
        ps5_own_learn((char *)vm + lkl_core_kabi.vmspace_vm_pmap);   /* the donor's pmap: live Sony PML4E / PDPE / PDE to copy the flag bits of our tables from (ps5_ownpt.h) */
        e = ps5_ram_donate((char *)vm + lkl_core_kabi.vmspace_vm_pmap, ext, a->count, ((a->flags & LKL_RAM_F_DMAP) ? PS5_RAM_F_DMAP : 0) | ((a->flags & LKL_RAM_F_KLEAVES) ? PS5_RAM_F_KLEAVES : 0), &total);
        lkl_core_imports.vmspace_free(vm);
        if (e == 0 && (a->flags & LKL_RAM_F_DMAP) != 0)
            S.dproc = proc;
        break;
    }
    case LKL_RAM_RETURN:
        e = ps5_ram_return();
        break;
    case LKL_RAM_ARENA:
        e = ram_arena_step(a->count);
        break;
    case LKL_RAM_PROBE: {
        void *vm, *proc;
        unsigned i;

        proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
        vm = lkl_core_imports.vmspace_acquire_ref(proc);
        if (vm == 0) {
            e = LKL_EINVAL;
            break;
        }
        for (i = 0; i < a->count && i < 8; i++) {
            ps5_u64 pa = 0;

            if ((a->ext[i].va & (PS5_GROUP_BYTES - 1)) != 0) {
                a->lvl[i] = 0; a->pte[i] = 0; a->ext[i].len = 0;
                continue;
            }
            probe_one((char *)vm + lkl_core_kabi.vmspace_vm_pmap, a->ext[i].va, &a->lvl[i], &a->pte[i], &pa);
            a->ext[i].len = pa;
        }
        lkl_core_imports.vmspace_free(vm);
        break;
    }
    default:
        break;
    }
    ram_fill(a);
    return e;
}

/* ---- exports (LKL_CTL_RAMMAP): guest RAM into the caller's own pmap ---------------------------------------------------------------------------------- */

static void xlock(void)
{
    while (__atomic_exchange_n(&xbusy, 1, __ATOMIC_ACQUIRE))
#ifdef LKL_SMP
        (void)lki->_sleep(&xbusy, 0, 0, "lklram", 4294967ll, 0, 0);
#else
        ;
#endif
}

static void xunlock(void)
{
    __atomic_store_n(&xbusy, 0, __ATOMIC_RELEASE);
}

static int xtry(void)
{
    return __atomic_exchange_n(&xbusy, 1, __ATOMIC_ACQUIRE) == 0;
}

/* Is the group at va mapped in the pmap at all?  (Any kind of mapping: a refused-as-not-plain one is still a mapping.) */
static int va_present(void *pmap, ps5_u64 va)
{
    ps5_u64 pa, span;

    if (S.probe)
        return S.probe(pmap, va);
    return walk_one(pmap, va & ~(PS5_GROUP_BYTES - 1), PS5_GROUP_BYTES, &pa, &span) != PS5_RAM_WHY_NOT_MAPPED;
}

void ps5_ram_set_probe(int (*present)(void *pmap, ps5_u64 va))
{
    S.probe = present;
}

void ps5_ram_set_donor_free(void (*fn)(void))
{
    S.donor_free = fn;
}

/* ---- windows: 1 GiB of the caller's address space whose PDPE is ours (ps5_ownpt.h) -------------------------------------------------------------------------- */
static struct rwin {
    struct ps5_own own;                              /* own.pmap == 0: the slot is free */
    void *vm;                                        /* the vmspace reference the window holds: Sony tears a vm_map down only when the last reference goes, and ours goes AFTER the PDPE is restored */
} W[LKL_RAMMAP_MAX_WINDOWS];

static struct rwin *window_find(const void *pmap, ps5_u64 va, ps5_u64 bytes)
{
    unsigned i;

    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS; i++)
        if (W[i].own.pmap == pmap && va >= W[i].own.base && va - W[i].own.base < W[i].own.span && bytes <= W[i].own.span - (va - W[i].own.base))
            return &W[i];
    return 0;
}

/* The BOOT-concurrent RAMMAP self-test runs while the core is still BOOTING:
 * GPU initialization waits for its answer before BOOT can become RUNNING.
 * dev_up is published only after RAM reservation has finished populating the
 * frame table; booted alone is set too early, before that reservation starts. */
static int rammap_guest_ready(void)
{
#ifdef LKL_SMP
    const ps5_u32 state = lkl_ld32(&lkl_keep.state);

    return (state == LKL_STATE_RUNNING ||
            (state == LKL_STATE_BOOTING && lkl_ld32(&lkl_keep.booted) && lkl_ld32(&lkl_keep.dev_up))) &&
           lkl_ram_frame != 0 && lkl_ram_nframes != 0;
#else
    return lkl_ram_frame != 0 && lkl_ram_nframes != 0;
#endif
}

/* A slot goes away without touching any PTE (the window's tables are released wholesale, or ps5_own_unmap already cleared them). */
static void export_forget(unsigned i)
{
    ps5_u32 *pp = &xhead[xbucket(X[i].pmap, X[i].va)];

    while (*pp != 0 && *pp != i + 1u)                /* unlink from its bucket */
        pp = &X[*pp - 1u].next;
    if (*pp != 0)
        *pp = X[i].next;
    __atomic_store_n(&xbytes, xbytes - X[i].bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&xcount, xcount - 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&xforgets_total, xforgets_total + 1u, __ATOMIC_RELAXED);
    X[i].live = 0;
    X[i].next = xfree;
    xfree = i + 1u;
}

/* The window's vm_map entry belongs to the CORE: an object-less entry with protection NONE and maximum protection NONE, exactly the placeholder core/proc makes for an endpoint (a fault on it FAILS with
 * KERN_PROTECTION_FAILURE, it is not MAP_NOFAULT).  Inserting it proves the range is free (a reservation or any mapping of the caller's = KERN_NO_SPACE = EEXIST, nothing happens), keeps every other mmap away,
 * makes mprotect / madvise / fork-copy of the range no-ops for Sony's pmap (nothing writable, no object), and means no page fault in an untouched gap can ever make Sony walk into our tables (pmap_enter is
 * only reached from a successful fault).  The window's PTEs are hardware PTEs and need no entry.  The caller must never munmap / mremap the range while the window is open: that alone can still make Sony
 * walk our tables.  insert != 0 adds, 0 removes (called only after the PDPE is restored). */
static int window_entry(void *vm, ps5_u64 va, int insert)
{
    void *map = (char *)vm + lkl_core_kabi.vmspace_vm_map;
    int kr;

    if (!insert) {
        kr = lkl_core_imports.vm_map_remove(map, va, va + LKL_RAMMAP_WINDOW_BYTES);
        if (kr != 0)
            lkl_printf("ps5: ram window %llx: vm_map_remove of its entry answered %d (the entry stays; Sony's tables are consistent)\n", va, kr);
        return kr;
    }
    lkl_core_imports.vm_map_lock_(map, "lkl", 0);
    kr = lkl_core_imports.vm_map_insert(map, 0, 0, va, va + LKL_RAMMAP_WINDOW_BYTES, 0, 0, 0);
    lkl_core_imports.vm_map_unlock_(map, "lkl", 0);
    return kr == 0 ? 0 : (kr == 3 /* KERN_NO_SPACE */ ? E_EXIST : E_NOMEM);
}

/* xlock held.  The order is the safety argument: the PDPE goes back to empty and every CPU is told (ps5_own_release), THEN the tables are freed, THEN (keep == 0) the vm entry goes, THEN the vmspace reference goes (after
 * which Sony may tear the address space down: it finds Sony's own empty PDPE, never our page directory).  keep != 0 (HALT) leaves the empty entry and the reference PARKED in the slot: the next OPEN of the same window
 * reuses them, so the caller's VA is never free between two boots; process exit and FINI end the parking (ps5_ram_drop_parked). */
static unsigned window_drop(struct rwin *w, int keep)
{
    unsigned i, n = 0;
    int e;

    for (i = 0; i < PS5_RAM_MAX_EXPORTS; i++)
        if (X[i].live && X[i].pmap == w->own.pmap && X[i].va >= w->own.base && X[i].va - w->own.base < w->own.span) {
            export_forget(i);
            n++;
        }
    e = ps5_own_release(&w->own);
    if (e != 0)
        lkl_printf("ps5: ram window %llx: the anchor entry had been lost or a table that is not ours hung under it (errno %d): only pages that were still ours were freed, nothing was written through it\n", w->own.base, e);
    if (w->vm != 0 && !keep) {
        (void)window_entry(w->vm, w->own.base, 0);          /* the PDPE is Sony's empty one again and every CPU is told: now the vm entry may go (Sony's pmap_remove over it finds nothing) */
        lkl_core_imports.vmspace_free(w->vm);
        w->vm = 0;
    }
    return n;
}

/* End the parking of every window slot: the entries go and the vmspace references are dropped.  Process exit (the controller's process_exit handler) and FINI. */
void ps5_ram_drop_parked(void)
{
    unsigned i;

    xlock();
    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS; i++)
        if (W[i].own.pmap == 0 && W[i].vm != 0) {
            (void)window_entry(W[i].vm, W[i].own.base, 0);
            lkl_core_imports.vmspace_free(W[i].vm);
            W[i].vm = 0;
        }
    xunlock();
}

int ps5_ram_window_open(void *pmap, void *vm, ps5_u64 va)
{
    unsigned i, parked = LKL_RAMMAP_MAX_WINDOWS;
    int e;

    if (pmap == 0 || vm == 0 || (va & (LKL_RAMMAP_WINDOW_BYTES - 1)) != 0 || va + LKL_RAMMAP_WINDOW_BYTES < va || va + LKL_RAMMAP_WINDOW_BYTES > USER_END)
        return E_INVAL;
    if (!xtry())
        return E_BUSY;
    if (!rammap_guest_ready()) {
        xunlock();
        return LKL_ENXIO;
    }
    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS; i++) {
        if (W[i].own.pmap == pmap && W[i].own.base == va) {
            xunlock();
            return E_EXIST;
        }
        if (W[i].own.pmap == 0 && W[i].vm != 0 && W[i].own.base == va && (char *)W[i].vm + lkl_core_kabi.vmspace_vm_pmap == (char *)pmap)
            parked = i;                                      /* the entry of this very window survived a HALT: re-open into it */
    }
    if (parked != LKL_RAMMAP_MAX_WINDOWS) {
        i = parked;
        e = ps5_own_install(&W[i].own, pmap, va, 3);
        if (e == 0) {
            __atomic_add_fetch(&g_win_open, 1, __ATOMIC_RELAXED);
            lkl_core_imports.vmspace_free(vm);               /* the slot already holds its reference: the one this call took is surplus */
        }
        else
            lkl_printf("ps5: ram window: %llx of pmap %p refused (errno %d)\n", va, pmap, e);
        xunlock();
        return e;
    }
    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS && (W[i].own.pmap != 0 || W[i].vm != 0); i++)
        ;
    if (i == LKL_RAMMAP_MAX_WINDOWS) {
        xunlock();
        return E_NOMEM;
    }
    e = window_entry(vm, va, 1);
    if (e == 0) {
        e = ps5_own_install(&W[i].own, pmap, va, 3);
        if (e == 0) {
            __atomic_add_fetch(&g_win_open, 1, __ATOMIC_RELAXED);
            W[i].vm = vm;
        } else
            (void)window_entry(vm, va, 0);                  /* nothing hangs off the PDPE: the entry goes again */
    }
    if (e != 0)
        lkl_printf("ps5: ram window: %llx of pmap %p refused (errno %d)\n", va, pmap, e);
    xunlock();
    return e;
}

int ps5_ram_window_close(void *pmap, ps5_u64 va)
{
    struct rwin *w;
    int e = E_NOENT;

    xlock();
    w = window_find(pmap, va, 1);
    if (w != 0 && w->own.base == va) {
        const unsigned n = window_drop(w, 0);                /* an explicit close gives the VA back too */

        if (n != 0)
            lkl_printf("ps5: ram window %llx closed with %u mapping(s) still live\n", va, n);
        e = 0;
        __atomic_add_fetch(&g_win_close, 1, __ATOMIC_RELAXED);
    }
    xunlock();
    return e;
}

int ps5_ram_export_map(void *pmap, ps5_u64 va, const struct ps5_ram_seg *seg, unsigned n, unsigned prot)
{
    ps5_u64 total = 0, cur;
    ps5_u64 pa[128];
    struct rwin *w;
    unsigned i, slot, k;
    int e = 0;

    if (pmap == 0 || seg == 0 || n == 0 || n > LKL_RAMMAP_MAX_SEGS || (va & (PS5_OWN_PAGE_BYTES - 1)) != 0 || (prot != PS5_ACC_R && prot != (PS5_ACC_R | PS5_ACC_W)))
        return E_INVAL;
    if (!xtry())
    {
        __atomic_add_fetch(&g_ref_busy, 1, __ATOMIC_RELAXED);
        return E_BUSY;
    }
    /* HALT closes admission by changing state before revocation.  xbusy pins the frame table and the windows until any already admitted MAP ends. */
    if (!rammap_guest_ready()) {
        xunlock();
        return LKL_ENXIO;
    }
    for (i = 0; i < n; i++) {
        const ps5_u64 limit = (ps5_u64)lkl_ram_nframes * PS5_SLOT_BYTES;

        if ((seg[i].frame_off & (PS5_SLOT_BYTES - 1)) != 0 || (seg[i].len & (PS5_SLOT_BYTES - 1)) != 0 || seg[i].len == 0 ||
            seg[i].frame_off + seg[i].len < seg[i].frame_off || seg[i].frame_off + seg[i].len > limit || total + seg[i].len < total) {
            xunlock();
            return E_INVAL;
        }
        total += seg[i].len;
    }
    if (va + total < va || va + total > USER_END) {
        xunlock();
        return E_INVAL;
    }
    w = window_find(pmap, va, total);
    if (w == 0) {
        xunlock();
        return E_NOENT;                                                /* no open window of this process holds the range */
    }
    if (xfind(pmap, va) >= 0) {
        xunlock();
        return E_EXIST;
    }
    if (!xslot_peek(&slot) || xbytes + total > ps5_ram_export_cap) {   /* every slot is in use / the byte budget (real bytes) */
        xunlock();
        __atomic_add_fetch(&g_ref_nomem, 1, __ATOMIC_RELAXED);
        return E_NOMEM;
    }
    cur = va;
    for (i = 0; i < n && e == 0; i++) {
        ps5_u64 off = seg[i].frame_off, left = seg[i].len / PS5_SLOT_BYTES;

        while (left != 0 && e == 0) {
            const unsigned c = left > 128 ? 128u : (unsigned)left;

            for (k = 0; k < c; k++)
                pa[k] = lkl_ram_frame[off / PS5_SLOT_BYTES + k].pa;
            for (k = 0; k < c; k++)
                lkl_pgown_expect("rammap-export", pa[k], PS5_SLOT_BYTES, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
            e = ps5_own_map(&w->own, cur, pa, c, prot);
            if (e != 0)
                break;
            cur += (ps5_u64)c * PS5_SLOT_BYTES;
            off += (ps5_u64)c * PS5_SLOT_BYTES;
            left -= c;
        }
    }
    if (e != 0) {
        if (cur > va)
            (void)ps5_own_unmap(&w->own, va, cur - va);                /* all or nothing */
        xunlock();
        return e == E_NOMEM || e == E_EXIST || e == E_NODEV ? e : E_INVAL;
    }
    xslot_commit(slot, pmap, va, total);
    xunlock();
    {
        static ps5_u32 nlog;                                           /* thousands of small exports: log the first ones only */

        if (__atomic_add_fetch(&nlog, 1, __ATOMIC_RELAXED) <= 16u)
            lkl_printf("ps5: ram export: %llx bytes of guest RAM mapped at %llx in pmap %p (%s)\n", total, va, pmap, prot & PS5_ACC_W ? "rw" : "ro");
    }
    return 0;
}

int ps5_ram_export_unmap(void *pmap, ps5_u64 va)
{
    int i, e = E_INVAL;

    xlock();
    i = xfind(pmap, va);
    if (i >= 0) {
        struct rwin *w = window_find(pmap, X[i].va, X[i].bytes);

        if (w != 0)
            (void)ps5_own_unmap(&w->own, X[i].va, X[i].bytes);
        export_forget((unsigned)i);
        e = 0;
    }
    xunlock();
    return e;
}

void ps5_ram_revoke_exports(void)
{
    unsigned i, n = 0, nw = 0;

    xlock();
    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS; i++)
        if (W[i].own.pmap != 0) {
            n += window_drop(&W[i], 1);
            nw++;
        }
    xunlock();
    if (nw != 0)
        lkl_printf("ps5: ram export: %u window(s) closed, %u mapping(s) of guest RAM revoked\n", nw, n);
}

void ps5_ram_export_totals(ps5_u64 *bytes, unsigned *n)
{
    if (bytes)                                       /* no lock: a MAP holds it across its whole pmap walk; a counter read is a snapshot either way */
        *bytes = __atomic_load_n(&xbytes, __ATOMIC_RELAXED);
    if (n)
        *n = __atomic_load_n(&xcount, __ATOMIC_RELAXED);
}

void ps5_ram_export_ops(ps5_u64 *maps, ps5_u64 *forgets)
{
    *maps = __atomic_load_n(&xmaps_total, __ATOMIC_RELAXED);
    *forgets = __atomic_load_n(&xforgets_total, __ATOMIC_RELAXED);
}

void ps5_ram_gauges_get(struct ps5_ram_gauges *g)
{
    ps5_u64 xb = 0, db = 0;
    unsigned xn = 0, nw = 0, np = 0, ds = 0, held;

    ps5_ram_export_totals(&xb, &xn);
    ps5_ram_window_totals(&nw, 0);
    ps5_dmem_totals(&db, &np, &ds);
    lock();
    held = bt.inflated_pages > 4u * bt.lent ? bt.inflated_pages - 4u * bt.lent : 0;
    g->balloon_inflated = bt.inflated_pages;
    g->balloon_lent_pages = 4u * bt.lent;
    g->balloon_held_unlent = held;
    unlock();
    g->map_bytes = xb;
    g->map_slots = xn;
    g->map_hw_bytes = __atomic_load_n(&g_hw_bytes, __ATOMIC_RELAXED);
    g->map_hw_slots = __atomic_load_n(&g_hw_slots, __ATOMIC_RELAXED);
    g->refused_nomem = __atomic_load_n(&g_ref_nomem, __ATOMIC_RELAXED);
    g->refused_busy = __atomic_load_n(&g_ref_busy, __ATOMIC_RELAXED);
    g->windows = nw;
    g->win_opens = __atomic_load_n(&g_win_open, __ATOMIC_RELAXED);
    g->win_closes = __atomic_load_n(&g_win_close, __ATOMIC_RELAXED);
    g->dmem_bytes = db;
    g->dmem_pools = np;
    g->dmem_slots = ds;
}

int ps5_ram_exports_live(void)
{
    unsigned n = 0;

    ps5_ram_export_totals(0, &n);
    return (int)n;
}

void ps5_ram_window_totals(unsigned *windows, unsigned *pt_pages)
{
    unsigned i, nw = 0, pp = 0;

    for (i = 0; i < LKL_RAMMAP_MAX_WINDOWS; i++)                     /* no lock: a snapshot, like the byte counter */
        if (__atomic_load_n(&W[i].own.pmap, __ATOMIC_RELAXED) != 0) {
            nw++;
            pp += __atomic_load_n(&W[i].own.pages, __ATOMIC_RELAXED);
        }
    if (windows)
        *windows = nw;
    if (pt_pages)
        *pt_pages = pp;
}

extern int lkl_mm_ptres_quiesce(void) __attribute__((weak));       /* mm_proj_target.inc; absent where no projector is linked */

/* The private page-table reserve goes away with the guest: every guest pmap is pointed back at Sony's pool and emptied (the guest is stopped), then the record is emptied when all its pages are back.  0 = no reserve
 * (any more); 16 = pages are still in use by a pmap that is not ours to empty: the record STAYS registered (nothing frees the memory behind it) and the caller must retry (ps5_exit.c waits, RETURN refuses). */
int ps5_ram_ptres_release(void)
{
    int e;

    ps5_ram_revoke_exports();             /* the windows hold reserve pages and Sony-visible PDPEs: they go first, whoever called (HALT, the exit handler's retry loop, RETURN) */
    if (!ps5_ptres_active())
        return 0;
#ifdef LKL_SMP
    ps5_ptres_close();                    /* no new private allocations before scanning registered pmaps */
#endif
    /* Without the projector's successful pmap walk, even an apparently full
     * free list cannot prove no live pmap still references these pages. */
    if (lkl_mm_ptres_quiesce == 0 || lkl_mm_ptres_quiesce() < 0) {
        lkl_printf("ps5: ptres: pmap quiescence unproven; reserve remains registered\n");
        return 16;
    }
    e = ps5_ptres_remove();
    if (e != 0)
        lkl_printf("ps5: ptres: %u pages are still in use after the guest's pmaps were emptied: the reserve stays registered\n", ps5_ptres_free() == 0xffffffffu ? 0u : ps5_ptres_free());
    return e;
}

void lkl_target_ram_revoke(void)
{
    ps5_ram_revoke_exports();                /* FIRST: every RAMMAP window's PDPE goes back to Sony's empty entry, is invalidated on every CPU, and its table pages return to the reserve; only then may the reserve go (ps5_ptres_remove refuses while a page is out) */
    (void)ps5_ram_ptres_release();            /* before anything frees or restores the memory behind it */
    ps5_dmem_drop_all();                     /* the controller's pools: no slot may resolve a pool page once the guest's memory goes back */
    dmap_wb_restore();                       /* the guest's RAM is about to be released: the DMAP alias goes back to what the kernel had */
    ps5_ram_quiesce_reset();                 /* the mappings are gone: the barrier's armed process is forgotten (a later BOOT arms again) */
}

/* ---- the HALT barrier (LKL_RAMMAP_QUIESCE_*, include/lkl_core_abi.h) ---- */
static struct {
    unsigned armed, state;          /* state bits: LKL_RAMMAP_Q_REQUESTED | _DONE | _FAILED */
    void *pmap;                     /* the armed process's pmap */
    unsigned skip;                  /* the controller is exiting: HALT must not wait for a process that is being destroyed */
} Q;

static unsigned export_count_pmap(void *pmap)
{
    unsigned i, n = 0;

#ifndef LKL_SMP
    xlock();
#endif
    for (i = 0; i < PS5_RAM_MAX_EXPORTS; i++)
        if (X[i].live && X[i].pmap == pmap)
            n++;
#ifndef LKL_SMP
    xunlock();
#endif
    return n;
}

void ps5_ram_quiesce_skip(int on)
{
    __atomic_store_n(&Q.skip, on ? 1u : 0u, __ATOMIC_SEQ_CST);
}

void ps5_ram_quiesce_reset(void)
{
#ifdef LKL_SMP
    xlock();
    __atomic_store_n(&Q.armed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&Q.state, 0, __ATOMIC_RELEASE);
    Q.pmap = 0;
    __atomic_store_n(&Q.skip, 0, __ATOMIC_RELEASE);
    xunlock();
#else
    Q.armed = Q.state = 0;
    Q.pmap = 0;
    Q.skip = 0;
#endif
}

/* One poll of HALT's barrier: 0 = the RAM may be released (not armed, no mapping left, the process is exiting, or it answered DONE), else EBUSY (REQUESTED is set so the process sees it). */
int lkl_target_ram_quiesce(void)
{
    unsigned n;
    if (ps5_ram_balloon_lent_count() != 0)
        return LKL_EBUSY; /* neither HALT nor donor return can outrun a GPU mapping */

#ifdef LKL_SMP
    unsigned state, report = 0;

    xlock();
    if (!__atomic_load_n(&Q.armed, __ATOMIC_RELAXED) || __atomic_load_n(&Q.skip, __ATOMIC_ACQUIRE)) {
        xunlock();
        return 0;
    }
    n = export_count_pmap(Q.pmap);
    state = __atomic_load_n(&Q.state, __ATOMIC_RELAXED);
    if (n == 0)
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_DONE, __ATOMIC_RELEASE);
    else if (!(state & LKL_RAMMAP_Q_REQUESTED) || (state & LKL_RAMMAP_Q_FAILED)) {
        report = !(state & LKL_RAMMAP_Q_REQUESTED);
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_REQUESTED, __ATOMIC_RELEASE);
    }
    xunlock();
    if (report)
        lkl_printf("ps5: ram export: HALT asks the armed process to quiesce (%u mapping(s) live)\n", n);
    return n ? LKL_EBUSY : 0;
#else
    if (!__atomic_load_n(&Q.armed, __ATOMIC_ACQUIRE) || __atomic_load_n(&Q.skip, __ATOMIC_ACQUIRE))
        return 0;
    n = export_count_pmap(Q.pmap);
    if (n == 0) {
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_DONE, __ATOMIC_RELEASE);          /* nothing mapped: nothing can be accessed any more */
        return 0;
    }
    if (!(__atomic_load_n(&Q.state, __ATOMIC_ACQUIRE) & LKL_RAMMAP_Q_REQUESTED)) {
        lkl_printf("ps5: ram export: HALT asks the armed process to quiesce (%u mapping(s) live)\n", n);
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_REQUESTED, __ATOMIC_RELEASE);
    } else if (__atomic_load_n(&Q.state, __ATOMIC_ACQUIRE) & LKL_RAMMAP_Q_FAILED) {
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_REQUESTED, __ATOMIC_RELEASE);      /* retried: it may try again */
    }
    return LKL_EBUSY;
#endif
}

static int quiesce_ctl(void *pmap, unsigned cmd)
{
    if (cmd == LKL_RAMMAP_QUIESCE_ARM) {
        if (Q.armed && Q.pmap != pmap)
            return LKL_EPERM;                           /* one armed process at a time */
        Q.pmap = pmap;
#ifdef LKL_SMP
        __atomic_store_n(&Q.state, 0, __ATOMIC_RELAXED);
#else
        Q.state = 0;
#endif
        __atomic_store_n(&Q.armed, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    if (!Q.armed || Q.pmap != pmap)
        return LKL_EPERM;
    if (cmd == LKL_RAMMAP_QUIESCE_DONE) {
        if (export_count_pmap(pmap) != 0)
            return LKL_EBUSY;                           /* the proof: nothing may still be mapped */
        __atomic_store_n(&Q.state, LKL_RAMMAP_Q_DONE, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&Q.state, (__atomic_load_n(&Q.state, __ATOMIC_ACQUIRE) & LKL_RAMMAP_Q_REQUESTED) | LKL_RAMMAP_Q_FAILED, __ATOMIC_RELEASE);
    return 0;
}

int lkl_target_rammap_ctl(void *td, struct lkl_ctl_rammap_args *a)
{
    int e = 0;

    switch (a->cmd) {
    case LKL_RAMMAP_QUIESCE_ARM:
    case LKL_RAMMAP_QUIESCE_DONE:
    case LKL_RAMMAP_QUIESCE_FAIL: {
        void *vm, *proc;

        proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
        vm = lkl_core_imports.vmspace_acquire_ref(proc);
        if (vm == 0) {
            e = LKL_EINVAL;
            break;
        }
#ifdef LKL_SMP
        xlock();
        if (a->cmd == LKL_RAMMAP_QUIESCE_ARM && !rammap_guest_ready())
            e = LKL_ENXIO;
        else
#endif
        e = quiesce_ctl((char *)vm + lkl_core_kabi.vmspace_vm_pmap, a->cmd);
#ifdef LKL_SMP
        xunlock();
#endif
        lkl_core_imports.vmspace_free(vm);
        break;
    }
    case LKL_RAMMAP_MAP:
    case LKL_RAMMAP_UNMAP:
    case LKL_RAMMAP_WINDOW_OPEN:
    case LKL_RAMMAP_WINDOW_CLOSE: {
        void *vm, *proc, *pmap;

        proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
        vm = lkl_core_imports.vmspace_acquire_ref(proc);
        if (vm == 0) {
            e = LKL_EINVAL;
            break;
        }
        pmap = (char *)vm + lkl_core_kabi.vmspace_vm_pmap;
        ps5_own_learn(pmap);                                        /* the controller's own pmap holds live Sony tables: the flag bits of the ones we hang in are copied from them */
        if (a->cmd == LKL_RAMMAP_MAP) {
            struct ps5_ram_seg seg[LKL_RAMMAP_MAX_SEGS];
            unsigned i;

            for (i = 0; i < a->count && i < LKL_RAMMAP_MAX_SEGS; i++) {
                seg[i].frame_off = a->seg[i].frame_off;
                seg[i].len = a->seg[i].len;
            }
            e = ps5_ram_export_map(pmap, a->va, seg, a->count, a->flags & LKL_RAMMAP_F_WRITE ? (PS5_ACC_R | PS5_ACC_W) : PS5_ACC_R);
            lkl_core_imports.vmspace_free(vm);
        } else if (a->cmd == LKL_RAMMAP_UNMAP) {
            e = ps5_ram_export_unmap(pmap, a->va);
            lkl_core_imports.vmspace_free(vm);
        } else if (a->cmd == LKL_RAMMAP_WINDOW_CLOSE) {
            e = ps5_ram_window_close(pmap, a->va);
            lkl_core_imports.vmspace_free(vm);
        } else if (!donor_bound(proc)) {
            e = E_PERM;                                             /* only the process whose process_exit handler restores the PDPE before Sony can walk its address space */
            lkl_printf("ps5: ram window refused: the caller is not the bound controller process\n");
            lkl_core_imports.vmspace_free(vm);
        } else {
            e = ps5_ram_window_open(pmap, vm, a->va);
            if (e != 0)
                lkl_core_imports.vmspace_free(vm);                  /* on success the reference belongs to the window */
        }
        break;
    }
    case LKL_RAMMAP_QUERY:
        break;
    default:
        break;
    }
    {
        unsigned nw, ptp;

        ps5_ram_window_totals(&nw, &ptp);
        a->nwindows = nw;
        a->pt_pages = ptp;
    }
    {
        ps5_u64 b;
        unsigned n;

        ps5_ram_export_totals(&b, &n);
        a->mapped_bytes = b;
        a->nmaps = n;
        /* QUERY observes published frames and exports, not MAP admission.
         * DEAD and device-worker teardown must still expose REQUESTED with
         * live windows. BOOTING before dev_up may have a partial frame table. */
        if (a->cmd == LKL_RAMMAP_QUERY && n == 0 &&
            (lkl_ram_frame == 0 || lkl_ram_nframes == 0 ||
             (lkl_ld32(&lkl_keep.state) == LKL_STATE_BOOTING && !lkl_ld32(&lkl_keep.dev_up))))
            e = LKL_ENXIO;
#ifdef LKL_SMP
        a->quiesce = (__atomic_load_n(&Q.armed, __ATOMIC_ACQUIRE) ? LKL_RAMMAP_Q_ARMED : 0u) | __atomic_load_n(&Q.state, __ATOMIC_ACQUIRE);
#else
        a->quiesce = (Q.armed ? LKL_RAMMAP_Q_ARMED : 0u) | __atomic_load_n(&Q.state, __ATOMIC_ACQUIRE);
#endif
    }
    return e;
}

/* ---- F5 ---------------------------------------------------------------------------------------------------------------------------------------------- */

int ps5_ram_audit(void)
{
    struct ps5_ram_stats st;
    struct lkl_mm_stats ms;
    ps5_u64 xb = 0, stale = 0;
    unsigned xn = 0, i, problems = 0;
    void *kp = ps5_mm_raw_get()->kernel_pmap;

    ps5_ram_stats_get(&st);
    ps5_ram_export_totals(&xb, &xn);
    ms.attached = 0;
    if (lkl_mm_stats != 0)
        lkl_mm_stats(&ms);
    for (i = 0; i < S.nhist; i++) {
        const ps5_u64 last = (S.hist[i].kva + S.hist[i].bytes - PS5_GROUP_BYTES) & ~(PS5_GROUP_BYTES - 1);

        if (va_present(kp, S.hist[i].kva))
            stale++;
        if (S.hist[i].bytes > PS5_GROUP_BYTES && va_present(kp, last))
            stale++;
        if (S.hist[i].bytes > 2 * PS5_GROUP_BYTES && va_present(kp, S.hist[i].kva + (S.hist[i].bytes / 2 & ~(PS5_GROUP_BYTES - 1))))
            stale++;
    }
    {
        struct ps5_ptpool pp;

        if (ps5_ptpool_read(&pp) == 0)
            lkl_printf("ps5: ptpool: free=%u of %u%s\n", pp.free, pp.capacity, pp.unsure ? " (partial)" : "");
    }
    {
        struct ps5_ram_gauges g;

        ps5_ram_gauges_get(&g);
        lkl_printf("ps5: ram gauges: map live=%llx bytes/%u slots hw=%llx/%u refused nomem=%llu busy=%llu windows=%u opens=%llu closes=%llu dmem=%llx bytes/%u pools/%u slots balloon inflated=%u lent=%u held-unlent=%u pages\n",
                   g.map_bytes, g.map_slots, g.map_hw_bytes, g.map_hw_slots, g.refused_nomem, g.refused_busy, g.windows, g.win_opens, g.win_closes, g.dmem_bytes, g.dmem_pools, g.dmem_slots, g.balloon_inflated,
                   g.balloon_lent_pages, g.balloon_held_unlent);
    }
    if (st.taken != 0)
        problems++;
    if (DW.n != 0) {
        lkl_printf("ps5: ram audit: %u GiB of DMAP entries are still switched to write-back\n", DW.n);
        problems++;
    }
    {
        unsigned nw = 0;

        ps5_ram_window_totals(&nw, 0);
        if (nw != 0) {
            lkl_printf("ps5: ram audit: %u RAMMAP window(s) still hold a PDPE of Sony's page tables\n", nw);
            problems++;
        }
    }
    if (xn != 0)
        problems++;
    if (stale != 0)
        problems++;
    if (ms.attached != 0)
        problems++;
    lkl_printf("ps5: ram audit: taken=%llx exports=%u/%llx arena regions probed=%u present=%llu (history lost %u) projectors attached=%llu table=%u runs/%llx bytes -> %s\n", st.taken, xn, xb,
               S.nhist, stale, S.hist_lost, ms.attached, st.nruns, st.total, problems ? "PROBLEMS" : "CLEAN");
    return (int)problems;
}

/* The GPU/compositor holds WRITE-BACK SDK views of balloon groups while they are lent.  Flushing the DMAP back to UC with such a view live would let a later write leave dirty lines for pages the kernel is about to free.
 * So: close the lending (no new GET), give the compositor a bounded time to PUT (unmap its views), and only then restore.  A view that outlives the wait is reported; the restore still runs (the donor's memory is freed
 * right after this handler either way), followed by one more flush. */
static void exit_wait_balloon_views(void)
{
    unsigned i;

    ps5_ram_balloon_quiesce_begin();
    for (i = 0; i < 200 && ps5_ram_balloon_lent_count() != 0 && lkl_core_imports.pause_sbt != 0; i++)
        (void)lkl_core_imports.pause_sbt("lklram", 4294967ll /* 1 ms */, 0, 0);
    if (ps5_ram_balloon_lent_count() != 0)
        lkl_printf("ps5: ram exit: %u balloon group(s) still lent after the wait: restoring the DMAP with their views live\n", ps5_ram_balloon_lent_count());
}

void ps5_ram_exit_cleanup(int halt_errno)
{
    ps5_ram_revoke_exports();
    ps5_ram_drop_parked();                   /* the process is going: the parked entries and vmspace references go before the kernel tears its address space down */
    ps5_exit_trace_step(PS5_EX_EXPORTS_END, 0);
    ps5_ram_quiesce_reset();
    ps5_dmem_drop_all();                     /* the controller is gone: the kernel frees its direct memory right after this handler */
    if (halt_errno == 0)
        (void)ps5_ram_ptres_release();          /* never return the donated pages while Sony still holds reserve nodes */
    ps5_exit_trace_step(PS5_EX_DMEM_END, 0);
    exit_wait_balloon_views();
    dmap_wb_restore();                       /* a crash or kill: the kernel frees the donor's direct memory right after this handler whatever HALT said, so the DMAP alias goes back to UC NOW (a guest that did not stop is already declared DEAD); the TABLE stays when HALT failed */
    if (ps5_ram_balloon_lent_count() != 0 && ps5_mm_raw_get()->invalidate_cache != 0)
        ps5_mm_raw_get()->invalidate_cache();     /* the views were still live at the restore: flush what they wrote since */
    ps5_exit_trace_step(PS5_EX_DMAP_END, 0);
    if (AR.mapped)
        (void)ram_arena_step(LKL_RAM_ARENA_UNMAP);                      /* a self-test arena left behind by a dying donor */
    if (halt_errno == 0) {
        const int e = ps5_ram_return();

        lkl_printf("ps5: ram exit cleanup: table returned errno %d\n", e);
        if (e == 0 && S.donor_free != 0)
            S.donor_free();
    } else {
        lkl_printf("ps5: ram exit cleanup: HALT failed (errno %d): donated RAM and pages stay as they are\n", halt_errno);
    }
    (void)ps5_ram_audit();
    ps5_exit_trace_step(PS5_EX_RAM_END, 0);
}

/* ---- direct-memory pools (LKL_CTL_DMEMPOOL) ---------------------------------------------------------------------------------------------------------- */

struct dpool {
    void *proc;                              /* non-NULL while registered */
    ps5_u64 bytes;
    ps5_u32 gen, nslots;
};
static struct dpool DP[LKL_DMEMPOOL_MAX_POOLS];
static struct {
    unsigned nruns;
    struct ps5_ram_run run[LKL_DMEMPOOL_MAX_RUNS];
} DPrun[LKL_DMEMPOOL_MAX_POOLS];

/* The native winsys allocates/owns the memory. We only index registrations.
 * As in the window table, the compact order array permits binary searches. */
#define DBO_TAG (1ull << 63)
static struct {
    struct dpool pool;
    ps5_u64 pa;
    unsigned next;
    ps5_u32 pinned;                  /* the registration maps lent balloon groups of a donated run: they are pinned until it is released */
} DBO[LKL_DMEMPOOL_MAX_BOS];
static lkl_u16 DBOorder[LKL_DMEMPOOL_MAX_BOS];
static unsigned DBOn, DBOused, DBOfree, DBOrefs;
static ps5_u64 DBObytes;

/* lock() held */
static unsigned dbo_lower_bound(ps5_u64 pa)
{
    unsigned lo = 0, hi = DBOn;

    while (lo < hi) {
        const unsigned mid = lo + (hi - lo) / 2;

        if (DBO[DBOorder[mid]].pa < pa)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static struct dpool *dpool_by_handle(ps5_u64 h)
{
    const unsigned idx = (unsigned)(h & 0xffffu);
    struct dpool *d;

    if (idx == 0)
        return 0;
    if (h & DBO_TAG) {
        if (((h & ~DBO_TAG) >> 48) != 0 || idx > DBOused)
            return 0;
        d = &DBO[idx - 1].pool;
    } else {
        if ((h >> 32) != 0 || idx > LKL_DMEMPOOL_MAX_POOLS)
            return 0;
        d = &DP[idx - 1];
    }
    return d->proc != 0 && d->gen == (ps5_u32)(h >> 16) ? d : 0;
}

/* lock() held */
static int dpool_overlaps(ps5_u64 pa, ps5_u64 bytes)
{
    unsigned i, j;
    const unsigned pos = dbo_lower_bound(pa);

    if ((pos < DBOn && DBO[DBOorder[pos]].pa < pa + bytes) ||
        (pos != 0 && DBO[DBOorder[pos - 1]].pa + DBO[DBOorder[pos - 1]].pool.bytes > pa))
        return 1;
    for (i = 0; i < LKL_DMEMPOOL_MAX_POOLS; i++) {
        if (DP[i].proc == 0)
            continue;
        for (j = 0; j < DPrun[i].nruns; j++)
            if (pa < DPrun[i].run[j].pa + DPrun[i].run[j].bytes && pa + bytes > DPrun[i].run[j].pa)
                return 1;
    }
    return 0;
}

static int dpool_export(void *pmap, void *proc, ps5_u64 va, ps5_u64 len, ps5_u64 *handle, unsigned *nruns, int bo)
{
    static struct collect pc;                /* one walk at a time (S.donating); ~4 KiB kept off the LKL stack */
    struct ps5_ram_extent x;
    unsigned i, j, why = 0, slot;
    ps5_u64 total = 0;
    int e = 0, pinned = 0;

    if (handle)
        *handle = 0;
    if (nruns)
        *nruns = 0;
    if (pmap == 0 || proc == 0 || handle == 0)
        return E_INVAL;
    if ((va & (PS5_GROUP_BYTES - 1)) != 0 || (len & (PS5_GROUP_BYTES - 1)) != 0 || len == 0 || va + len < va || va + len > USER_END || len > LKL_DMEMPOOL_MAX_BYTES) {
        PS5_STAT_INC(S.st.refused);
        why_set(va, PS5_RAM_WHY_ARGS);
        return E_INVAL;
    }
    if (!donor_bound(proc)) {
        PS5_STAT_INC(S.st.refused);
        why_set(va, PS5_RAM_WHY_NOT_CONTROLLER);
        lkl_printf("ps5: dmem pool export refused: the caller is not the bound controller process\n");
        return E_PERM;
    }
    if (__atomic_exchange_n(&S.donating, 1, __ATOMIC_ACQUIRE) != 0) {
        PS5_STAT_INC(S.st.refused);
        why_set(0, PS5_RAM_WHY_BUSY);
        return E_BUSY;
    }
    pc.n = 0;
    pc.bytes = 0;
    x.va = va;
    x.len = len;
    why = collect_extent(pmap, &x, &pc);                 /* collect_add refuses beyond PS5_RAM_MAX_RUNS runs (WHY_FULL); the pool limit is smaller, checked below */
    lock();
    if (why == 0 && pc.n > (bo ? 1u : LKL_DMEMPOOL_MAX_RUNS))
        why = why_set(va, PS5_RAM_WHY_FULL);
    for (i = 0; why == 0 && i < pc.n; i++) {
        if (ps5_ram_kernel_owns(pc.run[i].pa, pc.run[i].bytes))
            why = why_set(pc.run[i].pa, PS5_RAM_WHY_KERNEL_RAM);
        for (j = 0; why == 0 && j < S.n; j++)
            if (pc.run[i].pa < S.runs[j].pa + S.runs[j].bytes && pc.run[i].pa + pc.run[i].bytes > S.runs[j].pa) {
                /* A donation is refused, except a BO that is wholly lent balloon groups: the guest gave them away and this export keeps them out of the guest's hands. */
                if (bo && pc.n == 1 && balloon_pin_pa_locked(pc.run[i].pa, pc.run[i].bytes, 1) == 0)
                    pinned = 1;
                else
                    why = why_set(pc.run[i].pa, PS5_RAM_WHY_OVERLAP);
            }
        if (why == 0 && dpool_overlaps(pc.run[i].pa, pc.run[i].bytes))
            why = why_set(pc.run[i].pa, PS5_RAM_WHY_OVERLAP);
    }
    if (bo) {
        if (why == 0 && (DBOn == LKL_DMEMPOOL_MAX_BOS || len > LKL_DMEMPOOL_MAX_BYTES - DBObytes))
            why = why_set(va, PS5_RAM_WHY_POOLS_FULL);
        slot = 0;
    } else {
        for (slot = 0; why == 0 && slot < LKL_DMEMPOOL_MAX_POOLS && DP[slot].proc != 0; slot++)
            ;
        if (why == 0 && slot == LKL_DMEMPOOL_MAX_POOLS)
            why = why_set(0, PS5_RAM_WHY_POOLS_FULL);
    }
    if (why != 0 && pinned)
        (void)balloon_pin_pa_locked(pc.run[0].pa, pc.run[0].bytes, 0);
    if (why != 0) {
        PS5_STAT_INC(S.st.refused);
        e = why == PS5_RAM_WHY_FULL || why == PS5_RAM_WHY_POOLS_FULL ? E_FBIG : why == PS5_RAM_WHY_OVERLAP ? E_EXIST : why == PS5_RAM_WHY_NOT_MAPPED ? E_FAULT :
            why == PS5_RAM_WHY_KERNEL_RAM ? E_PERM : why == PS5_RAM_WHY_CACHE ? E_NOTSUP : E_INVAL;
        lkl_printf("ps5: dmem pool export refused why=%u at %llx (errno %d)\n", why, PS5_STAT_GET(S.st.last_refusal_va), e);
    } else if (bo) {
        const unsigned pos = dbo_lower_bound(pc.run[0].pa);
        struct dpool *d;

        if (DBOfree) {
            slot = DBOfree - 1;
            DBOfree = DBO[slot].next;
        } else {
            slot = DBOused++;
        }
        d = &DBO[slot].pool;
        if (++d->gen == 0)
            d->gen = 1;
        d->proc = proc;
        d->bytes = len;
        d->nslots = 0;
        DBO[slot].pa = pc.run[0].pa;
        DBO[slot].pinned = (ps5_u32)pinned;
        for (i = DBOn; i > pos; i--)
            DBOorder[i] = DBOorder[i - 1];
        DBOorder[pos] = (lkl_u16)slot;
        DBOn++;
        DBObytes += len;
        *handle = DBO_TAG | ((ps5_u64)d->gen << 16) | (slot + 1u);
        if (nruns)
            *nruns = 1;
    } else {
        struct dpool *d = &DP[slot];

        d->gen = (d->gen + 1u) & 0xffffu;
        if (d->gen == 0)
            d->gen = 1;
        d->proc = proc;
        d->bytes = pc.bytes;
        d->nslots = 0;
        DPrun[slot].nruns = pc.n;
        for (i = 0; i < pc.n; i++)
            DPrun[slot].run[i] = pc.run[i];
        *handle = ((ps5_u64)d->gen << 16) | (slot + 1u);
        if (nruns)
            *nruns = pc.n;
        for (i = 0; i < LKL_DMEMPOOL_MAX_POOLS; i++)
            if (DP[i].proc != 0)
                total += DP[i].bytes;
        lkl_printf("ps5: dmem pool %llx exported: %llx bytes in %u runs (va %llx, pools %llx bytes)\n", *handle, pc.bytes, pc.n, va, total);
    }
    unlock();
    __atomic_store_n(&S.donating, 0, __ATOMIC_RELEASE);
    return e;
}

int ps5_dmem_export(void *pmap, void *proc, ps5_u64 va, ps5_u64 len, ps5_u64 *handle, unsigned *nruns)
{
    return dpool_export(pmap, proc, va, len, handle, nruns, 0);
}

int ps5_dmem_release(void *proc, ps5_u64 handle)
{
    struct dpool *d;
    int e = 0;

    lock();
    d = dpool_by_handle(handle);
    if (d == 0)
        e = E_NOENT;
    else if (d->proc != proc)
        e = E_PERM;
    else if (d->nslots != 0)
        e = E_BUSY;
    else {
        if (handle & DBO_TAG) {
            const unsigned slot = (unsigned)(handle & 0xffffu) - 1;
            unsigned i = dbo_lower_bound(DBO[slot].pa);

            if (DBO[slot].pinned)
                (void)balloon_pin_pa_locked(DBO[slot].pa, d->bytes, 0);
            DBO[slot].pinned = 0;
            DBOn--;
            for (; i < DBOn; i++)
                DBOorder[i] = DBOorder[i + 1];
            DBObytes -= d->bytes;
            DBO[slot].next = DBOfree;
            DBOfree = slot + 1;
        }
        d->proc = 0;
    }
    unlock();
    if (e == 0 && !(handle & DBO_TAG))
        lkl_printf("ps5: dmem pool %llx released\n", handle);
    return e;
}

/* LKL_DMEMPOOL_BUSY precondition (the slot count itself is the window's: core/entry/ctl.c): the pool exists, belongs to the caller, and [off, off + len) is a non-empty 16 KiB aligned range inside it. */
int ps5_dmem_range_check(void *proc, ps5_u64 handle, ps5_u64 off, ps5_u64 len)
{
    struct dpool *d;
    int e = 0;

    lock();
    d = dpool_by_handle(handle);
    if (d == 0)
        e = E_NOENT;
    else if (d->proc != proc)
        e = E_PERM;
    else if (len == 0 || ((off | len) & 16383ull) != 0 || off + len < off || off + len > d->bytes)
        e = E_INVAL;
    unlock();
    return e;
}

void ps5_dmem_totals(ps5_u64 *bytes, unsigned *pools, unsigned *slots)
{
    unsigned i, p = 0, n = 0;
    ps5_u64 b = 0;

    lock();
    b = DBObytes;
    p = DBOn;
    n = DBOrefs;
    for (i = 0; i < LKL_DMEMPOOL_MAX_POOLS; i++)
        if (DP[i].proc != 0) {
            b += DP[i].bytes;
            p++;
            n += DP[i].nslots;
        }
    unlock();
    if (bytes)
        *bytes = b;
    if (pools)
        *pools = p;
    if (slots)
        *slots = n;
}

int lkl_target_dmem_pool_ref(ps5_u64 handle, ps5_u64 off, ps5_u64 len)
{
    struct dpool *d;
    int e = 0;

    lock();
    d = dpool_by_handle(handle);
    if (d == 0)
        e = E_NOENT;
    else if (!donor_bound(d->proc))
        e = E_PERM;                          /* the controller is no longer bound: nothing new may map its memory */
    else if ((off & (PS5_GROUP_BYTES - 1)) != 0 || len == 0 || off > d->bytes || len > d->bytes - off ||
             /* a BO is mapped from its start and only as itself: the guest sizes its blob to 4 KiB while the BO is registered at the 16 KiB group, so any len that rounds up to the registration names it (len <= bytes here: no overflow) */
             ((handle & DBO_TAG) && (off != 0 || ((len + (PS5_GROUP_BYTES - 1)) & ~(ps5_u64)(PS5_GROUP_BYTES - 1)) != d->bytes)))
        e = E_INVAL;
    else {
        d->nslots++;
        if (handle & DBO_TAG)
            DBOrefs++;
    }
    unlock();
    return e;
}

void lkl_target_dmem_pool_unref(ps5_u64 handle)
{
    struct dpool *d;

    lock();
    d = dpool_by_handle(handle);
    if (d != 0 && d->nslots != 0) {
        d->nslots--;
        if (handle & DBO_TAG)
            DBOrefs--;
    }
    unlock();
}

int lkl_target_dmem_pool_pa(ps5_u64 handle, ps5_u64 off, ps5_u64 *pa)
{
    const struct dpool *d;
    unsigned i;
    int e = E_NOENT;

    lock();
    d = dpool_by_handle(handle);
    if (d != 0) {
        const unsigned idx = (unsigned)(handle & 0xffffu) - 1;

        e = E_INVAL;
        if (handle & DBO_TAG) {
            if (off < d->bytes) {
                *pa = DBO[idx].pa + off;
                e = 0;
            }
        } else {
            ps5_u64 base = 0;

            for (i = 0; i < DPrun[idx].nruns; i++) {
                if (off - base < DPrun[idx].run[i].bytes) {
                    *pa = DPrun[idx].run[i].pa + (off - base);
                    e = 0;
                    break;
                }
                base += DPrun[idx].run[i].bytes;
            }
        }
    }
    unlock();
    return e;
}

void ps5_dmem_drop_all(void)
{
    unsigned i, pools = 0, slots = 0;

    lock();
    for (i = 0; i < LKL_DMEMPOOL_MAX_POOLS; i++)
        if (DP[i].proc != 0) {
            pools++;
            slots += DP[i].nslots;
            DP[i].proc = 0;
            DP[i].nslots = 0;
        }
    pools += DBOn;
    slots += DBOrefs;
    for (i = 0; i < DBOn; i++) {
        if (DBO[DBOorder[i]].pinned)
            (void)balloon_pin_pa_locked(DBO[DBOorder[i]].pa, DBO[DBOorder[i]].pool.bytes, 0);
        DBO[DBOorder[i]].pinned = 0;
        DBO[DBOorder[i]].pool.proc = 0;
    }
    DBOn = DBOused = DBOfree = DBOrefs = 0;
    DBObytes = 0;
    unlock();
    if (pools != 0)
        lkl_printf("ps5: dmem pools dropped: %u pool(s), %u window slot(s) still referenced them (they no longer resolve)\n", pools, slots);
}

int lkl_target_dmempool_ctl(void *td, struct lkl_ctl_dmempool_args *a)
{
    int e = 0;
    void *proc = *(void *const *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));

    switch (a->cmd) {
    case LKL_DMEMPOOL_EXPORT_BO:
    case LKL_DMEMPOOL_EXPORT: {
        void *vm = lkl_core_imports.vmspace_acquire_ref(proc);
        unsigned nruns = 0;
        ps5_u64 h = 0;

        if (vm == 0) {
            e = LKL_EINVAL;
            break;
        }
        e = dpool_export((char *)vm + lkl_core_kabi.vmspace_vm_pmap, proc, a->va, a->len, &h, &nruns,
                         a->cmd == LKL_DMEMPOOL_EXPORT_BO);
        lkl_core_imports.vmspace_free(vm);                      /* nothing is mapped: the pool is physical, the caller's own mapping stays the caller's */
        a->handle = h;
        a->nruns = nruns;
        break;
    }
    case LKL_DMEMPOOL_RELEASE:
        e = ps5_dmem_release(proc, a->handle);
        break;
    case LKL_DMEMPOOL_BUSY:
        e = ps5_dmem_range_check(proc, a->handle, a->va, a->len);       /* the slot count is added by the caller (ctl.c: the window owns the slots) */
        break;
    default:
        break;
    }
    {
        struct ps5_ram_stats st;

        ps5_ram_stats_get(&st);
        a->why = st.last_refusal;
        a->why_va = st.last_refusal_va;
        if (a->cmd == LKL_DMEMPOOL_EXPORT_BO || a->cmd == LKL_DMEMPOOL_QUERY_BO) {
            lock();
            a->pool_bytes = DBObytes;
            a->npools = DBOn;
            a->nslots = DBOrefs;
            unlock();
        } else {
            ps5_dmem_totals(&a->pool_bytes, &a->npools, &a->nslots);
        }
    }
    return e;
}
