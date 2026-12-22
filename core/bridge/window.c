/*
 * window.c - the shared-memory window of the socket bridge.  See window.h.
 *
 * The table is read by mm_proj (any thread, under the vmproj lock) and written by the lkl-bridge kthread (import) and by Linux threads (release/revoke
 * through the bridge op table): one hlock (a few instructions, never unwinds, nothing sleeps under it) guards it.  shm_map / shm_unmap / fget / fdrop run
 * OUTSIDE the hlock.  Nothing here prints.
 */
#include <stddef.h>
#include "window.h"
#include "lkl_host_backend.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "fd_acct.h"
#ifdef LKL_TARGET_PS5
#include "pgown.h"
#endif
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#include "ps5_ad_shmmap.h"
#endif

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#if LKL_CORE_TEST
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
#endif

#define W_PAGE 4096ull
#define W_MAX_OBJECT (1ull << 30)       /* per imported object */
#define W_BUDGET (1ull << 30)           /* wired bytes over all slots (default; lkl_win_budget_raise() may lift it for the run) */
#define W_BUDGET_MAX (8ull << 30)       /* the most lkl_win_budget_raise() accepts */
#define W_MAX_MEMFD (1ull << 40)        /* per memfd object (virtual: only touched chunks are wired) */
#define W_ENOSPC 28
#define W_EINVAL 22
#define W_EFBIG 27
#define W_ENOSYS 78
#define W_ENOMEM 12
#define W_EIO 5
#define W_ENOENT 2
#define W_EEXIST 17
#define W_EAGAIN 35
#define P_ENODEV 19
#define P_EACCES 13

enum { WS_FREE = 0, WS_LIVE = 1, WS_REVOKED = 2 };

#if LKL_TARGET_DMEM_POOL
#define LKL_WIN_SLOT_POOL(sl) ((sl)->pool != 0)
#else
#define LKL_WIN_SLOT_POOL(sl) 0
#endif
#define W_NONE LKL_WIN_MAX              /* "no slot" in the chain candidate variables */

struct win_slot {
    lkl_u32 state, gen;
    void *fp;                           /* fget() reference, dropped at release (an object chunk borrows its object's reference: fp == NULL, obj != 0) */
    lkl_u64 kva, len;
    lkl_u64 wbase, wlen;                /* the Linux-visible address range [wbase, wbase + wlen) lkl_win_page() resolves to kva + (addr - wbase); default wbase = kva, wlen = len */
    lkl_u32 flags;
    lkl_u32 obj;                        /* object index + 1 of a memfd chunk, else 0 */
    lkl_u64 off;                        /* a chunk: its offset in the object */
    lkl_u32 dead;                       /* released by Linux but not unmapped yet: still in ord[], REVOKED, counted live, invisible to by_id() */
    lkl_u32 claim;                      /* a thread is unmapping it (alone or inside a chain) */
    lkl_u16 cnext;                      /* while claimed in a chain: next slot index + 1 (0 = last) */
    lkl_u64 born_ns;                    /* OPS->time() when the slot went LIVE: lkl_win_line's oldest_slot_ms (a slot that never goes away is the stuck one) */
#if LKL_TARGET_DMEM_POOL
    lkl_u64 pool, poff;                 /* a physical-run slot (lkl_win_import_pool_at): the pool handle (0 = a shm slot) and the pool offset of wbase */
#endif
};

struct win_obj {
    lkl_u32 state, gen;                 /* WS_FREE / WS_LIVE / WS_REVOKED (= released, waiting for its last chunk) */
    void *fp;
    lkl_u64 size;                       /* grown size of the FreeBSD object */
    lkl_u32 nchunks;                    /* slots mapped from it */
};

static struct {
    struct win_slot slots[LKL_WIN_MAX];
    struct win_obj objs[LKL_WIN_OBJ_MAX];
    lkl_u64 budget;                     /* wired-byte cap over all slots */
    lkl_u16 ord[LKL_WIN_MAX];           /* live-or-revoked slot indices sorted by kva: mm_proj's lookup is a binary search */
    lkl_u32 nord;
    void *lock;
    struct lkl_win_stats st;
} W;

static lkl_u32 w_up;
static lkl_u64 refuse_n[13];            /* refusals by enum win_refuse_reason, counted whether or not LKL_MM_DIAG is on (the diag tables are compiled out in production) */
#define OPS (&lkl_core_host_ops)

#define ST_ADD(f, n) __atomic_add_fetch(&W.st.f, (n), __ATOMIC_RELAXED)
#define ST_SUB(f, n) __atomic_sub_fetch(&W.st.f, (n), __ATOMIC_RELAXED)

enum win_refuse_reason {
    WIN_R_NOT_SHM, WIN_R_EMPTY, WIN_R_SIZE, WIN_R_RANGE, WIN_R_SLOT,
    WIN_R_SHM_MAP, WIN_R_OVERLAP, WIN_R_POOL_RANGE, WIN_R_POOL_REF,
    WIN_R_POOL_SLOT, WIN_R_OBJ_SLOT, WIN_R_OBJ_CREATE, WIN_R_OBJ_MAP
};

#if LKL_MM_DIAG
static struct lkl_win_refuse_diag refuse_diag;

static void win_refuse(unsigned reason, int err, int fd, unsigned long caller)
{
    lkl_u64 n = __atomic_add_fetch(&refuse_diag.reasons[reason], 1, __ATOMIC_RELAXED);
    unsigned i;

    __atomic_add_fetch(&refuse_n[reason], 1, __ATOMIC_RELAXED);
    ST_ADD(refused, 1);
    if (n <= 2) {
        struct lkl_win_refuse_sample *s = &refuse_diag.first[reason][n - 1];

        __atomic_store_n(&s->err, err, __ATOMIC_RELAXED);
        __atomic_store_n(&s->fd, fd, __ATOMIC_RELAXED);
        __atomic_store_n(&s->caller, caller, __ATOMIC_RELEASE);
    }
    for (i = 0; i < LKL_WIN_REFUSE_CALLERS; i++) {
        unsigned long site = __atomic_load_n(&refuse_diag.callers[i].caller, __ATOMIC_RELAXED);

        if (site == caller || (site == 0 &&
            (__atomic_compare_exchange_n(&refuse_diag.callers[i].caller, &site, caller, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED) || site == caller))) {
            __atomic_add_fetch(&refuse_diag.callers[i].count, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    __atomic_add_fetch(&refuse_diag.caller_overflow, 1, __ATOMIC_RELAXED);
}
#else
static void win_refuse(unsigned reason, int err, int fd, unsigned long caller)
{
    (void)reason;
    (void)err;
    (void)fd;
    (void)caller;
    __atomic_add_fetch(&refuse_n[reason], 1, __ATOMIC_RELAXED);
    ST_ADD(refused, 1);
}
#endif

static void *
cur_td(void)
{
    return lkl_host_curthread();
}

#if LKL_CORE_TEST
/* Test blobs: win_short_ms=N win_short_off_kib=O models a host out of pages: the first chunk map at byte O KiB of an object starts N ms in which no chunk map finds a page. */
static lkl_u64 short_until;

static int
test_short(lkl_u64 off)
{
    unsigned long ms = lkl_core_user_option("win_short_ms", 0);
    lkl_u64 now, until;

    if (ms == 0)
        return 0;
    now = OPS->time();
    until = __atomic_load_n(&short_until, __ATOMIC_RELAXED);
    if (until == 0 && off == (lkl_u64)lkl_core_user_option("win_short_off_kib", 0) << 10) {
        until = now + (lkl_u64)ms * 1000000ull;
        __atomic_store_n(&short_until, until, __ATOMIC_RELAXED);
    }
    return now < until;
}
#endif

void
lkl_win_budget_raise(lkl_u64 bytes)
{
    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return;
    if (bytes > W_BUDGET_MAX)
        bytes = W_BUDGET_MAX;
    lkl_host_hlock_lock(W.lock);
    if (bytes > W.budget)
        W.budget = bytes;
    lkl_host_hlock_unlock(W.lock);
}

int
lkl_win_init(void)
{
    if (__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return 0;
    {
        lkl_u32 i;
        unsigned char *p = (unsigned char *)&W;

        for (i = 0; i < sizeof(W); i++)
            p[i] = 0;
    }
#if LKL_MM_DIAG
    {
        lkl_u32 i;
        unsigned char *p = (unsigned char *)&refuse_diag;

        for (i = 0; i < sizeof(refuse_diag); i++)
            p[i] = 0;
    }
#endif
    W.budget = W_BUDGET;
#if LKL_CORE_TEST
    short_until = 0;
#endif
    W.lock = lkl_host_hlock_alloc();
    if (W.lock == NULL)
        return LKL_ENOMEM;
    __atomic_store_n(&w_up, 1, __ATOMIC_RELEASE);
    return 0;
}

static unsigned long
make_id(lkl_u32 idx, lkl_u32 gen)
{
    return ((unsigned long)gen << 16) | (idx + 1u);
}

static unsigned long
make_obj_id(lkl_u32 idx, lkl_u32 gen)
{
    return LKL_WIN_OBJ_ID | make_id(idx, gen);
}

/* hlock held */
static struct win_slot *
by_id(lkl_u64 id)
{
    lkl_u32 idx = (lkl_u32)(id & 0xffffu), gen = (lkl_u32)((id >> 16) & 0xffffu);

    if ((id & LKL_WIN_OBJ_ID) != 0 || (id >> 32) != 0 || idx == 0 || idx > LKL_WIN_MAX)
        return NULL;
    if (W.slots[idx - 1].state == WS_FREE || W.slots[idx - 1].dead || W.slots[idx - 1].gen != gen)
        return NULL;
    return &W.slots[idx - 1];
}

/* hlock held */
static struct win_obj *
obj_by_id(lkl_u64 id)
{
    lkl_u32 idx = (lkl_u32)(id & 0xffffu), gen = (lkl_u32)((id >> 16) & 0xffffu);

    if ((id & LKL_WIN_OBJ_ID) == 0 || (id >> 33) != 0 || idx == 0 || idx > LKL_WIN_OBJ_MAX)
        return NULL;
    if (W.objs[idx - 1].state == WS_FREE || W.objs[idx - 1].gen != gen)
        return NULL;
    return &W.objs[idx - 1];
}

/* hlock held.  First position in ord[] whose slot has wbase > `addr` (so the candidate for a lookup is the one before it). */
static lkl_u32
ord_upper(lkl_u64 kva)
{
    lkl_u32 lo = 0, hi = W.nord;

    while (lo < hi) {
        lkl_u32 mid = lo + (hi - lo) / 2;

        if (W.slots[W.ord[mid]].wbase > kva)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* hlock held; the slot's wbase/wlen are set. */
static void
ord_insert(lkl_u32 idx)
{
    lkl_u32 pos = ord_upper(W.slots[idx].wbase), i;

    for (i = W.nord; i > pos; i--)
        W.ord[i] = W.ord[i - 1];
    W.ord[pos] = (lkl_u16)idx;
    W.nord++;
}

/* hlock held */
static void
ord_remove(lkl_u32 idx)
{
    lkl_u32 i;

    for (i = 0; i < W.nord; i++)
        if (W.ord[i] == idx) {
            for (; i + 1 < W.nord; i++)
                W.ord[i] = W.ord[i + 1];
            W.nord--;
            return;
        }
}

/* hlock held: a FREE slot index reserved (state REVOKED = never resolvable) or LKL_WIN_MAX; the byte budget is charged here. */
static lkl_u32
slot_reserve(lkl_u64 len)
{
    lkl_u32 i;

    if (__atomic_load_n(&W.st.bytes_live, __ATOMIC_RELAXED) + len > W.budget)
        return LKL_WIN_MAX;
    for (i = 0; i < LKL_WIN_MAX; i++)
        if (W.slots[i].state == WS_FREE) {
            W.slots[i].state = WS_REVOKED;
            W.slots[i].fp = NULL;
            W.slots[i].obj = 0;
            W.slots[i].off = 0;
            W.slots[i].dead = 0;
            W.slots[i].claim = 0;
            W.slots[i].cnext = 0;
#if LKL_TARGET_DMEM_POOL
            W.slots[i].pool = 0;
            W.slots[i].poff = 0;
#endif
            ST_ADD(bytes_live, len);
            return i;
        }
    return LKL_WIN_MAX;
}

/* hlock held */
static void
slot_unreserve(lkl_u32 idx, lkl_u64 len)
{
    W.slots[idx].state = WS_FREE;
    ST_SUB(bytes_live, len);
}

/* hlock held: a FREE object index reserved or LKL_WIN_OBJ_MAX. */
static lkl_u32
obj_reserve(void)
{
    lkl_u32 i;

    for (i = 0; i < LKL_WIN_OBJ_MAX; i++)
        if (W.objs[i].state == WS_FREE) {
            W.objs[i].state = WS_REVOKED;
            W.objs[i].fp = NULL;
            W.objs[i].size = 0;
            W.objs[i].nchunks = 0;
            return i;
        }
    return LKL_WIN_OBJ_MAX;
}

/* hlock held: nonzero iff [wbase, wbase + wlen) overlaps the Linux-visible range of a slot already in ord[] (live or revoked, not yet released). */
static int
win_overlaps(lkl_u64 wbase, lkl_u64 wlen)
{
    lkl_u32 pos = ord_upper(wbase);

    if (pos != 0) {
        struct win_slot *p = &W.slots[W.ord[pos - 1]];

        if (wbase - p->wbase < p->wlen)
            return 1;
    }
    if (pos < W.nord && W.slots[W.ord[pos]].wbase - wbase < wlen)
        return 1;
    return 0;
}

/* hlock held: another live slot that covers the SAME MEMORY as the slot being made (self) - the same shm object (fp), an overlapping range of the same memfd object, or an overlapping run of the same pool.  Two Linux-visible windows over one
 * piece of memory are one page handed to two owners.  Returns the other slot's wbase and the overlap in *bytes, or 0 (diagnostic only: pgown.h; the import proceeds either way). */
#ifdef LKL_TARGET_PS5
static lkl_u64
win_alias_find(lkl_u32 self, const void *fp, lkl_u32 obj, lkl_u64 off, lkl_u64 len, lkl_u64 pool, lkl_u64 poff, lkl_u64 *bytes)
{
    lkl_u32 i;

    for (i = 0; i < LKL_WIN_MAX; i++) {
        const struct win_slot *s = &W.slots[i];
        lkl_u64 lo, hi;

        if (i == self || s->state == WS_FREE || s->dead)
            continue;
        if (fp != NULL && s->fp == fp && s->obj == 0 && !LKL_WIN_SLOT_POOL(s)) {
            *bytes = len < s->len ? len : s->len;
            return s->wbase;
        }
        if (obj != 0 && s->obj == obj) {
            lo = off > s->off ? off : s->off;
            hi = off + len < s->off + s->len ? off + len : s->off + s->len;
            if (lo < hi) {
                *bytes = hi - lo;
                return s->wbase;
            }
        }
#if LKL_TARGET_DMEM_POOL
        if (pool != 0 && s->pool == pool) {
            lo = poff > s->poff ? poff : s->poff;
            hi = poff + len < s->poff + s->wlen ? poff + len : s->poff + s->wlen;
            if (lo < hi) {
                *bytes = hi - lo;
                return s->wbase;
            }
        }
#else
        (void)pool;
        (void)poff;
#endif
    }
    return 0;
}

static void
win_alias_report(const char *what, lkl_u64 mine, lkl_u64 other, lkl_u64 bytes)
{
    if (other != 0 && bytes != 0)
        lkl_pgown_alias(what, mine, other, bytes, __func__, __LINE__);
}
#else
static lkl_u64
win_alias_find(lkl_u32 self, const void *fp, lkl_u32 obj, lkl_u64 off, lkl_u64 len, lkl_u64 pool, lkl_u64 poff, lkl_u64 *bytes)
{
    (void)self; (void)fp; (void)obj; (void)off; (void)len; (void)pool; (void)poff; (void)bytes;
    return 0;
}

static void
win_alias_report(const char *what, lkl_u64 mine, lkl_u64 other, lkl_u64 bytes)
{
    (void)what; (void)mine; (void)other; (void)bytes;
}
#endif

static int
import_common(int kfd, int at, lkl_u64 wbase, lkl_u64 wlen, struct lkl_win_info *out, unsigned long caller)
{
    void *td = cur_td(), *fp = NULL;
    lkl_u64 size = 0, len;
    lkl_u32 flags = 0, idx;
    lkl_u64 alias_other = 0, alias_bytes = 0;
    void *mem = NULL;
    int e;
    unsigned reason = WIN_R_NOT_SHM;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return LKL_EINVAL;
    if (KI->shm_map == NULL || KI->shm_unmap == NULL || KI->pmap_kextract == NULL || KI->shm_file_info == NULL || KI->PHYS_TO_VM_PAGE == NULL)
        return W_ENOSYS;
    e = KI->fget(td, kfd, NULL, &fp);
    if (e != 0)
        return e;
    e = KI->shm_file_info(fp, &size, &flags);
    if (e != 0 || size == 0) {
        reason = e != 0 ? WIN_R_NOT_SHM : WIN_R_EMPTY;
        e = e != 0 ? e : W_EINVAL;
        goto refuse;
    }
    if (size > W_MAX_OBJECT) {
        reason = WIN_R_SIZE;
        e = W_EFBIG;
        goto refuse;
    }
    len = (size + W_PAGE - 1) & ~(W_PAGE - 1);
    if (at && (((wbase | wlen) & (W_PAGE - 1)) != 0 || wlen == 0 || wlen > len || wbase + wlen < wbase)) {
        reason = WIN_R_RANGE;
        e = W_EINVAL;
        goto refuse;
    }
    lkl_host_hlock_lock(W.lock);
    idx = slot_reserve(len);                            /* reserved while the (sleepable) mapping is made; never resolvable */
    lkl_host_hlock_unlock(W.lock);
    if (idx == LKL_WIN_MAX) {
        reason = WIN_R_SLOT;
        e = W_ENOSPC;
        goto refuse;
    }
    e = KI->shm_map(fp, (lki_ulong)len, 0, &mem);
    if (e != 0)
        reason = WIN_R_SHM_MAP;
    if (e != 0) {
        lkl_host_hlock_lock(W.lock);
        slot_unreserve(idx, len);
        lkl_host_hlock_unlock(W.lock);
        goto refuse;
    }
    if (!at) {
        wbase = (lkl_u64)(unsigned long)mem;
        wlen = len;
    }
    lkl_host_hlock_lock(W.lock);
    if (win_overlaps(wbase, wlen)) {
        lkl_host_hlock_unlock(W.lock);
        if (KI->shm_unmap(fp, mem, (lki_ulong)len) != 0) {
            /* The mapping survived: the slot keeps it (dead, not in ord[], never resolvable) together with the file reference. */
            struct win_slot *s = &W.slots[idx];

            lkl_host_hlock_lock(W.lock);
            s->gen = (s->gen + 1u) & 0xffffu;
            if (s->gen == 0)
                s->gen = 1;
            s->fp = fp;
            s->kva = (lkl_u64)(unsigned long)mem;
            s->len = len;
            s->dead = 1;
            lkl_host_hlock_unlock(W.lock);
            ST_ADD(unmap_stuck, 1);
            ST_ADD(slots_live, 1);
            win_refuse(WIN_R_OVERLAP, W_EEXIST, kfd, caller);
            return W_EEXIST;
        }
        lkl_host_hlock_lock(W.lock);
        slot_unreserve(idx, len);
        lkl_host_hlock_unlock(W.lock);
        reason = WIN_R_OVERLAP;
        e = W_EEXIST;
        goto refuse;
    }
    alias_other = win_alias_find(idx, fp, 0, 0, len, 0, 0, &alias_bytes);
    {
        struct win_slot *s = &W.slots[idx];

        s->gen = (s->gen + 1u) & 0xffffu;
        if (s->gen == 0)
            s->gen = 1;
        s->fp = fp;
        s->kva = (lkl_u64)(unsigned long)mem;
        s->len = len;
        s->wbase = wbase;
        s->wlen = wlen;
        s->flags = (flags & 1u) ? 0u : LKL_WIN_F_RO;        /* shm_file_info bit 0: writable */
        s->born_ns = OPS->time();
        s->state = WS_LIVE;
        ord_insert(idx);
        out->id = make_id(idx, s->gen);
        out->kva = s->kva;
        out->len = len;
        out->flags = s->flags;
        out->pad = 0;
        out->wbase = wbase;
    }
    lkl_host_hlock_unlock(W.lock);
    win_alias_report("win-shm-object", wbase, alias_other, alias_bytes);
    ST_ADD(imported, 1);
    ST_ADD(slots_live, 1);
    return 0;
refuse:
    KI->fdrop(fp, td);
    win_refuse(reason, e, kfd, caller);
    return e;
}

int
lkl_win_import_fd(int kfd, struct lkl_win_info *out)
{
    return import_common(kfd, 0, 0, 0, out, (unsigned long)__builtin_return_address(0));
}

int
lkl_win_import_fd_at(int kfd, lkl_u64 wbase, lkl_u64 wlen, struct lkl_win_info *out)
{
    return import_common(kfd, 1, wbase, wlen, out, (unsigned long)__builtin_return_address(0));
}

#if LKL_TARGET_DMEM_POOL
#define W_GROUP 16384ull                /* the projector's owner granule: slices start 16 KiB aligned both in the pool and in the Linux-visible range */

int
lkl_win_import_pool_at(lkl_u64 pool, lkl_u64 poff, lkl_u64 wbase, lkl_u64 wlen, struct lkl_win_info *out)
{
    lkl_u32 idx;
    lkl_u64 alias_other = 0, alias_bytes = 0;
    int e;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return LKL_EINVAL;
    if (pool == 0 || wlen == 0 || ((wbase | wlen) & (W_PAGE - 1)) != 0 || ((wbase | poff) & (W_GROUP - 1)) != 0 || wbase + wlen < wbase || poff + wlen < poff || wlen > W_MAX_OBJECT) {
        win_refuse(WIN_R_POOL_RANGE, W_EINVAL, -1, (unsigned long)__builtin_return_address(0));
        return W_EINVAL;
    }
    if (lkl_target_dmem_pool_ref(pool, poff, wlen) != 0) {   /* the target's table has its own lock: never taken under W.lock */
        win_refuse(WIN_R_POOL_REF, W_EINVAL, -1, (unsigned long)__builtin_return_address(0));
        return W_EINVAL;
    }
    lkl_host_hlock_lock(W.lock);
    idx = slot_reserve(0);                              /* nothing is wired: the byte budget does not apply */
    if (idx == LKL_WIN_MAX) {
        e = W_ENOSPC;
    } else if (win_overlaps(wbase, wlen)) {
        slot_unreserve(idx, 0);
        idx = LKL_WIN_MAX;
        e = W_EEXIST;
    } else {
        struct win_slot *s = &W.slots[idx];

        alias_other = win_alias_find(idx, NULL, 0, 0, wlen, pool, poff, &alias_bytes);

        s->gen = (s->gen + 1u) & 0xffffu;
        if (s->gen == 0)
            s->gen = 1;
        s->fp = NULL;
        s->kva = 0;
        s->len = wlen;
        s->wbase = wbase;
        s->wlen = wlen;
        s->flags = 0;
        s->pool = pool;
        s->poff = poff;
        s->born_ns = OPS->time();
        s->state = WS_LIVE;
        ord_insert(idx);
        out->id = make_id(idx, s->gen);
        out->kva = 0;
        out->len = wlen;
        out->flags = 0;
        out->pad = 0;
        out->wbase = wbase;
        e = 0;
    }
    lkl_host_hlock_unlock(W.lock);
    win_alias_report("win-pool-run", wbase, alias_other, alias_bytes);
    if (e != 0) {
        lkl_target_dmem_pool_unref(pool);
        win_refuse(WIN_R_POOL_SLOT, e, -1, (unsigned long)__builtin_return_address(0));
        return e;
    }
    ST_ADD(imported, 1);
    ST_ADD(slots_live, 1);
    return 0;
}

#if LKL_TARGET_DMEM_POOL
lkl_u32
lkl_win_pool_busy(lkl_u64 pool, lkl_u64 off, lkl_u64 len)
{
    lkl_u32 i, n = 0;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE) || pool == 0 || len == 0 || off + len < off)
        return 0;
    lkl_host_hlock_lock(W.lock);
    for (i = 0; i < LKL_WIN_MAX; i++) {
        const struct win_slot *s = &W.slots[i];

        if (s->state != WS_FREE && s->pool == pool && s->poff < off + len && off < s->poff + s->wlen)
            n++;
    }
    lkl_host_hlock_unlock(W.lock);
    return n;
}
#endif
#endif

int
lkl_win_export(lkl_u64 id, int *kfd)
{
    struct win_slot *s;
    struct win_obj *o;
    void *fp = NULL;
    int e;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE) || KI->finstall == NULL)
        return W_ENOSYS;
    lkl_host_hlock_lock(W.lock);
    if ((id & LKL_WIN_OBJ_ID) != 0) {
        o = obj_by_id(id);
        if (o != NULL && o->state == WS_LIVE)
            fp = o->fp;
    } else {
        s = by_id(id);
        if (s != NULL && s->state == WS_LIVE)
            fp = s->fp;
    }
    lkl_host_hlock_unlock(W.lock);
    if (fp == NULL)
        return W_ENOENT;
    e = KI->finstall(cur_td(), fp, kfd, 0, NULL);
    if (e == 0)
        lkl_fd_acct_open(LKL_FA_WIN);                   /* the caller (bridge send path) closes it and counts the close */
    return e;
}

int
lkl_win_revoke(lkl_u64 id)
{
    struct win_slot *s;
    int e = W_ENOENT;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return W_ENOENT;
    lkl_host_hlock_lock(W.lock);
    s = by_id(id);
    if (s != NULL) {
        if (s->state == WS_LIVE)
            s->state = WS_REVOKED;
        e = 0;
    }
    lkl_host_hlock_unlock(W.lock);
    return e;
}

/* The object's file reference goes with its last chunk once the object itself was released.  `fp` is what to drop (NULL: nothing). */
static void
obj_put_locked(struct win_obj *o, void **fp)
{
    if (o->state == WS_REVOKED && o->nchunks == 0) {
        *fp = o->fp;
        o->fp = NULL;
        o->state = WS_FREE;
        ST_SUB(objs_live, 1);
        ST_ADD(objs_released, 1);
    }
}

/* hlock held: `a` is immediately before `b` in ord[]: two chunks of one object whose KVA and object ranges are both adjacent.  FreeBSD merges such mappings
 * into one kernel_map entry, which shm_unmap() only releases whole. */
static int
chain_joins(const struct win_slot *a, const struct win_slot *b)
{
    return a->obj != 0 && a->obj == b->obj && a->kva + a->len == b->kva && a->off + a->len == b->off;
}

/* hlock held: a dead chunk slot nobody is unmapping. */
static int
slot_pending(lkl_u32 idx, lkl_u32 obj)
{
    const struct win_slot *s = &W.slots[idx];

    return s->state == WS_REVOKED && s->dead && !s->claim && s->obj != 0 && (obj == 0 || s->obj == obj);
}

/* hlock held: the dead slot `idx` (a chunk, unclaimed) is really unmapped: forget it. */
static void
slot_free(lkl_u32 idx, void **dropfp)
{
    struct win_slot *s = &W.slots[idx];
    lkl_u32 oi = s->obj;

    ord_remove(idx);
    s->obj = 0;
    s->dead = 0;
    s->claim = 0;
    s->cnext = 0;
    s->fp = NULL;
    slot_unreserve(idx, s->len);
    if (oi != 0) {
        ST_SUB(obj_bytes, s->len);
        W.objs[oi - 1].nchunks--;
        obj_put_locked(&W.objs[oi - 1], dropfp);
    }
    ST_ADD(released, 1);
    ST_SUB(slots_live, 1);
}

/* hlock held: if EVERY slot of the maximal chain around the dead slot `idx` is dead and unclaimed, claim them all (linked through cnext, in ord order),
 * return 1 with the first slot and the count; else 0 (the last release of the chain flushes it). */
static int
chain_claim(lkl_u32 idx, lkl_u32 *head, lkl_u32 *n)
{
    lkl_u32 pos = ord_upper(W.slots[idx].wbase), lo, hi, i;

    if (pos == 0 || W.ord[pos - 1] != idx)
        return 0;
    lo = hi = pos - 1;
    while (lo > 0 && chain_joins(&W.slots[W.ord[lo - 1]], &W.slots[W.ord[lo]]))
        lo--;
    while (hi + 1 < W.nord && chain_joins(&W.slots[W.ord[hi]], &W.slots[W.ord[hi + 1]]))
        hi++;
    for (i = lo; i <= hi; i++)
        if (!slot_pending(W.ord[i], W.slots[idx].obj))
            return 0;
    for (i = lo; i <= hi; i++) {
        W.slots[W.ord[i]].claim = 1;
        W.slots[W.ord[i]].cnext = i < hi ? (lkl_u16)(W.ord[i + 1] + 1u) : 0;
    }
    *head = W.ord[lo];
    *n = hi - lo + 1;
    return 1;
}

/* A claimed run of `k` slots from `cur` is unmapped: free them.  Returns the slot after the run (W_NONE: none). */
static lkl_u32
run_free(lkl_u32 cur, lkl_u32 k, void *td)
{
    void *dropfp = NULL;

    lkl_host_hlock_lock(W.lock);
    while (k-- != 0) {
        lkl_u32 nx = W.slots[cur].cnext != 0 ? (lkl_u32)W.slots[cur].cnext - 1u : W_NONE;

        slot_free(cur, &dropfp);
        cur = nx;
    }
    lkl_host_hlock_unlock(W.lock);
    if (dropfp != NULL)
        KI->fdrop(dropfp, td);
    return cur;
}

/* hlock held: the dead unclaimed neighbours of the address range [s, e) in ord[] (W_NONE: none). */
static void
edges_locked(lkl_u32 obj, lkl_u64 s, lkl_u64 e, lkl_u32 *lc, lkl_u32 *rc)
{
    lkl_u32 pos = ord_upper(s - 1u);

    *lc = pos != 0 && slot_pending(W.ord[pos - 1], obj) ? W.ord[pos - 1] : W_NONE;
    pos = ord_upper(e - 1u);
    *rc = pos < W.nord && slot_pending(W.ord[pos], obj) ? W.ord[pos] : W_NONE;
}

/* Unmap the claimed chain of `n` slots from `head` (their kva/offsets are contiguous): the whole chain first, then the longest prefix FreeBSD accepts
 * (a partial merge), and so on; a slot that fails alone stays dead and is counted.  Returns how many slots were freed; *lc / *rc: pending slots just
 * outside the chain that a later release may now be able to flush. */
static lkl_u32
chain_unmap(lkl_u32 head, lkl_u32 n, void *ofp, void *td, lkl_u32 *lc, lkl_u32 *rc)
{
    lkl_u32 cur = head, rem = n, freed = 0, obj = W.slots[head].obj, x;
    lkl_u64 start = W.slots[head].kva, end = start;

    for (x = head; x != W_NONE; x = W.slots[x].cnext != 0 ? (lkl_u32)W.slots[x].cnext - 1u : W_NONE)
        end = W.slots[x].kva + W.slots[x].len;
    while (rem != 0) {
        lkl_u32 k, j;

        for (k = rem; k != 0; k--) {
            lkl_u64 tl = 0;

            x = cur;
            for (j = 0; j < k; j++) {
                tl += W.slots[x].len;
                x = W.slots[x].cnext != 0 ? (lkl_u32)W.slots[x].cnext - 1u : W_NONE;
            }
            if (KI->shm_unmap(ofp, (void *)(unsigned long)W.slots[cur].kva, (lki_ulong)tl) == 0)
                break;
        }
        if (k == 0) {                                   /* even one chunk alone is refused: leave it dead and pending */
            lkl_u32 nx = W.slots[cur].cnext != 0 ? (lkl_u32)W.slots[cur].cnext - 1u : W_NONE;

            ST_ADD(unmap_stuck, 1);
            lkl_host_hlock_lock(W.lock);
            W.slots[cur].claim = 0;
            W.slots[cur].cnext = 0;
            lkl_host_hlock_unlock(W.lock);
            cur = nx;
            rem--;
        } else {
            cur = run_free(cur, k, td);
            rem -= k;
            freed += k;
        }
    }
    lkl_host_hlock_lock(W.lock);
    edges_locked(obj, start, end, lc, rc);
    lkl_host_hlock_unlock(W.lock);
    return freed;
}

/* Try to flush the dead slot `idx`'s chain (it may have been freed meanwhile).  Returns the slots freed. */
static lkl_u32
flush_slot(lkl_u32 idx, void *td, lkl_u32 *lc, lkl_u32 *rc)
{
    lkl_u32 head, n, obj;
    void *ofp;

    *lc = *rc = W_NONE;
    lkl_host_hlock_lock(W.lock);
    obj = W.slots[idx].obj;
    if (!slot_pending(idx, 0) || !chain_claim(idx, &head, &n)) {
        lkl_host_hlock_unlock(W.lock);
        return 0;
    }
    ofp = W.objs[obj - 1].fp;
    lkl_host_hlock_unlock(W.lock);
    return chain_unmap(head, n, ofp, td, lc, rc);
}

/* Chase the pending slots next to a freed range outward, left and right, while each flush frees something. */
static void
flush_edges(lkl_u32 lc, lkl_u32 rc, void *td)
{
    lkl_u32 nl, nr;

    while (lc != W_NONE) {
        if (flush_slot(lc, td, &nl, &nr) == 0)
            break;
        lc = nl;
    }
    while (rc != W_NONE) {
        if (flush_slot(rc, td, &nl, &nr) == 0)
            break;
        rc = nr;
    }
}

int
lkl_win_release(lkl_u64 id)
{
    struct win_slot *s;
    void *fp = NULL, *ofp = NULL;
    lkl_u64 kva = 0, len = 0;
    lkl_u32 oi = 0, idx;
    void *td = cur_td();

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return W_ENOENT;
    lkl_host_hlock_lock(W.lock);
    s = by_id(id);
#if LKL_TARGET_DMEM_POOL
    if (s != NULL && s->state != WS_FREE && s->pool != 0) {        /* a physical-run slot: nothing was mapped, nothing to unmap */
        const lkl_u64 pool = s->pool;

        idx = (lkl_u32)(s - W.slots);
        ord_remove(idx);
        s->pool = 0;
        s->poff = 0;
        s->state = WS_FREE;
        lkl_host_hlock_unlock(W.lock);
        lkl_target_dmem_pool_unref(pool);
        ST_ADD(released, 1);
        ST_SUB(slots_live, 1);
        return 0;
    }
#endif
    if (s != NULL && s->state != WS_FREE && (s->fp != NULL || s->obj != 0)) {
        idx = (lkl_u32)(s - W.slots);
        oi = s->obj;
        fp = s->fp;
        ofp = oi != 0 ? W.objs[oi - 1].fp : NULL;
        kva = s->kva;
        len = s->len;
        s->state = WS_REVOKED;                          /* unresolvable from here; stays in ord[] until really unmapped */
        s->dead = 1;
        s->claim = 1;
    } else {
        s = NULL;
        idx = W_NONE;
    }
    lkl_host_hlock_unlock(W.lock);
    if (s == NULL)
        return W_ENOENT;
    if (KI->shm_unmap(fp != NULL ? fp : ofp, (void *)(unsigned long)kva, (lki_ulong)len) == 0) {
        lkl_u32 lc = W_NONE, rc = W_NONE;
        void *dropfp = NULL;

        lkl_host_hlock_lock(W.lock);
        slot_free(idx, &dropfp);
        if (oi != 0)
            edges_locked(oi, kva, kva + len, &lc, &rc);
        lkl_host_hlock_unlock(W.lock);
        if (fp != NULL)
            KI->fdrop(fp, td);
        if (dropfp != NULL)
            KI->fdrop(dropfp, td);
        flush_edges(lc, rc, td);
        return 0;
    }
    /* shm_unmap refuses a range that is not a whole kernel_map entry: neighbouring chunks of one object were merged into one. */
    if (oi == 0) {                                      /* an import maps the whole object once: this is not supposed to happen */
        ST_ADD(unmap_stuck, 1);
        lkl_host_hlock_lock(W.lock);
        s->claim = 0;
        lkl_host_hlock_unlock(W.lock);
        return 0;
    }
    {
        lkl_u32 head, n, lc = W_NONE, rc = W_NONE;
        int ok;

        lkl_host_hlock_lock(W.lock);
        s->claim = 0;
        ok = chain_claim(idx, &head, &n);
        lkl_host_hlock_unlock(W.lock);
        if (ok && chain_unmap(head, n, ofp, td, &lc, &rc) != 0)
            flush_edges(lc, rc, td);
    }
    return 0;
}

int
lkl_win_obj_create(lkl_u64 *id)
{
    void *td = cur_td(), *fp = NULL;
    lkl_u32 idx;
    int fd = -1, e;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return LKL_EINVAL;
    if (KI->shm_create == NULL || KI->kern_ftruncate == NULL || KI->shm_map == NULL || KI->shm_unmap == NULL || KI->pmap_kextract == NULL ||
        KI->PHYS_TO_VM_PAGE == NULL || KI->finstall == NULL)
        return W_ENOSYS;
    lkl_host_hlock_lock(W.lock);
    idx = obj_reserve();
    lkl_host_hlock_unlock(W.lock);
    if (idx == LKL_WIN_OBJ_MAX) {
        win_refuse(WIN_R_OBJ_SLOT, W_ENOSPC, -1, (unsigned long)__builtin_return_address(0));
        return W_ENOSPC;
    }
    e = KI->shm_create(td, &fd);
    if (e == 0) {
        lkl_fd_acct_open(LKL_FA_WIN);
        e = KI->fget(td, fd, NULL, &fp);
        (void)KI->kern_close(td, fd);
        lkl_fd_acct_close(LKL_FA_WIN);
        if (e != 0)
            fp = NULL;
    }
    lkl_host_hlock_lock(W.lock);
    if (e != 0) {
        W.objs[idx].state = WS_FREE;
    } else {
        struct win_obj *o = &W.objs[idx];

        o->gen = (o->gen + 1u) & 0xffffu;
        if (o->gen == 0)
            o->gen = 1;
        o->fp = fp;
        o->state = WS_LIVE;
        *id = make_obj_id(idx, o->gen);
    }
    lkl_host_hlock_unlock(W.lock);
    if (e != 0) {
        win_refuse(WIN_R_OBJ_CREATE, e, fd, (unsigned long)__builtin_return_address(0));
        return e == W_ENOMEM ? W_ENOMEM : W_EIO;
    }
    ST_ADD(objs_created, 1);
    ST_ADD(objs_live, 1);
    return 0;
}

int
lkl_win_obj_resize(lkl_u64 id, lkl_u64 size)
{
    struct win_obj *o;
    void *td = cur_td(), *fp = NULL;
    int fd = -1, e;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE) || KI->finstall == NULL || KI->kern_ftruncate == NULL)
        return W_ENOSYS;
    if (size > W_MAX_MEMFD)
        return W_EFBIG;
    lkl_host_hlock_lock(W.lock);
    o = obj_by_id(id);
    if (o == NULL || o->state != WS_LIVE) {
        lkl_host_hlock_unlock(W.lock);
        return W_ENOENT;
    }
    if (size <= o->size) {                              /* never shrinks: Linux hides the tail by its own file size */
        lkl_host_hlock_unlock(W.lock);
        return 0;
    }
    fp = o->fp;
    lkl_host_hlock_unlock(W.lock);
    e = KI->finstall(td, fp, &fd, 0, NULL);
    if (e == 0) {
        lkl_fd_acct_open(LKL_FA_WIN);
        e = KI->kern_ftruncate(td, fd, (lkl_s64)size);
        (void)KI->kern_close(td, fd);
        lkl_fd_acct_close(LKL_FA_WIN);
    }
    if (e != 0)
        return e == W_ENOMEM || e == W_EFBIG || e == W_EINVAL ? e : W_EIO;
    lkl_host_hlock_lock(W.lock);
    o = obj_by_id(id);
    if (o != NULL && size > o->size)
        o->size = size;
    lkl_host_hlock_unlock(W.lock);
    ST_ADD(obj_grows, 1);
    return 0;
}

/*
 * The mapping of one chunk.  It never sleeps for host memory: the caller is a guest thread that holds a CPU (a page fault, a read), and a host out
 * of pages can take seconds to find one.  W_EAGAIN: no page right now; the guest waits without the CPU and asks again.
 */
static int
obj_map_nowait(void *fp, lkl_u64 len, lkl_u64 off, void **mem)
{
#if LKL_CORE_TEST
    if (test_short(off))
        return W_EAGAIN;
#endif
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
    return ps5_ki_shm_map_nowait(fp, (unsigned long)len, (long long)off, mem);
#else
    return KI->shm_map(fp, (lki_ulong)len, (lkl_s64)off, mem);      /* FreeBSD's has no no-wait form (the VM test tier) */
#endif
}

int
lkl_win_obj_map(lkl_u64 id, lkl_u64 off, lkl_u64 len, struct lkl_win_info *out)
{
    struct win_obj *o;
    void *fp = NULL, *mem = NULL;
    lkl_u32 idx, oi;
    lkl_u64 alias_other = 0, alias_bytes = 0;
    int e;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return LKL_EINVAL;
    if (len == 0 || len > LKL_WIN_CHUNK || ((off | len) & (W_PAGE - 1)) != 0 || (off & ((lkl_u64)LKL_TARGET_PMAP_GRANULE - 1)) != 0)     /* the PS5 shm_map takes 16 KiB-multiple offsets only (ps5_ad_shmmap.c): refuse here, not as a late EIO */
        return W_EINVAL;
    lkl_host_hlock_lock(W.lock);
    o = obj_by_id(id);
    if (o == NULL || o->state != WS_LIVE) {
        lkl_host_hlock_unlock(W.lock);
        return W_ENOENT;
    }
    if (off > o->size || len > o->size - off) {
        lkl_host_hlock_unlock(W.lock);
        return W_EINVAL;
    }
    idx = slot_reserve(len);
    if (idx != LKL_WIN_MAX) {
        oi = (lkl_u32)(o - W.objs);
        fp = o->fp;
        o->nchunks++;                                   /* the object's file reference stays until this chunk is released */
    }
    lkl_host_hlock_unlock(W.lock);
    if (idx == LKL_WIN_MAX) {
        win_refuse(WIN_R_OBJ_SLOT, W_ENOSPC, -1, (unsigned long)__builtin_return_address(0));
        return W_ENOSPC;
    }
    e = obj_map_nowait(fp, len, off, &mem);
    lkl_host_hlock_lock(W.lock);
    if (e != 0) {
        slot_unreserve(idx, len);
        W.objs[oi].nchunks--;
        lkl_host_hlock_unlock(W.lock);
        if (e == W_EAGAIN) {
            ST_ADD(short_maps, 1);
            return W_EAGAIN;
        }
        win_refuse(WIN_R_OBJ_MAP, e, -1, (unsigned long)__builtin_return_address(0));
        return e == W_ENOMEM ? W_ENOMEM : W_EIO;
    }
    alias_other = win_alias_find(idx, NULL, oi + 1u, off, len, 0, 0, &alias_bytes);
    {
        struct win_slot *s = &W.slots[idx];

        s->gen = (s->gen + 1u) & 0xffffu;
        if (s->gen == 0)
            s->gen = 1;
        s->fp = NULL;
        s->obj = oi + 1u;
        s->off = off;
        s->kva = (lkl_u64)(unsigned long)mem;
        s->len = len;
        s->wbase = s->kva;
        s->wlen = len;
        s->flags = 0;
        s->born_ns = OPS->time();
        s->state = WS_LIVE;
        ord_insert(idx);
        out->id = make_id(idx, s->gen);
        out->kva = s->kva;
        out->len = len;
        out->flags = 0;
        out->wbase = s->kva;
        out->pad = 0;
    }
    lkl_host_hlock_unlock(W.lock);
    win_alias_report("win-memfd-range", (lkl_u64)(unsigned long)mem, alias_other, alias_bytes);
    ST_ADD(slots_live, 1);
    ST_ADD(obj_chunks, 1);
    ST_ADD(obj_bytes, len);
    return 0;
}

int
lkl_win_obj_release(lkl_u64 id)
{
    struct win_obj *o;
    void *fp = NULL;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return W_ENOENT;
    lkl_host_hlock_lock(W.lock);
    o = obj_by_id(id);
    if (o == NULL || o->state != WS_LIVE) {
        lkl_host_hlock_unlock(W.lock);
        return W_ENOENT;
    }
    o->state = WS_REVOKED;                              /* no new chunk, no export */
    obj_put_locked(o, &fp);
    lkl_host_hlock_unlock(W.lock);
    if (fp != NULL)
        KI->fdrop(fp, cur_td());
    return 0;
}

void
lkl_win_drain(void)
{
    lkl_u32 i;

    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return;
    for (i = 0; i < LKL_WIN_MAX; i++) {
        lkl_u64 id = 0;

        lkl_host_hlock_lock(W.lock);
        if (W.slots[i].state != WS_FREE && (W.slots[i].fp != NULL || W.slots[i].obj != 0 || LKL_WIN_SLOT_POOL(&W.slots[i])))
            id = make_id(i, W.slots[i].gen);
        lkl_host_hlock_unlock(W.lock);
        if (id != 0)
            (void)lkl_win_release(id);
    }
    for (i = 0; i < LKL_WIN_MAX; i++) {                 /* what shm_unmap refused earlier: try again, nothing may stay pending */
        struct win_slot *s = &W.slots[i];
        void *td = cur_td();

        lkl_host_hlock_lock(W.lock);
        if (slot_pending(i, 0)) {
            lkl_u32 lc, rc;

            lkl_host_hlock_unlock(W.lock);
            if (flush_slot(i, td, &lc, &rc) != 0)
                flush_edges(lc, rc, td);
        } else if (s->state == WS_REVOKED && s->dead && !s->claim && s->fp != NULL) {
            void *fp = s->fp;
            lkl_u64 kva = s->kva, len = s->len;

            s->claim = 1;
            lkl_host_hlock_unlock(W.lock);
            if (KI->shm_unmap(fp, (void *)(unsigned long)kva, (lki_ulong)len) == 0) {
                lkl_host_hlock_lock(W.lock);
                slot_free(i, &fp);
                lkl_host_hlock_unlock(W.lock);
                KI->fdrop(fp, td);
            } else {
                ST_ADD(unmap_stuck, 1);
                lkl_host_hlock_lock(W.lock);
                s->claim = 0;
                lkl_host_hlock_unlock(W.lock);
            }
        } else {
            lkl_host_hlock_unlock(W.lock);
        }
    }
    for (i = 0; i < LKL_WIN_OBJ_MAX; i++) {
        lkl_u64 id = 0;

        lkl_host_hlock_lock(W.lock);
        if (W.objs[i].state == WS_LIVE)
            id = make_obj_id(i, W.objs[i].gen);
        lkl_host_hlock_unlock(W.lock);
        if (id != 0)
            (void)lkl_win_obj_release(id);
    }
}

/* The kernel address behind the Linux-visible `addr` of a LIVE slot (counts the resolve); a negative errno otherwise.  A physical-run slot has no kernel address: with poolp != NULL it reports
 * (pool, pool offset of addr) and *kvap = 0, otherwise -ENODEV (lkl_win_page / lkl_win_kva). */
static int
win_resolve(lkl_u64 addr, lkl_u32 prot, lkl_u64 *kvap, lkl_u64 *poolp, lkl_u64 *poffp)
{
    lkl_u32 pos;
    int res = -P_ENODEV;

#if !LKL_TARGET_DMEM_POOL
    (void)poffp;
#endif
    ST_ADD(resolves, 1);
    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE) || (addr & (W_PAGE - 1)) != 0) {
        ST_ADD(resolve_fail, 1);
        return -P_ENODEV;
    }
    lkl_host_hlock_lock(W.lock);
    pos = ord_upper(addr);
    if (pos != 0) {
        struct win_slot *s = &W.slots[W.ord[pos - 1]];

        if (s->state == WS_LIVE && addr - s->wbase < s->wlen) {
            if (((prot & 2u) && (s->flags & LKL_WIN_F_RO)) || (prot & 4u))      /* read-only object written, or ANY execute: never */
                res = -P_EACCES;
#if LKL_TARGET_DMEM_POOL
            else if (s->pool != 0) {
                if (poolp != NULL) {
                    res = 0;
                    *kvap = 0;
                    *poolp = s->pool;
                    *poffp = s->poff + (addr - s->wbase);
                }
            }
#endif
            else if (KI->pmap_kextract != NULL) {
                res = 0;
                *kvap = s->kva + (addr - s->wbase);
                if (poolp != NULL)
                    *poolp = 0;
            }
        }
    }
    lkl_host_hlock_unlock(W.lock);
    if (res != 0)
        ST_ADD(resolve_fail, 1);
    return res;
}

/* /proc/host/phys mappings (core/entry/host_ctl.c): the Linux-visible alias of host physical memory is resolved by the host view's hook, never through a slot. */
int (*lkl_win_phys_hook)(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);

int
lkl_win_is_phys(lkl_u64 addr)
{
    return addr - LKL_HOST_PHYS_ALIAS_BASE < LKL_HOST_PHYS_ALIAS_LEN;
}

int
lkl_win_page(lkl_u64 addr, lkl_u32 prot, void **page)
{
    lkl_u64 kva = 0, ppa;
    int res;

    if (lkl_win_is_phys(addr)) {
        if (lkl_win_phys_hook == NULL || KI->PHYS_TO_VM_PAGE == NULL || lkl_win_phys_hook(addr, prot, &ppa) != 0)
            return -P_ENODEV;
        *page = KI->PHYS_TO_VM_PAGE(ppa);
        return *page == NULL ? -P_ENODEV : 0;      /* host memory the VM has no page for cannot be entered through pmap_enter */
    }

    if (KI->PHYS_TO_VM_PAGE == NULL) {
        ST_ADD(resolves, 1);
        ST_ADD(resolve_fail, 1);
        return -P_ENODEV;
    }
    res = win_resolve(addr, prot, &kva, NULL, NULL);
    if (res != 0)
        return res;
    /* The slot cannot be retired under us: Linux removes every mapping (a projection UNMAP, serialised with this MAP by the projection lock) before it
     * releases the slot, and the page stays wired by shm_map until then. */
    *page = KI->PHYS_TO_VM_PAGE(KI->pmap_kextract(kva));
    if (*page == NULL) {
        ST_ADD(resolve_fail, 1);
        return -P_ENODEV;
    }
    return 0;
}

int
lkl_win_kva(lkl_u64 addr, lkl_u32 prot, lkl_u64 *kva)
{
    return win_resolve(addr, prot, kva, NULL, NULL);
}

int
lkl_win_pa(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa)
{
    lkl_u64 kva = 0, pool = 0, poff = 0;
    int res;

    if (lkl_win_is_phys(addr))                      /* the host physical alias: the address names the page itself */
        return lkl_win_phys_hook != NULL && lkl_win_phys_hook(addr, prot, pa) == 0 ? 0 : -P_ENODEV;
    res = win_resolve(addr, prot, &kva, &pool, &poff);
    if (res != 0)
        return res;
#if LKL_TARGET_DMEM_POOL
    if (pool != 0) {                                /* the slot's pool pages are the controller's direct memory: they stay valid until the slot is released (a pool is never released under a slot) */
        if (lkl_target_dmem_pool_pa(pool, poff, pa) != 0 || *pa == 0) {
            ST_ADD(resolve_fail, 1);
            return -P_ENODEV;
        }
        return 0;
    }
#endif
    *pa = (lkl_u64)KI->pmap_kextract(kva);          /* same lifetime rule as lkl_win_page: the slot's pages stay wired until Linux has removed its mappings */
    if (*pa == 0) {
        ST_ADD(resolve_fail, 1);
        return -P_ENODEV;
    }
    return 0;
}

int
lkl_win_fini(void)
{
    if (!__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return 0;
    if (__atomic_load_n(&W.st.slots_live, __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&W.st.objs_live, __ATOMIC_ACQUIRE) != 0)
        return LKL_EBUSY;
    __atomic_store_n(&w_up, 0, __ATOMIC_SEQ_CST);
    lkl_host_hlock_free(W.lock);
    W.lock = NULL;
    return 0;
}

void
lkl_win_stats_get(struct lkl_win_stats *out)
{
    out->imported = __atomic_load_n(&W.st.imported, __ATOMIC_RELAXED);
    out->released = __atomic_load_n(&W.st.released, __ATOMIC_RELAXED);
    out->refused = __atomic_load_n(&W.st.refused, __ATOMIC_RELAXED);
    out->resolves = __atomic_load_n(&W.st.resolves, __ATOMIC_RELAXED);
    out->resolve_fail = __atomic_load_n(&W.st.resolve_fail, __ATOMIC_RELAXED);
    out->bytes_live = __atomic_load_n(&W.st.bytes_live, __ATOMIC_RELAXED);
    out->slots_live = __atomic_load_n(&W.st.slots_live, __ATOMIC_RELAXED);
    out->objs_created = __atomic_load_n(&W.st.objs_created, __ATOMIC_RELAXED);
    out->objs_released = __atomic_load_n(&W.st.objs_released, __ATOMIC_RELAXED);
    out->obj_grows = __atomic_load_n(&W.st.obj_grows, __ATOMIC_RELAXED);
    out->obj_chunks = __atomic_load_n(&W.st.obj_chunks, __ATOMIC_RELAXED);
    out->objs_live = __atomic_load_n(&W.st.objs_live, __ATOMIC_RELAXED);
    out->unmap_stuck = __atomic_load_n(&W.st.unmap_stuck, __ATOMIC_RELAXED);
    out->obj_bytes = __atomic_load_n(&W.st.obj_bytes, __ATOMIC_RELAXED);
    out->short_maps = __atomic_load_n(&W.st.short_maps, __ATOMIC_RELAXED);
}

#if LKL_MM_DIAG
void lkl_win_refuse_diag_snapshot(struct lkl_win_refuse_diag *out)
{
    unsigned i, j;

    for (i = 0; i < LKL_WIN_REFUSE_REASONS; i++) {
        out->reasons[i] = __atomic_load_n(&refuse_diag.reasons[i], __ATOMIC_RELAXED);
        for (j = 0; j < 2; j++) {
            out->first[i][j].caller = __atomic_load_n(&refuse_diag.first[i][j].caller, __ATOMIC_ACQUIRE);
            out->first[i][j].err = __atomic_load_n(&refuse_diag.first[i][j].err, __ATOMIC_RELAXED);
            out->first[i][j].fd = __atomic_load_n(&refuse_diag.first[i][j].fd, __ATOMIC_RELAXED);
        }
    }
    for (i = 0; i < LKL_WIN_REFUSE_CALLERS; i++) {
        out->callers[i].caller = __atomic_load_n(&refuse_diag.callers[i].caller, __ATOMIC_RELAXED);
        out->callers[i].count = __atomic_load_n(&refuse_diag.callers[i].count, __ATOMIC_RELAXED);
    }
    out->caller_overflow = __atomic_load_n(&refuse_diag.caller_overflow, __ATOMIC_RELAXED);
}
#endif

#ifndef LKL_HIDDEN
#define LKL_HIDDEN __attribute__((visibility("hidden")))
#endif
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

/*
 * WN1: one self-contained line (body only, no Linux call, lock-free):
 *   win slots=<live>/<LKL_WIN_MAX> bytes=<live> memfd=<bytes of them that are chunks of memfds that crossed: the rest is imports> short=<chunk maps that found no host page> objs=<live>/<LKL_WIN_OBJ_MAX> objs_released=<n> imported=<n> released=<n> unmap_stuck=<n> oldest_slot_ms=<age of the oldest LIVE slot>
 *       refuse=<reason>:<n>,...   (reasons: notshm empty size range slot shmmap overlap prange pref pslot oslot ocreate omap; only the nonzero ones; "-" when none)
 * A slot whose oldest_slot_ms keeps growing while unmap_stuck rises is the wired one; refusals are counted even with LKL_MM_DIAG=0.
 */
int
lkl_win_line(char *buf, unsigned long n)
{
    static const char *const names[13] = { "notshm", "empty", "size", "range", "slot", "shmmap", "overlap", "prange", "pref", "pslot", "oslot", "ocreate", "omap" };
    struct lkl_win_stats ws;
    lkl_u64 now, oldest = 0;
    unsigned long o;
    unsigned i, any = 0;
    int r;

    if (n == 0 || !__atomic_load_n(&w_up, __ATOMIC_ACQUIRE))
        return 0;
    now = OPS->time();
    for (i = 0; i < LKL_WIN_MAX; i++) {
        lkl_u64 b;

        if (__atomic_load_n(&W.slots[i].state, __ATOMIC_RELAXED) != WS_LIVE)
            continue;
        b = __atomic_load_n(&W.slots[i].born_ns, __ATOMIC_RELAXED);
        if (b != 0 && now > b && now - b > oldest)
            oldest = now - b;
    }
    lkl_win_stats_get(&ws);
    r = host_snprintf(buf, n,
        "win slots=%u/%u bytes=%llu memfd=%llu short=%llu objs=%u/%u objs_released=%llu imported=%llu released=%llu unmap_stuck=%llu oldest_slot_ms=%llu refuse=",
        ws.slots_live, LKL_WIN_MAX, (unsigned long long)ws.bytes_live, (unsigned long long)ws.obj_bytes, (unsigned long long)ws.short_maps, ws.objs_live, LKL_WIN_OBJ_MAX, (unsigned long long)ws.objs_released,
        (unsigned long long)ws.imported, (unsigned long long)ws.released, (unsigned long long)ws.unmap_stuck, (unsigned long long)(oldest / 1000000ull));
    if (r < 0)
        return 0;
    o = (unsigned long)r < n ? (unsigned long)r : n - 1;
    for (i = 0; i < 13 && o + 1 < n; i++) {
        lkl_u64 c = __atomic_load_n(&refuse_n[i], __ATOMIC_RELAXED);

        if (c == 0)
            continue;
        r = host_snprintf(buf + o, n - o, "%s%s:%llu", any ? "," : "", names[i], (unsigned long long)c);
        if (r < 0)
            break;
        o += (unsigned long)r < n - o ? (unsigned long)r : n - o - 1;
        any = 1;
    }
    if (!any && o + 2 < n) {
        buf[o++] = '-';
        buf[o] = '\0';
    }
    return (int)o;
}
