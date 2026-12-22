/*
 * ps5_ad_shmmap.c - see ps5_ad_shmmap.h and docs/ps5_ad/shmmap.md (every constant below carries its evidence in that table: `dis A-B` = kernel_1060.bin, raw image offsets,
 * capstone via build/ps5core-work/kdis.py).  Position independent, no libc, no recursion; the only thing that sleeps is vm_page_grab / the pager (as in Sony's uiomove_object).
 */
#include "ps5_ad_shmmap.h"
#include "lkl_kimports.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#ifdef LKL_SMP
#include "lkl_host.h"
#endif

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) shmmap_u64a;
#define U64(p) (*(shmmap_u64a *)&(p))

static struct ps5_shmmap_raw raw;
static struct ps5_shmmap_stats stats;

/* struct file (dis 0x749730-0x749742 finit: f_data +0, f_type +0x20; 0x746399 cmp word [fp+0x20], 8; 0x818fdc mov edx, 8 before finit) */
#define FILE_DATA ps5_fw(PS5_FW_KABI_OFFSET_FILE_F_DATA)
#define FILE_TYPE ps5_fw(PS5_FW_PS5_OFF_FILE_F_TYPE)
#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_SHM)

/* struct shmfd: shm_size +0 (dis 0x818529 shm_dotruncate compares [shmfd] with the length), shm_object +8 (0x81794b mov rdi,[rbx+8] = the object handed to uiomove_object, 0x818ab6
 * mov [shmfd+8], obj in shm_alloc), shm_kmappings +0x20 (0x818563 cmp dword [shmfd+0x20], 0 under the object lock taken at 0x818524: EBUSY 0x10 at 0x818575) */
#define SHMFD_SIZE ps5_fw(PS5_FW_PS5_OFF_SHMFD_SIZE)
#define SHMFD_OBJECT ps5_fw(PS5_FW_PS5_OFF_SHMFD_OBJECT)
#define SHMFD_KMAP ps5_fw(PS5_FW_PS5_OFF_SHMFD_KMAPPINGS)

/* struct vm_object: the rwlock at +0x18 (0x818519 lea r15,[obj+0x18]; call 0x7ecec0), the type byte at +0x9d (0x8180db movzx eax, byte [r14+0x9d]) */
#define OBJ_LOCK ps5_fw(PS5_FW_PS5_OFF_VM_OBJECT_LOCK_WORD)
#define OBJ_TYPE ps5_fw(PS5_FW_PS5_OFF_VM_OBJECT_TYPE)
/* struct pagerops: pgo_haspage +0x38 (0x8180fc), pgo_pageunswapped +0x40 (0x8182d8), called as (obj, pindex, 0, 0) / (m) */
#define PGO_HASPAGE ps5_fw(PS5_FW_PS5_OFF_PAGEROPS_PGO_HASPAGE)
#define PGO_UNSWAPPED ps5_fw(PS5_FW_PS5_OFF_PAGEROPS_PGO_PAGEUNSWAPPED)

/* struct vm_page (0x78 bytes, one per 16 KiB page): phys_addr +0x30 (page lock stripe: 0x818457), busy_lock +0x5c (0x8181fb lock cmpxchg 2 -> 1, 0xb853b3 1 -> 2), valid +0x6c
 * (0x81815b cmp dword [m+0x6c], -1), dirty +0x70 (0x8182c2 mov dword [m+0x70], 0xffffffff) */
#define PG_PHYS ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR)
#define PG_BUSY ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_BUSY)
#define PG_VALID ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_VALID)
#define PG_DIRTY ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_DIRTY)
#define PG_BUSY_EXCL ps5_fw(PS5_FW_PS5_CONST_PG_BUSY_EXCL)
#define PG_BUSY_FREE ps5_fw(PS5_FW_PS5_CONST_PG_BUSY_FREE)
#define PG_BITS_ALL ps5_fw(PS5_FW_PS5_CONST_PG_BITS_ALL)
#define PG_SHIFT ps5_fw(PS5_FW_PS5_CONST_PG_SHIFT)
#define PG_SZ ps5_fw(PS5_FW_PS5_CONST_VM_PAGE_SIZE)
#define PQ_INACTIVE ps5_fw(PS5_FW_PS5_CONST_PQ_INACTIVE) /*  dis 0xb84c01 (vm_page_deactivate stores queue 0), 0xb84aa0-0xb84aa2 (unwire: queue 0 clears the 0x40 flag) */
#define LOCK_STRIPE ps5_fw(PS5_FW_PS5_CONST_LOCK_STRIPE) /*  dis 0x818457-0x818462: ((u32)m->phys_addr >> 15) & 0x3fc0, + array base + 0x18 */
#define LOCK_WORD_OFF ps5_fw(PS5_FW_PS5_OFF_LOCK_WORD_OFF)

#define QENTER_BATCH   32u
#define GRAB_NOWAIT ((int)ps5_fw(PS5_FW_PS5_CONST_VM_ALLOC_NOWAIT)) /*  dis 0xb85278: a set bit 15 returns NULL instead of vm_wait / a busy sleep */

static void ring(const char *what)
{
    PS5_STAT_INC(stats.refused);
    lkl_printf("ps5: shm_map refused: %s\n", what);
}

/* ---- the live-mapping table: lock free (a slot is claimed by one compare-and-swap, published by a release store) ---- */
#define ST_FREE        0u
#define ST_RESERVED    1u                  /* claimed by a shm_map in progress / a shm_unmap that won the entry */
#define ST_USED        2u
#ifdef LKL_SMP
#define ST_MASK 3u
#endif
struct ent {
    ps5_u64 shmfd;
    ps5_u64 kva;                           /* first mapped byte (the guard page is the 16 KiB below) */
    ps5_u64 size;                          /* bytes, as the caller passed them */
    ps5_u32 first;                         /* object page index of the first page */
    ps5_u32 state;
};
static struct ent tab[PS5_SHMMAP_MAX];

static int slot_reserve(void)
{
    ps5_u32 i;

    for (i = 0; i < PS5_SHMMAP_MAX; i++) {
#ifdef LKL_SMP
        ps5_u32 want = __atomic_load_n(&tab[i].state, __ATOMIC_RELAXED);

        if ((want & ST_MASK) == ST_FREE &&
            __atomic_compare_exchange_n(&tab[i].state, &want, want | ST_RESERVED, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
#else
        ps5_u32 want = ST_FREE;

        if (__atomic_load_n(&tab[i].state, __ATOMIC_RELAXED) == ST_FREE &&
            __atomic_compare_exchange_n(&tab[i].state, &want, ST_RESERVED, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
#endif
            return (int)i;
    }
    return -1;
}

static void slot_release(int i)
{
#ifdef LKL_SMP
    ps5_u32 lifetime = __atomic_load_n(&tab[i].state, __ATOMIC_RELAXED) & ~ST_MASK;

    __atomic_store_n(&tab[i].state, lifetime + ST_MASK + 1, __ATOMIC_RELEASE);
#else
    __atomic_store_n(&tab[i].state, ST_FREE, __ATOMIC_RELEASE);
#endif
}

/* the entry that is exactly (shmfd, kva, size), taken for teardown; -1 when there is none */
static int slot_take(ps5_u64 shmfd, ps5_u64 kva, ps5_u64 size)
{
    ps5_u32 i;

    for (i = 0; i < PS5_SHMMAP_MAX; i++) {
#ifdef LKL_SMP
        ps5_u32 want = __atomic_load_n(&tab[i].state, __ATOMIC_ACQUIRE);

        if ((want & ST_MASK) != ST_USED ||
            __atomic_load_n(&tab[i].kva, __ATOMIC_RELAXED) != kva ||
            __atomic_load_n(&tab[i].shmfd, __ATOMIC_RELAXED) != shmfd ||
            __atomic_load_n(&tab[i].size, __ATOMIC_RELAXED) != size)
            continue;
        if (__atomic_compare_exchange_n(&tab[i].state, &want, (want & ~ST_MASK) | ST_RESERVED, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
#else
        ps5_u32 want = ST_USED;

        if (__atomic_load_n(&tab[i].state, __ATOMIC_ACQUIRE) != ST_USED || tab[i].kva != kva || tab[i].shmfd != shmfd || tab[i].size != size)
            continue;
        if (__atomic_compare_exchange_n(&tab[i].state, &want, ST_RESERVED, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
#endif
            return (int)i;
    }
    return -1;
}

/* ---- file / object access ---- */
static char *shmfd_of(void *fp)
{
    char *shmfd;

    if (fp == 0 || *(volatile ps5_u16 *)((char *)fp + FILE_TYPE) != DTYPE_SHM)
        return 0;
    shmfd = *(char *volatile *)((char *)fp + FILE_DATA);
    return shmfd;
}

static void obj_lock(char *obj)
{
    raw.rw_wlock(obj + OBJ_LOCK, 0, 0);
}

static void obj_unlock(char *obj)
{
    raw.rw_wunlock(obj + OBJ_LOCK, 0, 0);
}

static void *page_lock_word(char *m)
{
    ps5_u32 phys = *(volatile ps5_u32 *)(m + PG_PHYS);

    return (void *)(raw.page_locks + ((phys >> ps5_fw(PS5_FW_PS5_CONST_PAGE_LOCK_STRIPE_SHIFT)) & LOCK_STRIPE) + LOCK_WORD_OFF);
}

static void page_lock(char *m)
{
    raw.mtx_lock(page_lock_word(m), 0, 0, 0);
}

static void page_unlock(char *m)
{
    raw.mtx_unlock(page_lock_word(m), 0, 0, 0);
}

static int cfi_member(ps5_u64 f, ps5_u64 lo, ps5_u32 n)
{
    ps5_u64 d = f - lo;
    ps5_u64 rot = (d >> 3) | (d << 61);           /* dis 0x818106-0x818117: (f - base) ror 3 <= n - 1 */

    return rot < (ps5_u64)n;
}

static void xunbusy(char *m)
{
    ps5_u32 want = PG_BUSY_EXCL;

    /* dis 0x8181f1-0x818207: lock cmpxchg [m+0x5c], 1 (from 2); the slow path 0xb80e60 when waiters are queued */
    if (!__atomic_compare_exchange_n((ps5_u32 *)(m + PG_BUSY), &want, PG_BUSY_FREE, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        raw.page_xunbusy(m);
}

/*
 * One page of the object, wired and dirty, valid contents.  The object lock is held on entry and on return (vm_page_grab and the pager release it while they sleep).
 * The sequence is uiomove_object's (dis 0x818140-0x81826f) with a wire where it holds the page and the dirty marking of its write path (0x8182b2-0x81830f).
 * `grab` = 0 sleeps for a free page (vm_wait) and for a busied one; GRAB_NOWAIT answers EAGAIN instead.  (A paged-out page is still read by the pager: I/O, no allocation.)
 */
static int page_wired(char *obj, ps5_u64 pindex, int grab, void **out)
{
    char *m;
    ps5_u64 ops, haspage, unswapped;

    ops = *(volatile shmmap_u64a *)(raw.pager_ops + (ps5_u64)*(volatile ps5_u8 *)(obj + OBJ_TYPE) * 8);
    if (ops == 0) {
        ring("object pager has no ops");
        return PS5_SHMMAP_EIO;
    }
    haspage = *(volatile shmmap_u64a *)(ops + PGO_HASPAGE);
    unswapped = *(volatile shmmap_u64a *)(ops + PGO_UNSWAPPED);
    if (!cfi_member(haspage, raw.cfi_haspage_lo, raw.cfi_haspage_n) ||
        (unswapped != 0 && !cfi_member(unswapped, raw.cfi_unswapped_lo, raw.cfi_unswapped_n))) {
        ring("pager function outside its CFI table");
        return PS5_SHMMAP_EIO;
    }
    m = raw.page_grab(obj, pindex, grab);              /* dis 0x81814c: edx = 0, the page comes back exclusively busied (0xb85253-0xb853b8) */
    if (m == 0)
        return grab != 0 ? PS5_SHMMAP_EAGAIN : PS5_SHMMAP_ENOMEM;
    if (*(volatile ps5_u32 *)(m + PG_VALID) != PG_BITS_ALL) {
        if (((int (*)(void *, ps5_u64, void *, void *))haspage)(obj, pindex, 0, 0) == 0) {      /* dis 0x8181b2: call r13 (obj, idx, 0, 0) */
            raw.page_zero_invalid(m, 1);               /* dis 0x8181e0-0x8181e8: nothing backs the page: zero fill */
            PS5_STAT_INC(stats.zerofill);
        } else {
            if (raw.pager_getpages(obj, (void **)&m, 1, 0, 0) != 0) {      /* dis 0x8181ca (rdi obj, rsi &m, edx 1, ecx 0, r8d 0) */
                page_lock(m);                          /* dis 0x818429-0x818494: the error path frees the busied page under its lock and answers EIO */
                raw.page_free(m);
                page_unlock(m);
                ring("page-in failed");
                return PS5_SHMMAP_EIO;
            }
            PS5_STAT_INC(stats.pagein);
        }
    }
    *(volatile ps5_u32 *)(m + PG_DIRTY) = PG_BITS_ALL;
    if (unswapped != 0)
        ((void (*)(void *))unswapped)(m);
    page_lock(m);
    raw.page_wire(m);
    page_unlock(m);
    xunbusy(m);
    *out = m;
    return 0;
}

/* Unwire `n` pages of the object from `first` (the pages are resident: wired pages cannot leave the object) and drop one shm_kmappings count when `unmap`. */
static void pages_unwire(char *obj, char *shmfd, ps5_u64 first, ps5_u64 n, int unmap)
{
    ps5_u64 i;
    int lost = 0;

    obj_lock(obj);
    for (i = 0; i < n; i++) {
        char *m = raw.page_lookup(obj, first + i);      /* dis 0x560b06 (vm_thread_dispose: lookup, page lock, unwire) */

        if (m == 0) {
            lost = 1;
            PS5_STAT_INC(stats.lost_pages);
            continue;
        }
        page_lock(m);
        (void)raw.page_unwire(m, PQ_INACTIVE);
        page_unlock(m);
    }
    if (unmap)
        *(volatile int *)(shmfd + SHMFD_KMAP) -= 1;
    obj_unlock(obj);
    if (lost)
        ring("a wired page was not in its object");
}

static int map_range(void *fp, unsigned long size, long long offset, void **memp, int grab)
{
    char *shmfd = shmfd_of(fp), *obj;
    ps5_u64 n16, first, shm_size, base, kva, done;
    void *ma[QENTER_BATCH];
    int slot, e = 0;
    ps5_u32 i, k;

    if (shmfd == 0 || memp == 0 || size == 0 || offset < 0)
        return PS5_SHMMAP_EINVAL;
    if ((ps5_u64)offset + (ps5_u64)size < (ps5_u64)size)
        return PS5_SHMMAP_EINVAL;
    obj = *(char *volatile *)(shmfd + SHMFD_OBJECT);
    if (obj == 0)
        return PS5_SHMMAP_EINVAL;
    if (((ps5_u64)offset & (PG_SZ - 1)) != 0) {                     /* an object page is 16 KiB: a window cannot start inside one */
        ring("offset is not a multiple of 16 KiB");
        return PS5_SHMMAP_EINVAL;
    }
    n16 = ((ps5_u64)size + PG_SZ - 1) >> PG_SHIFT;
    first = (ps5_u64)offset >> PG_SHIFT;
    if (first + n16 > 0xffffffffull)
        return PS5_SHMMAP_EINVAL;
    slot = slot_reserve();
    if (slot < 0) {
        ring("mapping table full");
        return PS5_SHMMAP_ENOMEM;
    }
    obj_lock(obj);
    shm_size = *(volatile ps5_u64 *)(shmfd + SHMFD_SIZE);
    if ((ps5_u64)offset >= shm_size || (ps5_u64)offset + (ps5_u64)size > shm_size) {      /* FreeBSD's bound check, byte exact */
        obj_unlock(obj);
        slot_release(slot);
        return PS5_SHMMAP_EINVAL;
    }
    *(volatile int *)(shmfd + SHMFD_KMAP) += 1;                       /* the shrink in shm_dotruncate now answers EBUSY (0x818563) */
    obj_unlock(obj);
    base = raw.kva_alloc(n16 * PG_SZ + PG_SZ);                        /* dis 0x560901-0x560904: one guard page and the pages */
    if (base == 0) {                                                  /* never sleeps (M_NOWAIT): short of memory like the pages */
        pages_unwire(obj, shmfd, 0, 0, 1);
        slot_release(slot);
        if (grab != 0)
            return PS5_SHMMAP_EAGAIN;
        ring("kva_alloc failed");
        return PS5_SHMMAP_ENOMEM;
    }
    raw.qremove(base, 1);                                             /* dis 0x56091a-0x560925: the guard page is left unmapped */
    kva = base + PG_SZ;
    for (done = 0; done < n16; done += k) {
        k = n16 - done > QENTER_BATCH ? QENTER_BATCH : (ps5_u32)(n16 - done);
        obj_lock(obj);
        for (i = 0; i < k; i++) {
            e = page_wired(obj, first + done + i, grab, &ma[i]);
            if (e != 0)
                break;
        }
        obj_unlock(obj);
        if (e != 0) {                                                 /* i pages of this batch are wired, none of it is mapped */
            if (done != 0)
                raw.qremove(kva, (int)done);
            pages_unwire(obj, shmfd, first, done + i, 1);
            raw.kva_free(base, n16 * PG_SZ + PG_SZ);
            slot_release(slot);
            return e;
        }
        raw.qenter(kva + done * PG_SZ, ma, (int)k);                   /* dis 0x5609a7-0x5609b3: qenter(va, ma, pages) after the object lock is released */
    }
#ifdef LKL_SMP
    __atomic_store_n(&tab[slot].shmfd, (ps5_u64)shmfd, __ATOMIC_RELAXED);
    __atomic_store_n(&tab[slot].kva, kva, __ATOMIC_RELAXED);
    __atomic_store_n(&tab[slot].size, (ps5_u64)size, __ATOMIC_RELAXED);
    __atomic_store_n(&tab[slot].first, (ps5_u32)first, __ATOMIC_RELAXED);
    __atomic_fetch_add(&stats.maps, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&stats.live, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&tab[slot].state, (__atomic_load_n(&tab[slot].state, __ATOMIC_RELAXED) & ~ST_MASK) | ST_USED, __ATOMIC_RELEASE);
#else
    tab[slot].shmfd = (ps5_u64)shmfd;
    tab[slot].kva = kva;
    tab[slot].size = (ps5_u64)size;
    tab[slot].first = (ps5_u32)first;
    __atomic_store_n(&tab[slot].state, ST_USED, __ATOMIC_RELEASE);
    PS5_STAT_INC(stats.maps);
    PS5_STAT_INC(stats.live);
#endif
    *memp = (void *)kva;
    return 0;
}

int ps5_ki_shm_map(void *fp, unsigned long size, long long offset, void **memp)
{
    return map_range(fp, size, offset, memp, 0);
}

/* shm_map that never sleeps for memory: PS5_SHMMAP_EAGAIN (nothing mapped or wired) when a page cannot be had at once. */
int ps5_ki_shm_map_nowait(void *fp, unsigned long size, long long offset, void **memp)
{
    return map_range(fp, size, offset, memp, GRAB_NOWAIT);
}

/* pmap_kextract(va) -> pa: a pass-through.  Sony's 0x8e3450 has FreeBSD's contract (docs/ps5_ad/shmmap.md "pmap_kextract"): a DMAP address gives va - DMAP_BASE, a mapped kernel address the
 * frame of its page-table entry plus the page offset (a 16 KiB leaf: the frame of the group's first 4 KiB entry | (va & 0x3fff)), a 2 MiB leaf its frame plus (va & 0x1fffff); there is NO validity
 * check, so the core may call it only for addresses it mapped itself (an unmapped address answers the page offset, or the contents of low physical memory when no page table covers it);
 * no lock is needed or taken. */
ps5_u64 ps5_ki_pmap_kextract(ps5_u64 va)
{
    return raw.pmap_kextract(va);
}

int ps5_ki_shm_unmap(void *fp, void *mem, unsigned long size)
{
    char *shmfd = shmfd_of(fp), *obj;
    ps5_u64 n16, first, kva;
    int slot;

    if (shmfd == 0 || mem == 0 || size == 0)
        return PS5_SHMMAP_EINVAL;
    slot = slot_take((ps5_u64)shmfd, (ps5_u64)mem, (ps5_u64)size);
    if (slot < 0)
        return PS5_SHMMAP_EINVAL;
    obj = *(char *volatile *)(shmfd + SHMFD_OBJECT);
    kva = tab[slot].kva;
    first = tab[slot].first;
    n16 = ((ps5_u64)size + PG_SZ - 1) >> PG_SHIFT;
    raw.qremove(kva, (int)n16);                                       /* dis 0x560ac7: pmap_qremove first, then the pages (vm_thread_dispose) */
    pages_unwire(obj, shmfd, first, n16, 1);
    raw.kva_free(kva - PG_SZ, n16 * PG_SZ + PG_SZ);                   /* dis 0x560b8b-0x560ba8: kva_free(ks - guard, pages + guard) */
    PS5_STAT_INC(stats.unmaps);
    PS5_STAT_DEC(stats.live);
    slot_release(slot);
    return 0;
}

#define SET_RAW(f) raw.f = r->f
#define SET_RAW_TO(f) r->f = raw.f

void ps5_ad_shmmap_bind_raw(const struct ps5_shmmap_raw *r)
{
    SET_RAW(rw_wlock);
    SET_RAW(rw_wunlock);
    SET_RAW(mtx_lock);
    SET_RAW(mtx_unlock);
    SET_RAW(page_lookup);
    SET_RAW(page_grab);
    SET_RAW(page_wire);
    SET_RAW(page_unwire);
    SET_RAW(page_free);
    SET_RAW(page_xunbusy);
    SET_RAW(page_zero_invalid);
    SET_RAW(pager_getpages);
    SET_RAW(kva_alloc);
    SET_RAW(kva_free);
    SET_RAW(qenter);
    SET_RAW(qremove);
    SET_RAW(pmap_kextract);
    SET_RAW(pager_ops);
    SET_RAW(page_locks);
    SET_RAW(cfi_haspage_lo);
    SET_RAW(cfi_unswapped_lo);
    SET_RAW(cfi_haspage_n);
    SET_RAW(cfi_unswapped_n);
}

void ps5_ad_shmmap_raw_get(struct ps5_shmmap_raw *r)
{
    SET_RAW_TO(rw_wlock);
    SET_RAW_TO(rw_wunlock);
    SET_RAW_TO(mtx_lock);
    SET_RAW_TO(mtx_unlock);
    SET_RAW_TO(page_lookup);
    SET_RAW_TO(page_grab);
    SET_RAW_TO(page_wire);
    SET_RAW_TO(page_unwire);
    SET_RAW_TO(page_free);
    SET_RAW_TO(page_xunbusy);
    SET_RAW_TO(page_zero_invalid);
    SET_RAW_TO(pager_getpages);
    SET_RAW_TO(kva_alloc);
    SET_RAW_TO(kva_free);
    SET_RAW_TO(qenter);
    SET_RAW_TO(qremove);
    SET_RAW_TO(pmap_kextract);
    SET_RAW_TO(pager_ops);
    SET_RAW_TO(page_locks);
    SET_RAW_TO(cfi_haspage_lo);
    SET_RAW_TO(cfi_unswapped_lo);
    SET_RAW_TO(cfi_haspage_n);
    SET_RAW_TO(cfi_unswapped_n);
}

void ps5_ad_shmmap_bind(const struct ps5_bases *b)
{
    struct ps5_shmmap_raw r;

    r.rw_wlock = (void (*)(void *, const char *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_RW_WLOCK, b));
    r.rw_wunlock = (void (*)(void *, const char *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_RW_WUNLOCK, b));
    r.mtx_lock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, b));
    r.mtx_unlock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, b));
    r.page_lookup = (void *(*)(void *, ps5_u64))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_LOOKUP, b));
    r.page_grab = (void *(*)(void *, ps5_u64, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_GRAB, b));
    r.page_wire = (void (*)(void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_WIRE, b));
    r.page_unwire = (int (*)(void *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_UNWIRE, b));
    r.page_free = (void (*)(void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_FREE, b));
    r.page_xunbusy = (void (*)(void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_XUNBUSY, b));
    r.page_zero_invalid = (void (*)(void *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_ZERO_INV, b));
    r.pager_getpages = (int (*)(void *, void **, int, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGER_GETPAGES, b));
    r.kva_alloc = (ps5_u64 (*)(ps5_u64))(ps5_fw_text(PS5_FW_KIMPORTS_KVA_ALLOC, b));
    r.kva_free = (void (*)(ps5_u64, ps5_u64))(ps5_fw_text(PS5_FW_KIMPORTS_KVA_FREE, b));
    r.qenter = (void (*)(ps5_u64, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QENTER, b));
    r.qremove = (void (*)(ps5_u64, int))(ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QREMOVE, b));
    r.pmap_kextract = (ps5_u64 (*)(ps5_u64))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PMAP_KEXTRACT, b));
    r.pager_ops = ps5_fw_text(PS5_FW_PS5_DATA_SHMMAP_DATA_PAGER_OPS, b);
    r.page_locks = ps5_fw_text(PS5_FW_SYMBOL_PA_LOCK, b);
    r.cfi_haspage_lo = ps5_fw_text(PS5_FW_PS5_CFI_TABLE_SHMMAP_CFI_HASPAGE, b);
    r.cfi_unswapped_lo = ps5_fw_text(PS5_FW_PS5_CFI_TABLE_SHMMAP_CFI_UNSWAPPED, b);
    r.cfi_haspage_n = ps5_fw(PS5_FW_PS5_CONST_SHMMAP_CFI_HASPAGE_N);
    r.cfi_unswapped_n = ps5_fw(PS5_FW_PS5_CONST_SHMMAP_CFI_UNSWAPPED_N);
    ps5_ad_shmmap_bind_raw(&r);
}

void ps5_ad_shmmap_install(struct lkl_kimports *imp)
{
    U64(imp->shm_map) = (ps5_u64)ps5_ki_shm_map;
    U64(imp->shm_unmap) = (ps5_u64)ps5_ki_shm_unmap;
    U64(imp->pmap_kextract) = (ps5_u64)ps5_ki_pmap_kextract;
}

void ps5_ad_shmmap_stats(struct ps5_shmmap_stats *out)
{
    PS5_STATS_READ(out, stats);
}
