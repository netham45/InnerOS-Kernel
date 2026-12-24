/*
 * ps5_ownpt.c - see ps5_ownpt.h.  Position independent, no libc; every kernel call goes through ps5_mm_raw_get().
 */
#include "ps5_ownpt.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_ptpool.h"
#include "pgown.h"

#define E_NOENT  2
#define E_NOMEM  12
#define E_NODEV  19
#define E_EXIST  17
#define E_INVAL  22
#define E_NOTMPL 95                                             /* EOPNOTSUPP: no live Sony entry of that level has been seen to copy the flag bits from */

typedef ps5_u64 __attribute__((may_alias)) u64a;

#define OWN_PTE_DIRTY 0x40ull                                   /* x86 PTE bit 6 */
#define PT_ENTRIES    512u
#define IDX(va, lvl)  (((va) >> (12 + 9 * ((lvl) - 1))) & 0x1ffull)   /* index of va in a table of level lvl (1 PT, 2 PD, 3 PDP, 4 PML4) */
#define ENTRY_SPAN(lvl) (1ull << (12 + 9 * ((lvl) - 1)))         /* bytes one entry of a table of level lvl maps */
#define LEAF_2M       (2ull << 20)
#define FREE_BATCH    PS5_IBATCH_FREE
#define USER_SLOTS    256u                                      /* PML4 entries of the user half */

static ps5_u64 ld(volatile ps5_u64 *p)
{
    return __atomic_load_n((volatile u64a *)p, __ATOMIC_ACQUIRE);
}

static void st(volatile ps5_u64 *p, ps5_u64 v)
{
    __atomic_store_n((volatile u64a *)p, v, __ATOMIC_RELEASE);
}

static ps5_u64 xchg0(volatile ps5_u64 *p)
{
    return __atomic_exchange_n((volatile u64a *)p, 0, __ATOMIC_SEQ_CST);
}

static volatile ps5_u64 *tbl(ps5_u64 pa)
{
    return (volatile ps5_u64 *)ps5_mm_raw_get()->dmap(pa);
}

/* ---- the flag bits of the tables we hang in: copied from live Sony entries, never hard-coded ------------------------------------------------------------------------------------------------------------
 * tmpl_flags[lvl] = the flag bits (frame, PS and dirty cleared) of a live, non-leaf, user (V|RW|U), executable-table (NX clear) entry of a Sony table of level lvl (4 PML4, 3 PDP, 2 PD) that is not one of ours.  They
 * are learned from the pmap of the caller (ps5_own_learn, the sibling PDPEs of a window, the target pmap itself); until the entry of a level has been seen nothing of that level is installed (E_NOTMPL). */
static ps5_u64 tmpl_flags[5];

static int tmpl_usable(ps5_u64 e)
{
    return (e & PS5_PTE_V) != 0 && (e & PS5_PTE_RW) != 0 && (e & PS5_PTE_U) != 0 && (e & PS5_PTE_PS) == 0 && (e & PS5_PTE_NX) == 0 && (e & PS5_PTE_FRAME) != 0 &&
           !ps5_ptres_page_owned(e & PS5_PTE_FRAME);
}

static ps5_u64 tmpl_get(unsigned lvl)
{
    return __atomic_load_n(&tmpl_flags[lvl], __ATOMIC_ACQUIRE);
}

static void tmpl_set(unsigned lvl, ps5_u64 e)
{
    __atomic_store_n(&tmpl_flags[lvl], (e & ~(PS5_PTE_FRAME | PS5_PTE_PS | OWN_PTE_DIRTY)) | PS5_PTE_V, __ATOMIC_RELEASE);
}

static ps5_u64 table_entry(ps5_u64 pa, unsigned lvl)
{
    return (pa & PS5_PTE_FRAME) | tmpl_get(lvl);
}

/* The first usable entry of a PD (a PDE that points at a page table) becomes the level-2 template. */
static void learn_pd(volatile ps5_u64 *pd)
{
    unsigned k;

    for (k = 0; k < PT_ENTRIES; k++) {
        const ps5_u64 e = ld(&pd[k]);

        if (tmpl_usable(e)) {
            tmpl_set(2, e);
            return;
        }
    }
}

/* The first usable PDPE other than `skip` becomes the level-3 template, and the PD under it is searched for level 2.  1 = found. */
static int learn_pdp(volatile ps5_u64 *pdp, unsigned skip)
{
    unsigned j;

    for (j = 0; j < PT_ENTRIES; j++) {
        const ps5_u64 e = ld(&pdp[j]);

        if (j == skip || !tmpl_usable(e))
            continue;
        tmpl_set(3, e);
        learn_pd(tbl(e & PS5_PTE_FRAME));
        return 1;
    }
    return 0;
}

/* A user-half PML4E, a PDPE below it and a PDE below that, all live Sony entries. */
static void learn_pml4(volatile ps5_u64 *pml4)
{
    unsigned i;

    for (i = 0; i < USER_SLOTS; i++) {
        const ps5_u64 e = ld(&pml4[i]);

        if (!tmpl_usable(e))
            continue;
        tmpl_set(4, e);
        if (learn_pdp(tbl(e & PS5_PTE_FRAME), ~0u) && tmpl_get(2) != 0)
            return;
    }
}

/* prot: PS5_ACC_R/W/X and PS5_ACC_A (the accessed bit starts set: the guest's own entry is young, or a mapping nobody ages). */
static ps5_u64 leaf_pte(ps5_u64 pa, unsigned prot)
{
    ps5_u64 p = (pa & PS5_PTE_FRAME) | PS5_PTE_V | PS5_PTE_U;                          /* write-back (no PWT/PCD/PAT), unmanaged (no software bits) */

    if (prot & PS5_ACC_A)
        p |= PS5_PTE_ACCESSED;
    if (prot & PS5_ACC_W)
        p |= PS5_PTE_RW | OWN_PTE_DIRTY;
    if ((prot & PS5_ACC_X) == 0)
        p |= PS5_PTE_NX;
    return p;
}

static ps5_u64 leaf_2m(ps5_u64 pa, unsigned prot)
{
    return (leaf_pte(pa & ~(LEAF_2M - 1), prot) & ~PS5_PTE_FRAME) | (pa & PS5_PTE_FRAME & ~(LEAF_2M - 1)) | PS5_PTE_PS;
}

static unsigned pte_access(ps5_u64 pte)
{
    unsigned a = 0;

    if ((pte & PS5_PTE_V) == 0 || (pte & PS5_PTE_U) == 0)
        return 0;
    a = PS5_ACC_R;
    if (pte & PS5_PTE_RW)
        a |= PS5_ACC_W;
    if ((pte & PS5_PTE_NX) == 0)
        a |= PS5_ACC_X;
    return a;
}

static ps5_u64 pte_with_access(ps5_u64 pte, unsigned acc)
{
    ps5_u64 n = pte & ~(PS5_PTE_RW | PS5_PTE_NX);

    if (acc & PS5_ACC_W)
        n |= PS5_PTE_RW;
    if ((acc & PS5_ACC_X) == 0)
        n |= PS5_PTE_NX;
    return n;
}

/* The CPU sets Accessed and Dirty itself (ps5_own_as_young reads and clears Accessed for the guest's page aging): a difference in those bits alone never makes a cached translation wrong. */
#define OWN_PTE_CPUBITS (OWN_PTE_DIRTY | PS5_PTE_ACCESSED)

/* What replacing the live entry `old` (non-zero) by `nw` (non-zero, built by leaf_pte, or 0 = cleared) does to a translation another CPU may have cached (PS5_CHG_*).  WIDEN is only an access gain on the same frame and the same
 * attribute bits; losing any access, even while gaining another, is NARROW; anything else that differs (frame, V/U/PS/PWT/PCD/PAT, software bits) is FRAME. */
static unsigned pte_change(ps5_u64 old, ps5_u64 nw)
{
    const ps5_u64 perm = PS5_PTE_RW | PS5_PTE_NX;
    const int narrower = ((old & PS5_PTE_RW) != 0 && (nw & PS5_PTE_RW) == 0) || ((old & PS5_PTE_NX) == 0 && (nw & PS5_PTE_NX) != 0);
    const int wider = ((old & PS5_PTE_RW) == 0 && (nw & PS5_PTE_RW) != 0) || ((old & PS5_PTE_NX) != 0 && (nw & PS5_PTE_NX) == 0);

    if (nw == 0)
        return PS5_CHG_CLEAR;
    if ((old & PS5_PTE_V) == 0 || (old & PS5_PTE_U) == 0 || ((old ^ nw) & ~(perm | OWN_PTE_CPUBITS)) != 0)
        return PS5_CHG_FRAME;
    if (narrower)
        return PS5_CHG_NARROW;
    return wider ? PS5_CHG_WIDEN : PS5_CHG_DONLY;
}

/* The strongest kind in a set of PS5_CHG_* bits (CLEAR > FRAME > NARROW > WIDEN > DONLY > OTHER). */
static unsigned chg_pick(unsigned seen)
{
    static const unsigned char order[] = { PS5_CHG_CLEAR, PS5_CHG_FRAME, PS5_CHG_NARROW, PS5_CHG_WIDEN, PS5_CHG_DONLY };
    unsigned i;

    for (i = 0; i < sizeof(order); i++)
        if ((seen & (1u << order[i])) != 0)
            return order[i];
    return PS5_CHG_OTHER;
}

/* A rewrite that needs the all-CPU shootdown: a translation was removed, pointed elsewhere or lost access. */
#define CHG_BROADCASTS(k) ((k) == PS5_CHG_CLEAR || (k) == PS5_CHG_FRAME || (k) == PS5_CHG_NARROW)

static volatile ps5_u64 *pml4_of(const struct ps5_own *o)
{
    return *(volatile ps5_u64 *const *)((char *)o->pmap + PS5_PMAP_PML4);
}

/* touched = translations really rewritten or cleared (0 for a table-free flush); the range handed to invalidate_range is counted apart as span (an unmap of a huge reservation or a release spans up to 512 GiB).  chg = PS5_CHG_*;
 * the CPUs the shootdown has to reach are those in pm_active (ps5.off.pmap.pm_active), counted before the call. */
static void inval(void *pmap, ps5_u64 sva, ps5_u64 eva, ps5_u64 touched, unsigned kind, unsigned chg)
{
    ps5_u64 active = __atomic_load_n((volatile u64a *)((char *)pmap + PS5_PMAP_ACTIVE), __ATOMIC_RELAXED);
    unsigned fan = 0;
    ps5_u64 t0;

    while (active != 0) {                                   /* no popcount builtin: the core links without libgcc */
        active &= active - 1;
        fan++;
    }
    t0 = __builtin_ia32_rdtsc();
    ps5_mm_raw_get()->invalidate_range(pmap, sva, eva);
    ps5_mm_stat_inval(kind, chg, fan, touched, (eva - sva) / PS5_OWN_PAGE_BYTES, __builtin_ia32_rdtsc() - t0);
}

static int room(ps5_u32 need)
{
#ifdef LKL_SMP
    return ps5_ptres_claim(need);
#else
    return ps5_ptres_room(need);
#endif
}

static void room_drop(ps5_u32 need)
{
#ifdef LKL_SMP
    ps5_ptres_drop(need);
#else
    (void)need;
#endif
}

/* The anchor entry (pmap lock held).  0 when the PML4 page or, for a window, the PDP page cannot be found. */
static volatile ps5_u64 *anchor_slot(const struct ps5_own *o)
{
    volatile ps5_u64 *pml4 = pml4_of(o);

    if (pml4 == 0)
        return 0;
    if (o->level == 4)
        return &pml4[IDX(o->base, 4)];
    return &tbl(o->parent_pa)[IDX(o->base, 3)];
}

/* Does the anchor entry still point at the table we hung there?  Only the frame and V are compared: the CPU sets accessed/dirty bits of table entries itself. */
static int anchor_match(const struct ps5_own *o)
{
    volatile ps5_u64 *pml4, *slot;
    ps5_u64 e;

    pml4 = pml4_of(o);
    if (pml4 == 0)
        return 0;
    if (o->level == 3) {
        e = ld(&pml4[IDX(o->base, 4)]);
        if ((e & PS5_PTE_V) == 0 || (e & PS5_PTE_FRAME) != (o->pml4e & PS5_PTE_FRAME))
            return 0;                                       /* the PDP page is gone (or another one stands there): never write through the old pointer */
    }
    slot = anchor_slot(o);
    if (slot == 0)
        return 0;
    e = ld(slot);
    return (e & PS5_PTE_V) != 0 && (e & PS5_PTE_FRAME) == (o->value & PS5_PTE_FRAME);
}

/* May we still write through the anchor?  No once it was found changed, the top table is not ours any more (Sony freed it), or a table that is not ours was seen under it (o->lost). */
static int verify(struct ps5_own *o)
{
    if (o->lost)
        return E_NODEV;
    if (!anchor_match(o) || !ps5_ptres_page_owned(o->top_pa)) {
        o->lost = 1;
        return E_NODEV;
    }
    return 0;
}

static volatile ps5_u64 *count_of(ps5_u64 pa)
{
    return ps5_ptres_page_count(pa);
}

static void count_up(ps5_u64 pa)
{
    volatile ps5_u64 *c = count_of(pa);

    if (c != 0)
        ++*c;
}

static void count_down(ps5_u64 pa, ps5_u64 n)
{
    volatile ps5_u64 *c = count_of(pa);

    if (c != 0)
        *c = *c >= n ? *c - n : 0;
}

/* The entry of level `want` (1 PTE, 2 PDE) for va (pmap lock held).  alloc = 0: 0 when a table above it is absent (*miss = the level of that absent entry: it spans ENTRY_SPAN(*miss)); alloc != 0: missing tables are
 * taken from the reserve (and counted in their parent).  *tpa = the table that holds the entry.  *err: 12 no page, 17 a 2 MiB leaf is in the way. */
static volatile ps5_u64 *own_entry(struct ps5_own *o, ps5_u64 va, int alloc, unsigned want, ps5_u64 *tpa_out, int *err, unsigned *miss)
{
    ps5_u64 tpa = o->top_pa, e, np;
    const unsigned own_id = lkl_pgown_owner(o->pmap);
    unsigned lvl = o->level - 1;
    volatile ps5_u64 *t;

    if (miss != 0)
        *miss = 0;
    for (;;) {
        t = tbl(tpa);
        if (lvl == want) {
            *tpa_out = tpa;
            return &t[IDX(va, lvl)];
        }
        e = ld(&t[IDX(va, lvl)]);
        if (e == 0) {
            if (!alloc) {
                if (miss != 0)
                    *miss = lvl;
                return 0;
            }
            if (tmpl_get(lvl) == 0) {
                *err = E_NOTMPL;
                return 0;
            }
            if (ps5_ptres_page_get(&np) != 0) {
                *err = E_NOMEM;
                return 0;
            }
            lkl_pgown_pt_assign(np, own_id, PGO_HERE);
            o->pages++;
            st(&t[IDX(va, lvl)], table_entry(np, lvl));
            count_up(tpa);
            e = table_entry(np, lvl);
        } else if ((e & PS5_PTE_PS) != 0) {
            *err = E_EXIST;
            return 0;
        } else if (!ps5_ptres_page_owned(e & PS5_PTE_FRAME)) {
            o->lost = 1;                                        /* a table that is not ours under our anchor: Sony walked in (a pmap_enter into the window); nothing is written through any more */
            *err = E_NODEV;
            return 0;
        }
        tpa = e & PS5_PTE_FRAME;
        lkl_pgown_pt_check("pt-walk", tpa, own_id, PGO_HERE);
        lvl--;
    }
}

static volatile ps5_u64 *own_slot(struct ps5_own *o, ps5_u64 va, int alloc, ps5_u64 *ptpa, int *err)
{
    return own_entry(o, va, alloc, 1, ptpa, err, 0);
}

/* A list of unlinked table pages.  pa = the storage: a local array, or the batch's own (then q != 0 and the list is DEFERRED: ranges are recorded in q, pages stay queued until ps5_ibatch_flush). */
struct freelist {
    ps5_u64 *pa;
    unsigned n;
    struct ps5_ibatch *q;
};

static void fl_open(struct freelist *fl, ps5_u64 *store, struct ps5_ibatch *q)
{
    fl->q = q;
    fl->pa = q != 0 ? q->fpa : store;
    fl->n = q != 0 ? q->nfree : 0;
}

static void fl_close(const struct freelist *fl)
{
    if (fl->q != 0)
        fl->q->nfree = fl->n;
}

/* ---- the deferred invalidate (ps5_ownpt.h, ONE INVALIDATE PER PROJECTOR BATCH) ---- */

void ps5_ibatch_init(struct ps5_ibatch *b)
{
    b->pmap = 0;
    b->held = 0;
    b->nrange = 0;
    b->chgset = 0;
    b->kind = PS5_INVAL_OTHER;
    b->nfree = 0;
    b->touched = 0;
}

/* Remember [lo, hi) for the flush: overlapping / touching ranges merge; a full list collapses to its hull.  The kind is the first non-OTHER one noted, the change kinds accumulate. */
static void ib_note(struct ps5_ibatch *b, ps5_u64 lo, ps5_u64 hi, ps5_u64 touched, unsigned kind, unsigned chg)
{
    unsigned i, again;

    b->touched += touched;
    if (b->kind == PS5_INVAL_OTHER)
        b->kind = kind;
    b->chgset |= 1u << chg;
    do {
        again = 0;
        for (i = 0; i < b->nrange; i++) {
            if (lo <= b->hi[i] && hi >= b->lo[i]) {
                if (b->lo[i] < lo)
                    lo = b->lo[i];
                if (b->hi[i] > hi)
                    hi = b->hi[i];
                b->nrange--;
                b->lo[i] = b->lo[b->nrange];
                b->hi[i] = b->hi[b->nrange];
                again = 1;
                break;
            }
        }
    } while (again);
    if (b->nrange == PS5_IBATCH_RANGES) {
        for (i = 0; i < b->nrange; i++) {
            if (b->lo[i] < lo)
                lo = b->lo[i];
            if (b->hi[i] > hi)
                hi = b->hi[i];
        }
        b->nrange = 0;
    }
    b->lo[b->nrange] = lo;
    b->hi[b->nrange] = hi;
    b->nrange++;
}

/* Issue what was recorded (pmap lock held): one invalidate over the hull when that costs less than a round per range, else one per range. */
static void ib_issue(struct ps5_ibatch *b)
{
    const unsigned n = b->nrange, chg = chg_pick(b->chgset);
    ps5_u64 lo, hi, pages = 0, hull, hull_cost;
    unsigned i;

    if (n == 0)
        return;
    lo = b->lo[0];
    hi = b->hi[0];
    for (i = 0; i < n; i++) {
        if (b->lo[i] < lo)
            lo = b->lo[i];
        if (b->hi[i] > hi)
            hi = b->hi[i];
        pages += (b->hi[i] - b->lo[i]) / PS5_OWN_PAGE_BYTES;
    }
    hull = (hi - lo) / PS5_OWN_PAGE_BYTES;
    hull_cost = PS5_IBATCH_ROUND_PAGES + (hull >= PS5_IBATCH_FULL_PAGES ? PS5_IBATCH_FULL_COST : hull);
    if (n == 1 || hull_cost <= (ps5_u64)n * PS5_IBATCH_ROUND_PAGES + pages) {
        inval(b->pmap, lo, hi, b->touched, b->kind, chg);
    } else {
        for (i = 0; i < n; i++)
            inval(b->pmap, b->lo[i], b->hi[i], i == 0 ? b->touched : 0, b->kind, chg);
    }
    b->nrange = 0;
    b->touched = 0;
    b->chgset = 0;
    b->kind = PS5_INVAL_OTHER;
}

/* Take the pmap lock for the batch (once; every later op of the batch runs under it). */
static void ib_lock(struct ps5_ibatch *b, void *pmap)
{
    if (b->held && b->pmap != pmap)
        ps5_ibatch_flush(b);
    if (!b->held) {
        ps5_pte_group_lock(pmap);
        b->pmap = pmap;
        b->held = 1;
    }
}

unsigned ps5_ibatch_flush(struct ps5_ibatch *b)
{
    const unsigned freed = b->held ? b->nfree : 0;
    unsigned i;

    if (!b->held)
        return 0;
    ib_issue(b);                                            /* before a single unlinked table can be handed to anyone else */
    for (i = 0; i < b->nfree; i++) {
        lkl_pgown_pt_check("pt-free", b->fpa[i], lkl_pgown_owner(b->pmap), PGO_HERE);
        ps5_ptres_page_put(b->fpa[i]);
    }
    b->nfree = 0;
    ps5_pte_group_unlock(b->pmap);
    b->held = 0;
    b->pmap = 0;
    return freed;
}

/* An invalidate of an op: made now, or recorded when the list belongs to a batch. */
static void inval_fl(const struct freelist *fl, void *pmap, ps5_u64 sva, ps5_u64 eva, ps5_u64 touched, unsigned kind, unsigned chg)
{
    if (fl->q != 0)
        ib_note(fl->q, sva, eva, touched, kind, chg);
    else
        inval(pmap, sva, eva, touched, kind, chg);
}

/* Tables unlinked from the tree wait here until every CPU has been told: only then may their pages go back to the reserve (and be handed to anything else).  Forced: invalidate (everything a batch has recorded too) and free now. */
static void fl_drain(struct ps5_own *o, struct freelist *fl, ps5_u64 lo, ps5_u64 hi)
{
    unsigned i;

    if (fl->n == 0)
        return;
    if (fl->q != 0) {
        ib_note(fl->q, lo, hi, 0, PS5_INVAL_OTHER, PS5_CHG_OTHER);
        ib_issue(fl->q);
    } else {
        inval(o->pmap, lo, hi, 0, PS5_INVAL_OTHER, PS5_CHG_OTHER);
    }
    for (i = 0; i < fl->n; i++) {
        lkl_pgown_pt_check("pt-free", fl->pa[i], lkl_pgown_owner(o->pmap), PGO_HERE);
        ps5_ptres_page_put(fl->pa[i]);
        o->pages--;
    }
    fl->n = 0;
}

/* End of an op: its unlinked tables are freed after the invalidate, or (batch) stay queued with the range recorded for the flush. */
static void fl_flush(struct ps5_own *o, struct freelist *fl, ps5_u64 lo, ps5_u64 hi)
{
    if (fl->q != 0) {
        if (fl->n != 0)
            ib_note(fl->q, lo, hi, 0, PS5_INVAL_OTHER, PS5_CHG_OTHER);
        return;
    }
    fl_drain(o, fl, lo, hi);
}

/* The table of level `from` on the way to va holds no entry any more: unlink it from its parent and queue its page; a parent left without entries is unlinked the same way, up to (not including) the top table. */
static void prune(struct ps5_own *o, ps5_u64 va, unsigned from, struct freelist *fl, ps5_u64 lo, ps5_u64 hi)
{
    ps5_u64 path[5], e, tpa = o->top_pa;
    unsigned lvl, top = o->level - 1;

    for (lvl = top; lvl >= from + 1; lvl--) {               /* path[lvl] = the table of that level on the way to va */
        path[lvl] = tpa;
        e = ld(&tbl(tpa)[IDX(va, lvl)]);
        if (e == 0 || (e & PS5_PTE_PS) != 0)
            return;
        tpa = e & PS5_PTE_FRAME;
    }
    path[from] = tpa;
    for (lvl = from; lvl < top; lvl++) {                    /* a table of level lvl whose count is zero leaves its parent of level lvl + 1 */
        volatile ps5_u64 *c = count_of(path[lvl]);

        if (c == 0 || *c != 0)
            return;
        (void)xchg0(&tbl(path[lvl + 1])[IDX(va, lvl + 1)]);
        if (fl->n == FREE_BATCH)
            fl_drain(o, fl, lo, hi);
        fl->pa[fl->n++] = path[lvl];
        count_down(path[lvl + 1], 1);
    }
}

/* A 2 MiB leaf at the PDE of the window of w: 1 and its PDE, or 0. */
static volatile ps5_u64 *leaf_of(struct ps5_own *o, ps5_u64 w, ps5_u64 *tpa)
{
    int err = 0;
    volatile ps5_u64 *p = own_entry(o, w, 0, 2, tpa, &err, 0);

    return p != 0 && (ld(p) & PS5_PTE_PS) != 0 ? p : 0;
}

/* Drop the whole leaf of the window at w (every partial operation on a leaf does): the next fault projects whatever Linux has then.  Returns 1 when there was one. */
static int drop_leaf(struct ps5_own *o, ps5_u64 w, struct freelist *fl, ps5_u64 lo, ps5_u64 hi)
{
    ps5_u64 tpa;
    volatile ps5_u64 *p = leaf_of(o, w, &tpa);

    if (p == 0)
        return 0;
    (void)xchg0(p);
    count_down(tpa, 1);
    inval_fl(fl, o->pmap, w, w + LEAF_2M, LEAF_2M / PS5_OWN_PAGE_BYTES, PS5_INVAL_OTHER, PS5_CHG_CLEAR);
    prune(o, w, 2, fl, lo, hi);
    return 1;
}

ps5_u32 ps5_own_pt_need(const struct ps5_own *o, ps5_u64 va, ps5_u64 bytes)
{
    ps5_u64 w, id, last[5] = { ~0ull, ~0ull, ~0ull, ~0ull, ~0ull };
    ps5_u32 need = 0;
    unsigned lvl, k;

    if (o->pmap == 0 || o->lost)
        return 0;
    for (w = va & ~(LEAF_2M - 1); w < va + bytes; w += LEAF_2M) {
        ps5_u64 tpa = o->top_pa, e = 1;

        lvl = o->level - 1;
        for (; lvl >= 2; lvl--) {                           /* the first entry (from the top down) that is absent */
            e = ld(&tbl(tpa)[IDX(w, lvl)]);
            if (e == 0 || (e & PS5_PTE_PS) != 0)
                break;
            tpa = e & PS5_PTE_FRAME;
        }
        if (lvl < 2 || e != 0)
            continue;                                       /* the page table exists (or a leaf blocks: the map drops or refuses it by itself) */
        for (k = 1; k < lvl; k++) {                         /* tables of levels lvl-1 .. 1 are missing; neighbours share the upper ones */
            id = w >> (12 + 9 * k);
            if (id != last[k]) {
                last[k] = id;
                need++;
            }
        }
    }
    return need;
}

int ps5_own_install(struct ps5_own *o, void *pmap, ps5_u64 va, unsigned level)
{
    const ps5_u64 span = level == 3 ? PS5_OWN_WINDOW_BYTES : PS5_OWN_SLOT_BYTES;
    volatile ps5_u64 *pml4, *slot, *pdp = 0;
    ps5_u64 e, top, pml4e = 0, parent = 0;
    int err = 0;

    if (o == 0 || pmap == 0 || (level != 3 && level != 4) || (va & (span - 1)) != 0 || va + span < va || (va >> 47) != 0 || ((va + span - 1) >> 47) != 0)
        return E_INVAL;
    if (!room(1))
        return E_NOMEM;
    ps5_pte_group_lock(pmap);
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0) {
        err = E_NOENT;
        goto out;
    }
    if (level == 4) {
        slot = &pml4[IDX(va, 4)];
        learn_pml4(pml4);
    } else {
        unsigned i;
        int foreign = 0;

        pml4e = ld(&pml4[IDX(va, 4)]);
        if ((pml4e & PS5_PTE_V) == 0) {
            err = E_NOENT;                                  /* no PDP page: the caller has to keep a mapping beside the window */
            goto out;
        }
        parent = pml4e & PS5_PTE_FRAME;
        pdp = tbl(parent);
        slot = &pdp[IDX(va, 3)];
        if (tmpl_usable(pml4e))
            tmpl_set(4, pml4e);
        (void)learn_pdp(pdp, (unsigned)IDX(va, 3));         /* the sibling PDPEs (and the PD under one) are the live Sony entries to copy */
        for (i = 0; i < PT_ENTRIES && !foreign; i++) {
            e = ld(&pdp[i]);
            if (i != IDX(va, 3) && e != 0 && !ps5_ptres_page_owned(e & PS5_PTE_FRAME))
                foreign = 1;
        }
        if (ld(slot) != 0) {
            err = E_EXIST;
            goto out;
        }
        if (!foreign) {
            err = E_NOENT;                                  /* nothing keeps the PDP page alive but our own windows */
            goto out;
        }
    }
    if (tmpl_get(level) == 0 || tmpl_get(2) == 0 || (level == 4 && tmpl_get(3) == 0)) {
        err = E_NOTMPL;                                     /* no live Sony entry of a level we have to write has been seen yet: refuse rather than invent flag bits */
        goto out;
    }
    if (ld(slot) != 0) {
        err = E_EXIST;
        goto out;
    }
    if (ps5_ptres_page_get(&top) != 0) {
        err = E_NOMEM;
        goto out;
    }
    o->pmap = pmap;
    lkl_pgown_pt_assign(top, lkl_pgown_owner(pmap), PGO_HERE);
    o->base = va;
    o->span = span;
    o->level = level;
    o->pml4e = pml4e;
    o->parent_pa = parent;
    o->value = table_entry(top, level);
    o->top_pa = top;
    o->pages = 1;
    o->lost = 0;
    o->ptes = 0;
    {
        ps5_u64 expect = 0;

        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!__atomic_compare_exchange_n((volatile u64a *)slot, &expect, o->value, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            ps5_ptres_page_put(top);
            o->pmap = 0;
            err = E_EXIST;
        }
    }
out:
    ps5_pte_group_unlock(pmap);
    room_drop(1);
    return err;
}

static int in_range(const struct ps5_own *o, ps5_u64 va, ps5_u64 bytes)
{
    return o != 0 && o->pmap != 0 && (va & (PS5_OWN_PAGE_BYTES - 1)) == 0 && (bytes & (PS5_OWN_PAGE_BYTES - 1)) == 0 && bytes != 0 && va >= o->base && va - o->base < o->span &&
           bytes <= o->span - (va - o->base);
}

/* Take back the first `done` pages entered by a map that could not finish (the CPUs may have walked them).  Pmap lock held. */
static void rollback(struct ps5_own *o, ps5_u64 va, unsigned done)
{
    struct freelist fl;
    ps5_u64 fpa[FREE_BATCH];
    ps5_u64 a, hi = (va + (ps5_u64)done * PS5_OWN_PAGE_BYTES + LEAF_2M - 1) & ~(LEAF_2M - 1), lo = va & ~(LEAF_2M - 1), ptpa;

    fl_open(&fl, fpa, 0);
    for (a = va; a < va + (ps5_u64)done * PS5_OWN_PAGE_BYTES; a += PS5_OWN_PAGE_BYTES) {
        int e2 = 0;
        volatile ps5_u64 *s = own_slot(o, a, 0, &ptpa, &e2);

        if (s != 0 && xchg0(s) != 0) {
            volatile ps5_u64 *c = count_of(ptpa);

            count_down(ptpa, 1);
            o->ptes--;
            if (c != 0 && *c == 0)
                prune(o, a, 1, &fl, lo, hi);
        }
    }
    inval(o->pmap, lo, hi, done, PS5_INVAL_OTHER, PS5_CHG_OTHER);
    fl_flush(o, &fl, lo, hi);
}

int ps5_own_map(struct ps5_own *o, ps5_u64 va, const ps5_u64 *pa, unsigned n, unsigned prot)
{
    ps5_u32 need;
    ps5_u64 ptpa;
    unsigned i, done = 0;
    int err = 0;

    if (pa == 0 || n == 0 || !in_range(o, va, (ps5_u64)n * PS5_OWN_PAGE_BYTES) || (prot & ~7u) != 0 || (prot & PS5_ACC_R) == 0)
        return E_INVAL;
    for (i = 0; i < n; i++)
        if ((pa[i] & (PS5_OWN_PAGE_BYTES - 1)) != 0 || (pa[i] & ~PS5_PTE_FRAME) != 0)
            return E_INVAL;
    need = ps5_own_pt_need(o, va, (ps5_u64)n * PS5_OWN_PAGE_BYTES);
    if (need != 0 && !room(need))
        return E_NOMEM;
    ps5_pte_group_lock(o->pmap);
    err = verify(o);
    for (i = 0; err == 0 && i < n; i++) {                   /* nothing of the range may exist yet */
        int e2 = 0;
        volatile ps5_u64 *s = own_slot(o, va + (ps5_u64)i * PS5_OWN_PAGE_BYTES, 0, &ptpa, &e2);

        if (e2 != 0)
            err = e2;
        else if (s != 0 && ld(s) != 0)
            err = E_EXIST;
    }
    for (i = 0; err == 0 && i < n; i++) {
        int e2 = 0;
        volatile ps5_u64 *s = own_slot(o, va + (ps5_u64)i * PS5_OWN_PAGE_BYTES, 1, &ptpa, &e2);

        if (s == 0) {
            err = e2 != 0 ? e2 : E_NOMEM;
            break;
        }
        st(s, leaf_pte(pa[i], prot | PS5_ACC_A));               /* window and RAM mappings of the core: nothing ages them */
        count_up(ptpa);
        o->ptes++;
        done++;
    }
    if (err != 0 && done != 0)
        rollback(o, va, done);                              /* all or nothing */
    else if (err == 0) {
        inval(o->pmap, va, va + (ps5_u64)n * PS5_OWN_PAGE_BYTES, n, PS5_INVAL_MAP, PS5_CHG_OTHER);
        ps5_mm_stat_edit(n, 0);
    }
    ps5_pte_group_unlock(o->pmap);
    if (need != 0)
        room_drop(need);
    return err;
}

int ps5_own_map_2m(struct ps5_own *o, ps5_u64 va, ps5_u64 pa, unsigned prot)
{
    ps5_u32 need;
    ps5_u64 tpa;
    volatile ps5_u64 *p;
    int err, e2 = 0;

    if ((va & (LEAF_2M - 1)) != 0 || (pa & (LEAF_2M - 1)) != 0 || (pa & ~PS5_PTE_FRAME) != 0 || !in_range(o, va, LEAF_2M) || (prot & ~7u) != 0 || (prot & PS5_ACC_R) == 0)
        return E_INVAL;
    need = ps5_own_pt_need(o, va, LEAF_2M);
    if (need > 0)                                           /* the upper tables only: a leaf needs no page table */
        need--;
    if (need != 0 && !room(need))
        return E_NOMEM;
    ps5_pte_group_lock(o->pmap);
    err = verify(o);
    if (err == 0) {
        p = own_entry(o, va, 0, 2, &tpa, &e2, 0);
        if (p != 0 && ld(p) != 0)
            err = E_EXIST;                                  /* a leaf, or a page table (of mapped pages: an empty one is never left behind) */
    }
    if (err == 0) {
        p = own_entry(o, va, 1, 2, &tpa, &e2, 0);
        if (p == 0) {
            err = e2 != 0 ? e2 : E_NOMEM;
        } else {
            st(p, leaf_2m(pa, prot | PS5_ACC_A));          /* window and RAM mappings of the core: nothing ages them */
            count_up(tpa);
            inval(o->pmap, va, va + LEAF_2M, LEAF_2M / PS5_OWN_PAGE_BYTES, PS5_INVAL_MAP, PS5_CHG_OTHER);
            ps5_mm_stat_edit(1, 0);
        }
    }
    ps5_pte_group_unlock(o->pmap);
    if (need != 0)
        room_drop(need);
    return err;
}

int ps5_own_set(struct ps5_own *o, ps5_u64 va, const ps5_u64 *pa, const unsigned char *acc, unsigned n)
{
    struct freelist fl;
    ps5_u64 fpa[FREE_BATCH];
    ps5_u32 need;
    ps5_u64 ptpa, w, lo = va & ~(LEAF_2M - 1), hi = (va + (ps5_u64)n * PS5_OWN_PAGE_BYTES + LEAF_2M - 1) & ~(LEAF_2M - 1);
    unsigned i, changed = 0, bcast = 0, seen = 0;
    int err;

    if (pa == 0 || acc == 0 || n == 0 || !in_range(o, va, (ps5_u64)n * PS5_OWN_PAGE_BYTES))
        return E_INVAL;
    for (i = 0; i < n; i++)
        if ((acc[i] & ~(7u | PS5_ACC_A)) != 0 || (acc[i] != 0 && ((acc[i] & PS5_ACC_R) == 0 || (pa[i] & (PS5_OWN_PAGE_BYTES - 1)) != 0 || (pa[i] & ~PS5_PTE_FRAME) != 0)))
            return E_INVAL;
    need = ps5_own_pt_need(o, va, (ps5_u64)n * PS5_OWN_PAGE_BYTES);
    if (need != 0 && !room(need))
        return E_NOMEM;
    fl_open(&fl, fpa, 0);
    ps5_pte_group_lock(o->pmap);
    err = verify(o);
    for (w = lo; err == 0 && w < hi; w += LEAF_2M)
        (void)drop_leaf(o, w, &fl, lo, hi);                 /* a partial operation on a leaf drops it whole */
    for (i = 0; err == 0 && i < n; i++) {
        const ps5_u64 a = va + (ps5_u64)i * PS5_OWN_PAGE_BYTES;
        int e2 = 0;
        volatile ps5_u64 *s = own_slot(o, a, acc[i] != 0, &ptpa, &e2);
        ps5_u64 old, nw;

        if (e2 != 0 || (s == 0 && acc[i] != 0)) {
            err = e2 != 0 ? e2 : E_NOMEM;
            break;
        }
        if (s == 0)
            continue;
        old = ld(s);
        if (acc[i] == 0) {
            if (old != 0 && xchg0(s) != 0) {
                volatile ps5_u64 *c;

                count_down(ptpa, 1);
                o->ptes--;
                changed++;
                bcast++;
                seen |= 1u << PS5_CHG_CLEAR;
                c = count_of(ptpa);
                if (c != 0 && *c == 0)
                    prune(o, a, 1, &fl, lo, hi);
            }
            continue;
        }
        nw = leaf_pte(pa[i], acc[i]);
        if (old != 0 && ((old ^ nw) & ~OWN_PTE_CPUBITS) == 0)
            continue;                                       /* the same frame with the same access: left alone, its accessed bit included (a fault-around re-projection must not make an unused page look used) */
        if (old != 0 && ((old ^ nw) & PS5_PTE_FRAME) == 0)
            nw |= old & PS5_PTE_ACCESSED;                   /* an access change of the same page keeps the use the CPU recorded */
        if (old != 0) {
            const unsigned k = pte_change(old, nw);

            seen |= 1u << k;
            if (CHG_BROADCASTS(k))
                bcast++;
        } else {
            count_up(ptpa);
            o->ptes++;
        }
        st(s, nw);
        changed++;
    }
    if (bcast != 0) {                                       /* a translation a CPU may hold was removed, pointed elsewhere or lost access: every CPU that runs the pmap must drop it */
        inval(o->pmap, va, va + (ps5_u64)n * PS5_OWN_PAGE_BYTES, changed, PS5_INVAL_SLOTS, chg_pick(seen));
    } else if (seen != 0) {                                 /* only access gained on the same frame, or the CPU-owned A/D bits: a stale narrower entry elsewhere takes one fault that finds the PTE already fine
                                                             * (mm_fault.inc) and AMD does not even fault; this CPU drops its own copy */
        const struct ps5_mm_raw *r = ps5_mm_raw_get();
        int local = 0;

        if ((seen & (1u << PS5_CHG_WIDEN)) != 0 && r->invalidate_local != 0)
            local = r->invalidate_local(o->pmap, va, va + (ps5_u64)n * PS5_OWN_PAGE_BYTES);
        ps5_mm_stat_inval_skip(chg_pick(seen), local);
    }
    fl_flush(o, &fl, lo, hi);
    if (changed != 0)
        ps5_mm_stat_edit(changed, 0);
    ps5_pte_group_unlock(o->pmap);
    if (need != 0)
        room_drop(need);
    return err;
}

int ps5_own_set_2m(struct ps5_own *o, ps5_u64 va, ps5_u64 pa, unsigned prot)
{
    struct freelist fl;
    ps5_u64 fpa[FREE_BATCH];
    ps5_u32 need;
    ps5_u64 tpa;
    volatile ps5_u64 *p;
    int err, e2 = 0;

    if ((va & (LEAF_2M - 1)) != 0 || (pa & (LEAF_2M - 1)) != 0 || (pa & ~PS5_PTE_FRAME) != 0 || !in_range(o, va, LEAF_2M) || (prot & ~(7u | PS5_ACC_A)) != 0 || (prot & PS5_ACC_R) == 0)
        return E_INVAL;
    need = ps5_own_pt_need(o, va, LEAF_2M);
    if (need > 0 && !room(need))
        return E_NOMEM;
    fl_open(&fl, fpa, 0);
    ps5_pte_group_lock(o->pmap);
    err = verify(o);
    if (err == 0 && (p = leaf_of(o, va, &tpa)) != 0 && ((ld(p) ^ leaf_2m(pa, prot)) & ~OWN_PTE_CPUBITS) == 0) {
        ps5_pte_group_unlock(o->pmap);                      /* the same leaf with the same access: left alone, its accessed bit included */
        if (need > 0)
            room_drop(need);
        return 0;
    }
    if (err == 0) {
        (void)drop_leaf(o, va, &fl, va, va + LEAF_2M);
        fl_flush(o, &fl, va, va + LEAF_2M);
        p = own_entry(o, va, 0, 2, &tpa, &e2, 0);
        if (p != 0 && ld(p) != 0) {                         /* a page table of 4 KiB entries: clear the window, Sony-style whole, then the PDE is empty */
            ps5_pte_group_unlock(o->pmap);
            (void)ps5_own_unmap(o, va, LEAF_2M);
            ps5_pte_group_lock(o->pmap);
        }
        p = own_entry(o, va, 1, 2, &tpa, &e2, 0);
        if (p == 0 || ld(p) != 0) {
            err = e2 != 0 ? e2 : E_EXIST;
        } else {
            st(p, leaf_2m(pa, prot));
            count_up(tpa);
            ps5_mm_stat_edit(1, 0);
        }
    }
    ps5_pte_group_unlock(o->pmap);
    if (need > 0)
        room_drop(need);
    return err;
}

ps5_u64 ps5_own_unmap_b(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, struct ps5_ibatch *q)
{
    struct freelist fl;
    ps5_u64 a, end, cleared = 0, lo, hi;

    if (!in_range(o, va, bytes))
        return 0;
    end = va + bytes;
    lo = va & ~(LEAF_2M - 1);
    hi = (end + LEAF_2M - 1) & ~(LEAF_2M - 1);
    ib_lock(q, o->pmap);
    fl_open(&fl, 0, q);
    if (verify(o) == 0) {
        for (a = va; a < end;) {
            const ps5_u64 w_end = (a | (LEAF_2M - 1)) + 1 < end ? (a | (LEAF_2M - 1)) + 1 : end;
            ps5_u64 ptpa, tpa, p, n = 0, e;
            int e2 = 0;
            unsigned miss = 0;
            volatile ps5_u64 *pde = own_entry(o, a, 0, 2, &tpa, &e2, &miss), *s, *c;

            if (pde == 0) {                                 /* an absent table above the window: skip everything it spans */
                ps5_u64 span = miss != 0 ? ENTRY_SPAN(miss) : LEAF_2M;

                a = (a | (span - 1)) + 1;
                continue;
            }
            e = ld(pde);
            if (e == 0) {
                a = w_end;
                continue;
            }
            if ((e & PS5_PTE_PS) != 0) {                    /* a leaf: gone whole whatever part of it is asked for */
                if (drop_leaf(o, a & ~(LEAF_2M - 1), &fl, lo, hi))
                    cleared += LEAF_2M / PS5_OWN_PAGE_BYTES;
                a = w_end;
                continue;
            }
            s = own_slot(o, a, 0, &ptpa, &e2);
            if (s == 0 || e2 != 0) {
                a = w_end;
                continue;
            }
            for (p = a; p < w_end; p += PS5_OWN_PAGE_BYTES)
                if (xchg0(&s[(p - a) / PS5_OWN_PAGE_BYTES]) != 0)
                    n++;
            count_down(ptpa, n);
            o->ptes -= n;
            cleared += n;
            c = count_of(ptpa);
            if (n != 0 && c != 0 && *c == 0)
                prune(o, a, 1, &fl, lo, hi);
            a = w_end;
        }
        if (cleared != 0) {
            inval_fl(&fl, o->pmap, va, end, cleared, PS5_INVAL_UNMAP, PS5_CHG_CLEAR);
            ps5_mm_stat_edit((unsigned)cleared, 0);
        }
        fl_flush(o, &fl, lo, hi);
    }
    fl_close(&fl);
    return cleared;
}

ps5_u64 ps5_own_unmap(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes)
{
    struct ps5_ibatch b;
    ps5_u64 n;

    ps5_ibatch_init(&b);
    n = ps5_own_unmap_b(o, va, bytes, &b);
    o->pages -= ps5_ibatch_flush(&b);
    return n;
}

/* exact = 1: every present PTE gets exactly `prot` (never creates a mapping).  exact = 0: access &= prot, no READ left clears the PTE (never an upgrade). */
static int prot_range(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned prot, int exact, struct ps5_ibatch *q)
{
    struct freelist fl;
    ps5_u64 a, end = va + bytes, changed = 0, lo = va & ~(LEAF_2M - 1), hi = (end + LEAF_2M - 1) & ~(LEAF_2M - 1);
    unsigned chgset = 0;
    int err;

    ib_lock(q, o->pmap);
    fl_open(&fl, 0, q);
    err = verify(o);
    if (err == 0) {
        for (a = va; a < end;) {
            ps5_u64 ptpa, tpa, old, n, e;
            int e2 = 0;
            unsigned miss = 0;
            volatile ps5_u64 *pde = own_entry(o, a, 0, 2, &tpa, &e2, &miss), *s;

            if (pde == 0) {
                ps5_u64 span = miss != 0 ? ENTRY_SPAN(miss) : LEAF_2M;

                a = (a | (span - 1)) + 1;
                continue;
            }
            e = ld(pde);
            if (e == 0) {
                a = (a | (LEAF_2M - 1)) + 1;
                continue;
            }
            if ((e & PS5_PTE_PS) != 0) {                    /* a PROTECT touching a leaf drops it whole */
                if (drop_leaf(o, a & ~(LEAF_2M - 1), &fl, lo, hi))
                    changed++, chgset |= 1u << PS5_CHG_CLEAR;
                a = (a | (LEAF_2M - 1)) + 1;
                continue;
            }
            s = own_slot(o, a, 0, &ptpa, &e2);
            if (s == 0 || e2 != 0) {
                a = (a | (LEAF_2M - 1)) + 1;
                continue;
            }
            {
                const ps5_u64 wbase = a & ~(LEAF_2M - 1), w_end = wbase + LEAF_2M < end ? wbase + LEAF_2M : end, a0 = a;
                volatile ps5_u64 *c;

                for (; a < w_end; a += PS5_OWN_PAGE_BYTES) {
                    volatile ps5_u64 *q = &s[(a - a0) / PS5_OWN_PAGE_BYTES];

                    old = ld(q);
                    for (;;) {
                        unsigned acc;

                        if (old == 0)
                            break;
                        acc = exact ? prot : (pte_access(old) & prot);
                        if ((acc & PS5_ACC_R) == 0) {          /* nothing readable remains: the entry goes */
                            if (xchg0(q) != 0) {
                                count_down(ptpa, 1);
                                o->ptes--;
                                changed++, chgset |= 1u << PS5_CHG_CLEAR;
                            }
                            break;
                        }
                        n = pte_with_access(old, acc);
                        if (n == old)
                            break;
                        if (__atomic_compare_exchange_n((volatile u64a *)q, &old, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                            changed++, chgset |= 1u << pte_change(old, n);
                            break;
                        }                                       /* the CPU set accessed/dirty meanwhile: retry on the fresh value */
                    }
                }
                c = count_of(ptpa);
                if (c != 0 && *c == 0)
                    prune(o, wbase, 1, &fl, lo, hi);
            }
        }
        if (changed != 0) {
            inval_fl(&fl, o->pmap, va, end, changed, PS5_INVAL_PROT, chg_pick(chgset));
            ps5_mm_stat_edit((unsigned)changed, 0);
        }
        fl_flush(o, &fl, lo, hi);
    }
    fl_close(&fl);
    return err != 0 ? -err : (int)changed;
}

static int protect_one(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned prot, int exact)
{
    struct ps5_ibatch b;
    int r;

    ps5_ibatch_init(&b);
    r = prot_range(o, va, bytes, prot, exact, &b);
    o->pages -= ps5_ibatch_flush(&b);
    return r;
}

int ps5_own_protect(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned prot)
{
    if (!in_range(o, va, bytes) || (prot & ~7u) != 0 || (prot & PS5_ACC_R) == 0)
        return -E_INVAL;
    return protect_one(o, va, bytes, prot, 1);
}

int ps5_own_restrict(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned allowed)
{
    if (!in_range(o, va, bytes) || (allowed & ~7u) != 0)
        return -E_INVAL;
    return protect_one(o, va, bytes, allowed, 0);
}

int ps5_own_restrict_b(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned allowed, struct ps5_ibatch *q)
{
    if (!in_range(o, va, bytes) || (allowed & ~7u) != 0)
        return -E_INVAL;
    return prot_range(o, va, bytes, allowed, 0, q);
}

int ps5_own_read(struct ps5_own *o, ps5_u64 va, ps5_u64 *pte)
{
    ps5_u64 ptpa;
    int e2 = 0, err;
    volatile ps5_u64 *s;

    if (o == 0 || o->pmap == 0 || pte == 0 || (va & (PS5_OWN_PAGE_BYTES - 1)) != 0 || va < o->base || va - o->base >= o->span)
        return E_INVAL;
    ps5_pte_group_lock(o->pmap);
    err = verify(o);
    if (err == 0) {
        ps5_u64 tpa;
        volatile ps5_u64 *pde = own_entry(o, va, 0, 2, &tpa, &e2, 0);

        if (pde != 0 && (ld(pde) & PS5_PTE_PS) != 0) {      /* a 2 MiB leaf: the PTE this page would have */
            const ps5_u64 l = ld(pde);

            *pte = (l & ~(PS5_PTE_PS | PS5_PTE_FRAME)) | ((l & PS5_PTE_FRAME & ~(LEAF_2M - 1)) + (va & (LEAF_2M - 1)));
        } else {
            s = own_slot(o, va, 0, &ptpa, &e2);
            *pte = s != 0 && e2 == 0 ? ld(s) : 0;
        }
        err = *pte != 0 ? 0 : E_NOENT;
    }
    ps5_pte_group_unlock(o->pmap);
    return err;
}

/* Give back every table below `pa` (a table of level lvl) and then pa itself.  Only pages the reserve says we still hold are read or returned (a page Sony freed itself, and maybe reused, is never touched).  Returns how
 * many tables of somebody else's hang below: a table that is not ours under our anchor means Sony walked in. */
static unsigned free_tree(ps5_u64 pa, unsigned lvl, unsigned own_id)
{
    volatile ps5_u64 *t;
    unsigned i, foreign = 0;

    if (!ps5_ptres_page_owned(pa))
        return 0;
    lkl_pgown_pt_check("pt-release", pa, own_id, PGO_HERE);
    t = tbl(pa);
    if (lvl > 1) {
        for (i = 0; i < PT_ENTRIES; i++) {
            ps5_u64 e = ld(&t[i]);

            if (e == 0 || (e & PS5_PTE_PS) != 0)
                continue;
            if (ps5_ptres_page_owned(e & PS5_PTE_FRAME))
                foreign += free_tree(e & PS5_PTE_FRAME, lvl - 1, own_id);
            else
                foreign++;
        }
    }
    ps5_ptres_page_put(pa);
    return foreign;
}

int ps5_own_release(struct ps5_own *o)
{
    volatile ps5_u64 *slot;
    int lost, match;
    unsigned foreign;

    if (o == 0 || o->pmap == 0)
        return 0;
    ps5_pte_group_lock(o->pmap);
    match = anchor_match(o);
    lost = o->lost || !match || !ps5_ptres_page_owned(o->top_pa);
    if (match) {                                            /* even when a table of Sony's was seen under it or the top page is no longer ours: Sony must find its own empty entry, not a pointer at our table */
        slot = anchor_slot(o);
        (void)xchg0(slot);
    }
    inval(o->pmap, o->base, o->base + o->span, 0, PS5_INVAL_OTHER, PS5_CHG_OTHER);             /* before a single page of the subtree can be handed to anyone else */
    foreign = free_tree(o->top_pa, o->level - 1, lkl_pgown_owner(o->pmap));
    ps5_pte_group_unlock(o->pmap);
    o->pmap = 0;
    o->top_pa = 0;
    o->pages = 0;
    o->ptes = 0;
    return lost || foreign != 0 ? E_NODEV : 0;
}

/* ---- an owned address space: the user half of a pmap Sony never populates (a placeholder-only endpoint vmspace) ------------------------------------------------------------------------------------------ */

/* The subtree of the 512 GiB slot of va: found (an entry of ours), installed (alloc) or absent.  The ctx lives on the caller's stack: the tables carry everything (their entry counts are in the reserve's nodes). */
static int as_ctx(void *pmap, ps5_u64 va, int alloc, struct ps5_own *o)
{
    volatile ps5_u64 *pml4;
    ps5_u64 e;

    if (pmap == 0 || (va >> 47) != 0)
        return E_INVAL;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return E_NOENT;
    e = ld(&pml4[IDX(va, 4)]);
    if (e == 0) {
        if (!alloc)
            return E_NOENT;
        return ps5_own_install(o, pmap, va & ~(PS5_OWN_SLOT_BYTES - 1), 4);
    }
    if ((e & PS5_PTE_V) == 0 || !ps5_ptres_page_owned(e & PS5_PTE_FRAME))
        return E_EXIST;                                     /* Sony populated this slot: nothing of ours may be written there */
    o->pmap = pmap;
    o->base = va & ~(PS5_OWN_SLOT_BYTES - 1);
    o->span = PS5_OWN_SLOT_BYTES;
    o->level = 4;
    o->pml4e = 0;
    o->parent_pa = 0;
    o->value = e;
    o->top_pa = e & PS5_PTE_FRAME;
    o->pages = 0;
    o->lost = 0;
    o->ptes = 0;
    return 0;
}

int ps5_own_as_set(void *pmap, ps5_u64 va, const ps5_u64 *pa, const unsigned char *acc, unsigned n)
{
    struct ps5_own o;
    unsigned i, any = 0;
    int err;

    if (pmap == 0 || pa == 0 || acc == 0 || n == 0 || (va & (PS5_OWN_PAGE_BYTES - 1)) != 0 || (va >> 47) != 0 || ((va + (ps5_u64)n * PS5_OWN_PAGE_BYTES - 1) >> 39) != (va >> 39))
        return E_INVAL;
    for (i = 0; i < n; i++)
        if (acc[i] != 0)
            any = 1;
    err = as_ctx(pmap, va, any, &o);
    if (err == E_NOENT && !any)
        return 0;                                           /* clearing pages of a slot that has nothing */
    if (err != 0)
        return err;
    return ps5_own_set(&o, va, pa, acc, n);
}

int ps5_own_as_set_2m(void *pmap, ps5_u64 va, ps5_u64 pa, unsigned prot)
{
    struct ps5_own o;
    int err = as_ctx(pmap, va, 1, &o);

    return err != 0 ? err : ps5_own_set_2m(&o, va, pa, prot);
}

static ps5_u64 as_each(void *pmap, ps5_u64 va, ps5_u64 bytes, unsigned allowed, int unmap, struct ps5_ibatch *q)
{
    ps5_u64 cur = va, end = va + bytes, n = 0;

    if (pmap == 0 || bytes == 0 || (va & (PS5_OWN_PAGE_BYTES - 1)) != 0 || (bytes & (PS5_OWN_PAGE_BYTES - 1)) != 0 || end < va || end > (1ull << 47))
        return 0;
    while (cur < end) {
        const ps5_u64 slot_end = (cur | (PS5_OWN_SLOT_BYTES - 1)) + 1, stop = slot_end < end ? slot_end : end;
        struct ps5_own o;

        if (as_ctx(pmap, cur, 0, &o) == 0) {
            if (unmap) {
                n += ps5_own_unmap_b(&o, cur, stop - cur, q);
            } else {
                int r = ps5_own_restrict_b(&o, cur, stop - cur, allowed, q);

                if (r > 0)
                    n += (ps5_u64)r;
            }
        }
        cur = stop;
    }
    return n;
}

ps5_u64 ps5_own_as_unmap_b(void *pmap, ps5_u64 va, ps5_u64 bytes, struct ps5_ibatch *q)
{
    return as_each(pmap, va, bytes, 0, 1, q);
}

ps5_u64 ps5_own_as_restrict_b(void *pmap, ps5_u64 va, ps5_u64 bytes, unsigned allowed, struct ps5_ibatch *q)
{
    return as_each(pmap, va, bytes, allowed, 0, q);
}

ps5_u64 ps5_own_as_unmap(void *pmap, ps5_u64 va, ps5_u64 bytes)
{
    struct ps5_ibatch b;
    ps5_u64 n;

    ps5_ibatch_init(&b);
    n = as_each(pmap, va, bytes, 0, 1, &b);
    ps5_ibatch_flush(&b);
    return n;
}

ps5_u64 ps5_own_as_restrict(void *pmap, ps5_u64 va, ps5_u64 bytes, unsigned allowed)
{
    struct ps5_ibatch b;
    ps5_u64 n;

    ps5_ibatch_init(&b);
    n = as_each(pmap, va, bytes, allowed, 0, &b);
    ps5_ibatch_flush(&b);
    return n;
}

unsigned ps5_own_as_release(void *pmap)
{
    volatile ps5_u64 *pml4;
    unsigned i, n = 0;

    if (pmap == 0)
        return 0;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    for (i = 0; i < USER_SLOTS; i++) {
        struct ps5_own o;

        if (as_ctx(pmap, (ps5_u64)i << 39, 0, &o) == 0) {
            (void)ps5_own_release(&o);
            n++;
        }
    }
    return n;
}

unsigned ps5_own_as_evict(void *pmap, ps5_u64 avoid, ps5_u64 *cursor)
{
    unsigned s, k;
    ps5_u64 start = cursor != 0 ? *cursor : 0;

    if (pmap == 0)
        return 0;
    for (s = 0; s < 2 * USER_SLOTS; s++) {                  /* every slot once, beginning at the cursor, wrapping */
        const ps5_u64 slot_base = ((start >> 39) + s) % USER_SLOTS << 39;
        struct ps5_own o;

        if (as_ctx(pmap, slot_base, 0, &o) != 0)
            continue;
        ps5_pte_group_lock(pmap);
        if (verify(&o) == 0) {
            volatile ps5_u64 *pdp = tbl(o.top_pa);

            for (k = 0; k < PT_ENTRIES; k++) {
                const ps5_u64 gib = slot_base + ((ps5_u64)k << 30);
                ps5_u64 e = ld(&pdp[k]);

                if (e == 0 || gib == (avoid & ~(PS5_OWN_WINDOW_BYTES - 1)) || (e & PS5_PTE_PS) != 0 || !ps5_ptres_page_owned(e & PS5_PTE_FRAME))
                    continue;
                (void)xchg0(&pdp[k]);
                count_down(o.top_pa, 1);
                inval(pmap, gib, gib + PS5_OWN_WINDOW_BYTES, 0, PS5_INVAL_OTHER, PS5_CHG_OTHER);
                free_tree(e & PS5_PTE_FRAME, 2, lkl_pgown_owner(pmap));
                if (cursor != 0)
                    *cursor = gib + PS5_OWN_WINDOW_BYTES >= (1ull << 47) ? 0 : gib + PS5_OWN_WINDOW_BYTES;
                ps5_pte_group_unlock(pmap);
                return 1;
            }
        }
        ps5_pte_group_unlock(pmap);
    }
    return 0;
}

int ps5_own_as_next(void *pmap, ps5_u64 start, ps5_u64 end, ps5_u64 *va, ps5_u64 *pa, unsigned *prot)
{
    ps5_u64 a = start & ~(PS5_OWN_PAGE_BYTES - 1);

    while (a < end) {
        struct ps5_own o;
        ps5_u64 pte, slot_end = (a | (PS5_OWN_SLOT_BYTES - 1)) + 1;

        if (as_ctx(pmap, a, 0, &o) != 0) {
            a = slot_end;
            continue;
        }
        for (; a < end && a < slot_end;) {
            ps5_u64 tpa;
            int e2 = 0;
            unsigned miss = 0;
            volatile ps5_u64 *pde;

            ps5_pte_group_lock(pmap);
            pde = own_entry(&o, a, 0, 2, &tpa, &e2, &miss);
            if (pde == 0) {
                ps5_u64 span = miss != 0 ? ENTRY_SPAN(miss) : LEAF_2M;

                ps5_pte_group_unlock(pmap);
                a = (a | (span - 1)) + 1;
                continue;
            }
            ps5_pte_group_unlock(pmap);
            if (ld(pde) == 0) {
                a = (a | (LEAF_2M - 1)) + 1;
                continue;
            }
            if (ps5_own_read(&o, a, &pte) == 0 && pte_access(pte) != 0) {
                *va = a;
                *pa = pte & PS5_PTE_FRAME;
                *prot = pte_access(pte);
                return 0;
            }
            a += PS5_OWN_PAGE_BYTES;
        }
    }
    return E_NOENT;
}

/*
 * Accessed bit (memory-design 3.6.1; ps5_ownpt.h).  No lock at all: the caller holds a Linux PTE spinlock, and Sony's pmap mutex can sleep.  It is safe because an entry is
 * followed only to a frame of the page-table reserve (ps5_ptres_page_owned, itself lock-free): reserve pages only ever hold page tables, stay mapped in the DMAP until the
 * guest has stopped, and keep their free-list links outside the page (ps5_ptpool.c res_node).  A table unlinked, freed or reused while it is walked is still a page table, and
 * the only store is one atomic AND of the accessed bit of a valid entry: the worst a race can do is give one page a wrong age, never change a translation.
 */
int ps5_own_as_young(void *pmap, ps5_u64 va, ps5_u64 bytes)
{
    volatile ps5_u64 *pml4;
    const ps5_u64 end = va + bytes, abit = PS5_PTE_ACCESSED;
    ps5_u64 a = va & ~(PS5_OWN_PAGE_BYTES - 1);
    int young = 0;

    if (pmap == 0 || bytes == 0 || end < va || end > (1ull << 47))
        return 0;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    while (a < end) {
        volatile ps5_u64 *t = pml4;
        unsigned lvl = 4;
        ps5_u64 e = ld(&t[IDX(a, 4)]);

        if ((e & PS5_PTE_V) != 0 && ps5_ptres_page_owned(e & PS5_PTE_FRAME)) {   /* only a slot of ours: never a Sony table */
            for (;;) {
                t = tbl(e & PS5_PTE_FRAME);
                lvl--;
                e = ld(&t[IDX(a, lvl)]);
                if ((e & PS5_PTE_V) == 0 || lvl == 1 || (e & PS5_PTE_PS) != 0 || !ps5_ptres_page_owned(e & PS5_PTE_FRAME))
                    break;
            }
            if (lvl == 1) {                                 /* a page table: every entry of the range it holds */
                const ps5_u64 t_end = (a | (ENTRY_SPAN(2) - 1)) + 1, stop = t_end < end ? t_end : end;

                for (; a < stop; a += PS5_OWN_PAGE_BYTES) {
                    volatile ps5_u64 *p = &t[IDX(a, 1)];
                    const ps5_u64 pte = ld(p);

                    if ((pte & PS5_PTE_V) != 0 && (pte & abit) != 0 && (__atomic_fetch_and((volatile u64a *)p, ~abit, __ATOMIC_RELAXED) & abit) != 0)
                        young = 1;
                }
                continue;
            }
            if (lvl == 2 && (e & PS5_PTE_V) != 0 && (e & PS5_PTE_PS) != 0 && (e & abit) != 0 &&
                (__atomic_fetch_and((volatile u64a *)&t[IDX(a, 2)], ~abit, __ATOMIC_RELAXED) & abit) != 0)
                young = 1;                                  /* a 2 MiB leaf: one bit for the whole window */
        }
        a = (a | (ENTRY_SPAN(lvl) - 1)) + 1;                /* past the entry that ended the walk (absent, a leaf, not ours) */
    }
    return young;
}

ps5_u64 ps5_own_as_resident(void *pmap)
{
    ps5_u64 n = 0;
    unsigned s, k, j;

    for (s = 0; s < USER_SLOTS; s++) {
        struct ps5_own o;
        volatile ps5_u64 *pdp;

        if (as_ctx(pmap, (ps5_u64)s << 39, 0, &o) != 0)
            continue;
        pdp = tbl(o.top_pa);
        for (k = 0; k < PT_ENTRIES; k++) {
            const ps5_u64 e = ld(&pdp[k]);
            volatile ps5_u64 *pd;

            if (e == 0 || (e & PS5_PTE_PS) != 0 || !ps5_ptres_page_owned(e & PS5_PTE_FRAME))
                continue;
            pd = tbl(e & PS5_PTE_FRAME);
            for (j = 0; j < PT_ENTRIES; j++) {
                const ps5_u64 pe = ld(&pd[j]);
                volatile ps5_u64 *c;

                if (pe == 0)
                    continue;
                if ((pe & PS5_PTE_PS) != 0) {
                    n += LEAF_2M / PS5_OWN_PAGE_BYTES;
                    continue;
                }
                c = count_of(pe & PS5_PTE_FRAME);
                if (c != 0)
                    n += *c;
            }
        }
    }
    return n;
}

unsigned ps5_own_as_trim(void *pmap, ps5_u64 va)
{
    struct ps5_own o;
    volatile ps5_u64 *c;

    if (as_ctx(pmap, va, 0, &o) != 0)
        return 0;
    c = count_of(o.top_pa);
    if (c == 0 || *c != 0)
        return 0;                                           /* something is still mapped below this PML4E: it stays */
    (void)ps5_own_release(&o);
    return 1;
}

void ps5_own_learn(void *pmap)
{
    volatile ps5_u64 *pml4;

    if (pmap == 0 || (tmpl_get(4) != 0 && tmpl_get(3) != 0 && tmpl_get(2) != 0))
        return;
    ps5_pte_group_lock(pmap);
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 != 0)
        learn_pml4(pml4);
    ps5_pte_group_unlock(pmap);
}

void ps5_own_template_clear(void)
{
    unsigned l;

    for (l = 0; l < 5; l++)
        __atomic_store_n(&tmpl_flags[l], 0, __ATOMIC_RELEASE);
}

int ps5_own_as_slot(void *pmap, ps5_u64 va)
{
    volatile ps5_u64 *pml4;
    ps5_u64 e;

    if (pmap == 0 || (va >> 47) != 0)
        return -E_INVAL;
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return -E_NOENT;
    e = ld(&pml4[IDX(va, 4)]);
    if (e == 0)
        return PS5_OWN_SLOT_EMPTY;
    return ps5_ptres_page_owned(e & PS5_PTE_FRAME) ? PS5_OWN_SLOT_OURS : PS5_OWN_SLOT_FOREIGN;
}
