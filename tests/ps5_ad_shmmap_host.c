/*
 * ps5_ad_shmmap_host.c - host test of core/target/ps5/ps5_ad_shmmap.c against a scripted model of the Sony 10.60 entries (docs/ps5_ad/shmmap.md).
 * The model keeps a shared-memory object (shmfd + vm_object + 16 KiB pages with the real field offsets) and enforces the contracts the adapter relies on: the object lock is held
 * around grab / lookup / haspage / getpages / zero_invalid / unswapped and NOT around qenter; page locks (exact stripe address) around wire / unwire / free; shm_kmappings > 0
 * while any page is grabbed (the shrink check of shm_dotruncate); pages are wired, valid, dirty and unbusied before pmap_qenter, unmapped before they are unwired; the kva
 * window is freed exactly as allocated; every mapping is balanced.  Violations are counted; the checks compare results and model state.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_shmmap.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"

static int ring_lines;
int lkl_printf(const char *fmt, ...) { (void)fmt; ring_lines++; return 0; }

static int checks, failures;
static void bind_golden_table(const char *path)
{
    unsigned char *data;
    long n;
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END) != 0 || (n = ftell(file)) <= 0 || fseek(file, 0, SEEK_SET) != 0 ||
        (data = malloc((size_t)n)) == NULL || fread(data, 1, (size_t)n, file) != (size_t)n ||
        ps5_fw_bind(data, (ps5_u64)n) != 0) {
        fprintf(stderr, "failed to bind golden firmware table: %s\n", path);
        exit(2);
    }
    free(data);
    fclose(file);
}
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static int viol;
#define VIOL_IF(c) do { if (c) { viol++; printf("VIOLATION %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef unsigned long long u64;
typedef unsigned int u32;
#define PGSZ 0x4000ull
#define NIDX 64

/* ---- the model objects ---- */
struct fake_file {
    void *f_data;                        /* +0 */
    char pad[0x18];
    unsigned short f_type;               /* +0x20 */
};
struct fake_shmfd {
    u64 size;                            /* +0 */
    u64 object;                          /* +8 */
    char pad[0x10];
    int kmappings;                       /* +0x20 */
};
struct fake_page {
    char p0[0x30];
    u32 phys;                            /* +0x30 */
    char p1[0x58 - 0x34];
    u32 wire;                            /* +0x58 */
    u32 busy;                            /* +0x5c */
    char p2[0x66 - 0x60];
    unsigned char queue;                 /* +0x66 */
    char p3[0x6c - 0x67];
    u32 valid;                           /* +0x6c */
    u32 dirty;                           /* +0x70 */
    char p4[0x78 - 0x74];
    int in_obj, freed;                   /* model */
    unsigned mapcount;
    u64 idx;
    unsigned char data;                  /* the contents, one tag byte */
};
struct fake_obj {
    char p0[0x18];
    u64 lock;                            /* +0x18 */
    char p1[0x9d - 0x20];
    unsigned char type;                  /* +0x9d */
    char p2[0x100 - 0x9e];
    struct fake_page *pg[NIDX];          /* model */
    unsigned char swap_has[NIDX], swap_data[NIDX], swap_fail[NIDX];
    int held;
};
#define OFF(t, f, o) _Static_assert(__builtin_offsetof(t, f) == (o), #t "." #f)
OFF(struct fake_file, f_type, 0x20); OFF(struct fake_shmfd, kmappings, 0x20); OFF(struct fake_page, phys, 0x30); OFF(struct fake_page, wire, 0x58); OFF(struct fake_page, busy, 0x5c);
OFF(struct fake_page, queue, 0x66); OFF(struct fake_page, valid, 0x6c); OFF(struct fake_page, dirty, 0x70); OFF(struct fake_obj, lock, 0x18); OFF(struct fake_obj, type, 0x9d);

static struct fake_obj obj, obj2;
static struct fake_shmfd shmfd, shmfd2;
static struct fake_file fShm, fShm2, fPlain, fNoData;
static struct fake_page pool[4][NIDX * 4];
static int pool_n[4];

static struct { char pad[0x38]; u64 haspage; u64 unswapped; } pagerops;
static u64 pager_tab[4];
static char lockarr[0x4000 + 0x100] __attribute__((aligned(64)));

/* ---- kva / pmap model ---- */
#define ARENA_BASE 0xffff800040000000ull
#define ARENA_GROUPS 65536
static struct fake_page *mapped[ARENA_GROUPS];
static struct { u64 va, size; int live; } kva_rec[32768];
static int kva_n, kva_live, kva_fail;
static u64 arena_next = ARENA_BASE + 0x100000;
static int n_qenter, n_qremove, n_guard_qremove;

/* ---- instrumentation ---- */
static void *held_word[8]; static int held_n;
static int n_grab, n_lookup, n_haspage, n_getpages, n_zeroinv, n_unswapped, n_wire, n_unwire, n_free, n_xunb, n_lock, n_unlock;
static int wl_calls, wu_calls;
static u64 last_alloc_size;
static int xunbusy_waiters;              /* grab hands out pages with the waiters bit set: cmpxchg 2 -> 1 fails */
static int grab_null;                    /* grab answers NULL (a NOWAIT-style failure the real call never gives with flags 0) */
#define ALLOC_NOWAIT 0x8000              /* dis 0xb85278: test r14w,r14w; js */
static int free_pages_left;              /* the host's free pages: -1 = plenty.  At 0 a NOWAIT grab answers NULL, a waiting one sleeps (vm_wait) */
static int n_slept, n_nowait, last_flags;


static struct fake_obj *obj_of_lockaddr(void *a)
{
    if (a == &obj.lock) return &obj;
    if (a == &obj2.lock) return &obj2;
    return NULL;
}
static void m_rwlock(void *lock, const char *file, int line)
{
    struct fake_obj *o = obj_of_lockaddr(lock);
    wl_calls++;
    VIOL_IF(o == NULL || file != NULL || line != 0);
    if (!o) return;
    VIOL_IF(o->held);
    o->held = 1;
}
static void m_rwunlock(void *lock, const char *file, int line)
{
    struct fake_obj *o = obj_of_lockaddr(lock);
    wu_calls++;
    VIOL_IF(o == NULL || file != NULL || line != 0);
    if (!o) return;
    VIOL_IF(!o->held);
    o->held = 0;
}
static int page_lock_held(struct fake_page *m)
{
    void *w = lockarr + ((m->phys >> 21) & 0xff) * 0x40 + 0x18;       /* independent formulation of the stripe: (pa >> 21) % 256 locks, 0x40 apart */
    int i;
    for (i = 0; i < held_n; i++) if (held_word[i] == w) return 1;
    return 0;
}
/* (page lock words are checked by address in page_lock_held) */
static void m_mtx_lock(void *w, int opts, const char *file, int line)
{
    int i;
    n_lock++;
    VIOL_IF(opts != 0 || file != NULL || line != 0);
    VIOL_IF((char *)w < lockarr || (char *)w >= lockarr + 0x4000);
    for (i = 0; i < held_n; i++) VIOL_IF(held_word[i] == w);
    VIOL_IF(held_n >= 8);
    held_word[held_n++] = w;
}
static void m_mtx_unlock(void *w, int opts, const char *file, int line)
{
    int i, found = 0;
    n_unlock++;
    VIOL_IF(opts != 0 || file != NULL || line != 0);
    for (i = 0; i < held_n; i++) if (held_word[i] == w) { held_word[i] = held_word[--held_n]; found = 1; break; }
    VIOL_IF(!found);
}

static struct fake_page *new_page(struct fake_obj *o, u64 idx)
{
    int s = o == &obj ? 0 : 1;
    struct fake_page *m = &pool[s][pool_n[s]++];
    memset(m, 0, sizeof(*m));
    m->phys = 0x20000000u + (u32)(pool_n[s] + s * 300) * 0x00600000u + (u32)pool_n[s] * 0x4000u;
    m->queue = 0xff; m->busy = 1; m->in_obj = 1; m->idx = idx;
    o->pg[idx] = m;
    return m;
}
static struct fake_obj *obj_of_page(struct fake_page *m) { return (m >= &pool[0][0] && m < &pool[0][NIDX * 4]) ? &obj : &obj2; }

static void *m_lookup(void *op, u64 idx)
{
    struct fake_obj *o = op;
    n_lookup++;
    VIOL_IF(!o->held || idx >= NIDX);
    return idx < NIDX ? (void *)o->pg[idx] : NULL;
}
static struct fake_shmfd *shmfd_of_obj(struct fake_obj *o) { return o == &obj ? &shmfd : &shmfd2; }
static void *m_grab(void *op, u64 idx, int flags)
{
    struct fake_obj *o = op;
    struct fake_page *m;
    n_grab++;
    if (grab_null) return NULL;
    VIOL_IF(!o->held || idx >= NIDX);
    VIOL_IF(flags != 0 && flags != ALLOC_NOWAIT);              /* dis 0x818146: edx = 0 */
    VIOL_IF(shmfd_of_obj(o)->kmappings < 1);                   /* the shrink is already blocked while pages are taken */
    if (idx >= NIDX) return NULL;
    last_flags = flags;
    n_nowait += flags == ALLOC_NOWAIT;
    m = o->pg[idx];
    if (m == NULL) {
        if (free_pages_left == 0) {
            if (flags == ALLOC_NOWAIT) return NULL;
            n_slept++;                                         /* sleeps until the host frees a page */
        } else if (free_pages_left > 0) {
            free_pages_left--;
        }
        m = new_page(o, idx);
        m->valid = 0;
    }
    VIOL_IF(m->busy != 1);
    m->busy = xunbusy_waiters ? (2u | 4u) : 2u;
    return m;
}
static int m_haspage(void *op, u64 idx, int *b, int *a)
{
    struct fake_obj *o = op;
    n_haspage++;
    VIOL_IF(!o->held || b != NULL || a != NULL || idx >= NIDX);
    return o->swap_has[idx];
}
static int m_getpages(void *op, void **ma, int count, void *rb, void *ra)
{
    struct fake_obj *o = op;
    struct fake_page *m = ma ? ma[0] : NULL;
    n_getpages++;
    VIOL_IF(!o->held || ma == NULL || count != 1 || rb != NULL || ra != NULL || m == NULL);
    if (!m) return 5;
    VIOL_IF(m->busy == 1 || m->wire != 0);                     /* busied and not yet wired (the error path frees it) */
    if (o->swap_fail[m->idx]) return 4;
    m->data = o->swap_data[m->idx];
    m->valid = 0xffffffffu;
    return 0;
}
static void m_zeroinv(void *mp, int setvalid)
{
    struct fake_page *m = mp;
    n_zeroinv++;
    VIOL_IF(!obj_of_page(m)->held || setvalid != 1 || m->busy == 1);
    m->data = 0;
    m->valid = 0xffffffffu;
}
static void m_unswapped(void *mp)
{
    struct fake_page *m = mp;
    n_unswapped++;
    VIOL_IF(!obj_of_page(m)->held);
    VIOL_IF(m->dirty != 0xffffffffu || m->valid != 0xffffffffu);        /* after the dirty marking */
}
static void m_wire(void *mp)
{
    struct fake_page *m = mp;
    n_wire++;
    VIOL_IF(!page_lock_held(m));
    VIOL_IF(m->valid != 0xffffffffu || m->busy == 1);                    /* wired while still busied, once valid */
    if (m->wire == 0) m->queue = 0xff;                                  /* the first wire dequeues */
    m->wire++;
}
static int m_unwire(void *mp, int queue)
{
    struct fake_page *m = mp;
    n_unwire++;
    VIOL_IF(!page_lock_held(m));
    VIOL_IF(queue != 0);                                                /* PQ_INACTIVE */
    VIOL_IF(m->wire == 0);
    VIOL_IF(shmfd_of_obj(obj_of_page(m))->kmappings < 1);               /* the shrink block outlives the wiring */
    VIOL_IF(m->wire - 1 < m->mapcount);                                 /* every mapping keeps one wire: unmapped before it is unwired */
    if (m->wire == 0) return 0;
    m->wire--;
    if (m->wire != 0) return 0;
    m->queue = (unsigned char)queue;
    return 1;
}
static void m_free(void *mp)
{
    struct fake_page *m = mp;
    n_free++;
    VIOL_IF(!page_lock_held(m) || m->busy == 1 || m->wire != 0);
    m->freed = 1; m->in_obj = 0;
    obj_of_page(m)->pg[m->idx] = NULL;
}
static void m_xunbusy(void *mp)
{
    struct fake_page *m = mp;
    n_xunb++;
    VIOL_IF(m->busy != (2u | 4u));
    m->busy = 1;
}
static u64 m_kva_alloc(u64 size)
{
    u64 va;
    last_alloc_size = size;
    VIOL_IF(size == 0 || (size & (PGSZ - 1)) != 0);
    if (kva_fail) return 0;
    va = arena_next;
    arena_next += size;
    VIOL_IF(arena_next - ARENA_BASE > (u64)ARENA_GROUPS * PGSZ);
    kva_rec[kva_n].va = va; kva_rec[kva_n].size = size; kva_rec[kva_n].live = 1; kva_n++; kva_live++;
    return va;
}
static void m_kva_free(u64 va, u64 size)
{
    int i;
    for (i = 0; i < kva_n; i++) if (kva_rec[i].live && kva_rec[i].va == va) {
        VIOL_IF(kva_rec[i].size != size);
        kva_rec[i].live = 0; kva_live--;
        return;
    }
    VIOL_IF(1);                                                         /* freed something never allocated / twice */
}
static void m_qenter(u64 va, void **ma, int count)
{
    int i;
    n_qenter++;
    VIOL_IF((va & (PGSZ - 1)) != 0 || count < 1 || count > 32);
    for (i = 0; i < count; i++) {
        struct fake_page *m = ma[i];
        u64 g = (va - ARENA_BASE) / PGSZ + (u64)i;
        VIOL_IF(g >= ARENA_GROUPS || mapped[g] != NULL);
        VIOL_IF(m->wire == 0 || m->valid != 0xffffffffu || m->dirty != 0xffffffffu || m->busy != 1);   /* wired, valid, dirty, unbusied before it is mapped */
        VIOL_IF(shmfd_of_obj(obj_of_page(m))->kmappings < 1);
        VIOL_IF(obj.held || obj2.held);                                  /* not under the object lock (dis 0x5609a2 unlock, 0x5609b3 qenter) */
        if (g < ARENA_GROUPS) { mapped[g] = m; m->mapcount++; }
    }
}
static void m_qremove(u64 va, int count)
{
    int i;
    n_qremove++;
    VIOL_IF((va & (PGSZ - 1)) != 0 || count < 1);
    if (count == 1 && kva_n > 0 && kva_rec[kva_n - 1].live && va == kva_rec[kva_n - 1].va) n_guard_qremove++;
    for (i = 0; i < count; i++) {
        u64 g = (va - ARENA_BASE) / PGSZ + (u64)i;
        if (g < ARENA_GROUPS && mapped[g] != NULL) {
            mapped[g]->mapcount--;
            mapped[g] = NULL;
        }
    }
}

/* pmap_kextract model: a transcription of the decoded 0x8e3450 (docs/ps5_ad/shmmap.md) over a fake DMAP (PML4 slot 0x1fe, PDPT slot 0) and fake page tables:
 * a DMAP address gives va - base; a mapped group gives the first 4 KiB entry's frame | (va & 0x3fff); an unmapped group has entry 0; a 2 MiB leaf; no page table: low memory contents. */
#define KX_LARGE_VA 0xffffffff40000000ull
#define KX_LARGE_PA 0x80600000ull
#define KX_NOPT_VA  0xffffffff80000000ull
#define KX_GARBAGE  0xabc000ull
static int kx_calls;
static u64 kx_last;
static u64 m_kextract(u64 va)
{
    u64 base = 0xffff800000000000ull | (0x1feull << 39);
    u64 end = 0xffff800000000000ull | (0x1ffull << 39);

    kx_calls++;
    kx_last = va;
    if (va >= base && va < end) return va - base;
    if (va >= KX_LARGE_VA && va < KX_LARGE_VA + 0x200000) return KX_LARGE_PA | (va & 0x1fffff);
    if (va >= KX_NOPT_VA && va < KX_NOPT_VA + 0x200000) return KX_GARBAGE | (va & 0x3fff);
    if (va >= ARENA_BASE && va < ARENA_BASE + (u64)ARENA_GROUPS * PGSZ) {
        struct fake_page *m = mapped[(va - ARENA_BASE) / PGSZ];
        return (m ? (u64)m->phys : 0) | (va & 0x3fff);
    }
    return 0;
}

static struct ps5_shmmap_raw mocks;
static struct ps5_shmmap_stats S0;

static void model_reset(void)
{
    memset(&obj, 0, sizeof(obj)); memset(&obj2, 0, sizeof(obj2));
    memset(&shmfd, 0, sizeof(shmfd)); memset(&shmfd2, 0, sizeof(shmfd2));
    memset(pool, 0, sizeof(pool)); memset(pool_n, 0, sizeof(pool_n));
    memset(mapped, 0, sizeof(mapped)); memset(kva_rec, 0, sizeof(kva_rec));
    kva_n = kva_live = kva_fail = 0; arena_next = ARENA_BASE + 0x100000;
    n_qenter = n_qremove = n_guard_qremove = 0;
    held_n = 0; xunbusy_waiters = 0; grab_null = 0;
    free_pages_left = -1; n_slept = n_nowait = last_flags = 0;
    n_grab = n_lookup = n_haspage = n_getpages = n_zeroinv = n_unswapped = n_wire = n_unwire = n_free = n_xunb = n_lock = n_unlock = 0;
    wl_calls = wu_calls = 0;
    obj.type = 1; obj2.type = 1;
    shmfd.object = (u64)&obj; shmfd.size = 0x40000;                     /* 16 pages */
    shmfd2.object = (u64)&obj2; shmfd2.size = 0x40000;
    memset(&fShm, 0, sizeof(fShm)); memset(&fShm2, 0, sizeof(fShm2)); memset(&fPlain, 0, sizeof(fPlain)); memset(&fNoData, 0, sizeof(fNoData));
    fShm.f_data = &shmfd; fShm.f_type = 8;
    fShm2.f_data = &shmfd2; fShm2.f_type = 8;
    fPlain.f_data = &shmfd; fPlain.f_type = 1;                          /* a vnode-ish file that points at shm memory: never touched */
    fNoData.f_type = 8;
    pagerops.haspage = (u64)m_haspage; pagerops.unswapped = (u64)m_unswapped;
    pager_tab[1] = (u64)&pagerops;
    mocks.pager_ops = (u64)pager_tab;
    mocks.cfi_haspage_lo = (u64)m_haspage - 24;                         /* the model functions are members of a 14-thunk / 0x88a-thunk table */
    mocks.cfi_unswapped_lo = (u64)m_unswapped - 40;
    ring_lines = 0;
    ps5_ad_shmmap_stats(&S0);
}
static int idle_ok(void)
{
    return held_n == 0 && !obj.held && !obj2.held;
}
static int obj_clean(struct fake_obj *o)
{
    int i, ok = 1;
    for (i = 0; i < NIDX; i++) {
        struct fake_page *m = o->pg[i];
        if (m && (m->wire != 0 || m->busy != 1)) ok = 0;
        if (m && m->wire == 0 && m->queue != 0 && m->queue != 1 && m->queue != 0xff) ok = 0;
    }
    return ok;
}
static void check_balanced(const char *what)
{
    int g, mappedn = 0;
    for (g = 0; g < ARENA_GROUPS; g++) mappedn += mapped[g] != NULL;
    if (mappedn != 0 || kva_live != 0 || shmfd.kmappings != 0 || shmfd2.kmappings != 0 || !obj_clean(&obj) || !obj_clean(&obj2) || !idle_ok()) {
        printf("UNBALANCED after %s: mapped=%d kva_live=%d kmap=%d/%d clean=%d/%d idle=%d\n", what, mappedn, kva_live, shmfd.kmappings, shmfd2.kmappings, obj_clean(&obj), obj_clean(&obj2), idle_ok());
        failures++;
    }
    checks++;
}
static struct fake_page *page_at(void *mem, int i) { return mapped[((u64)mem - ARENA_BASE) / PGSZ + (u64)i]; }
static int pages_wired(struct fake_obj *o, int from, int n, u32 w)
{
    int i;
    for (i = from; i < from + n; i++) if (!o->pg[i] || o->pg[i]->wire != w) return 0;
    return 1;
}

static void test_basic(void)
{
    void *a = NULL, *b = NULL;
    struct ps5_shmmap_stats st;
    int i;

    model_reset();
    CHECK(ps5_ki_shm_map(&fShm, 5 * PGSZ, 0, &a) == 0);
    CHECK(a != NULL && ((u64)a & (PGSZ - 1)) == 0);
    CHECK(last_alloc_size == 6 * PGSZ);                                  /* the pages plus one guard */
    CHECK(n_guard_qremove == 1 && mapped[((u64)a - ARENA_BASE) / PGSZ - 1] == NULL);
    for (i = 0; i < 5; i++) {
        struct fake_page *m = page_at(a, i);
        CHECK(m != NULL && m == obj.pg[i] && m->wire == 1 && m->dirty == 0xffffffffu && m->valid == 0xffffffffu && m->busy == 1 && m->data == 0);
    }
    CHECK(page_at(a, 5) == NULL);
    CHECK(shmfd.kmappings == 1);
    CHECK(n_haspage == 5 && n_getpages == 0 && n_zeroinv == 5 && n_unswapped == 5 && n_wire == 5);
    CHECK(wl_calls == wu_calls && n_lock == n_unlock);
    ps5_ad_shmmap_stats(&st);
    CHECK(st.maps - S0.maps == 1 && st.live - S0.live == 1 && st.zerofill - S0.zerofill == 5 && st.refused == S0.refused);
    CHECK(ring_lines == 0);

    /* a second mapping of pages 2..3 of the same object */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 2 * PGSZ, &b) == 0);
    CHECK(b != NULL && page_at(b, 0) == obj.pg[2] && page_at(b, 1) == obj.pg[3]);
    CHECK((u64)b >= (u64)a + 5 * PGSZ + PGSZ || (u64)b + 2 * PGSZ + PGSZ <= (u64)a);     /* never adjacent: a guard page between two windows */
    CHECK(pages_wired(&obj, 0, 2, 1) && pages_wired(&obj, 2, 2, 2) && pages_wired(&obj, 4, 1, 1));
    CHECK(shmfd.kmappings == 2);
    {
        void *cant = NULL;
        /* the shrink of shm_dotruncate: refused (EBUSY) while kmappings > 0 */
        CHECK(shmfd.kmappings > 0);
        /* exact-entry unmap */
        CHECK(ps5_ki_shm_unmap(&fShm, a, 4 * PGSZ) == 22);               /* a part of the entry */
        CHECK(ps5_ki_shm_unmap(&fShm, a, 6 * PGSZ) == 22);               /* more than the entry */
        CHECK(ps5_ki_shm_unmap(&fShm, (char *)a + PGSZ, 4 * PGSZ) == 22);/* shifted */
        CHECK(ps5_ki_shm_unmap(&fShm, (char *)a + PGSZ, 5 * PGSZ) == 22);
        CHECK(ps5_ki_shm_unmap(&fShm2, a, 5 * PGSZ) == 22);              /* another object's file */
        CHECK(ps5_ki_shm_unmap(&fPlain, a, 5 * PGSZ) == 22);             /* not a shm file */
        CHECK(ps5_ki_shm_unmap(&fNoData, a, 5 * PGSZ) == 22);
        CHECK(ps5_ki_shm_unmap(NULL, a, 5 * PGSZ) == 22);
        CHECK(ps5_ki_shm_unmap(&fShm, NULL, 5 * PGSZ) == 22);
        CHECK(ps5_ki_shm_unmap(&fShm, a, 0) == 22);
        CHECK(ps5_ki_shm_unmap(&fShm, cant, 5 * PGSZ) == 22);
        CHECK(n_unwire == 0 && n_qremove == 2 && shmfd.kmappings == 2 && pages_wired(&obj, 2, 2, 2));
        CHECK(ps5_ki_shm_unmap(&fShm, a, 5 * PGSZ) == 0);
        CHECK(pages_wired(&obj, 0, 2, 0) && pages_wired(&obj, 2, 2, 1) && pages_wired(&obj, 4, 1, 0));
        CHECK(obj.pg[0]->queue == 0 && obj.pg[4]->queue == 0 && obj.pg[2]->queue == 0xff);
        CHECK(shmfd.kmappings == 1 && page_at(a, 0) == NULL && page_at(b, 0) == obj.pg[2]);
        CHECK(ps5_ki_shm_unmap(&fShm, a, 5 * PGSZ) == 22);               /* a second unmap */
        CHECK(ps5_ki_shm_unmap(&fShm, b, 2 * PGSZ) == 0);
        CHECK(pages_wired(&obj, 0, 5, 0) && shmfd.kmappings == 0);
        CHECK(ps5_ki_shm_unmap(&fShm, b, 2 * PGSZ) == 22);
    }
    ps5_ad_shmmap_stats(&st);
    CHECK(st.unmaps - S0.unmaps == 2 && st.live == S0.live);
    check_balanced("basic");
    CHECK(ring_lines == 0);
}

static void test_pager(void)
{
    void *a = NULL;
    struct fake_page *r;

    model_reset();
    obj.swap_has[1] = 1; obj.swap_data[1] = 0xa1;                         /* paged out */
    r = new_page(&obj, 2); r->valid = 0xffffffffu; r->data = 0xb2; r->queue = 1;     /* resident, valid, on the active queue */
    r = new_page(&obj, 3); r->valid = 0x0000ffffu; r->data = 0xc3;          /* resident but only partly valid, and swapped */
    obj.swap_has[3] = 1; obj.swap_data[3] = 0xc4;
    CHECK(ps5_ki_shm_map(&fShm, 5 * PGSZ, 0, &a) == 0);
    CHECK(page_at(a, 0)->data == 0 && page_at(a, 1)->data == 0xa1 && page_at(a, 2)->data == 0xb2 && page_at(a, 3)->data == 0xc4 && page_at(a, 4)->data == 0);
    CHECK(n_haspage == 4 && n_getpages == 2 && n_zeroinv == 2);            /* the valid resident page needs no pager at all */
    CHECK(n_unswapped == 5 && pages_wired(&obj, 0, 5, 1) && obj.pg[2]->queue == 0xff);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 5 * PGSZ) == 0);
    CHECK(obj.pg[2]->queue == 0 && obj.pg[2]->data == 0xb2);               /* contents survive the map and unmap */
    check_balanced("pager");
}

static void test_pagein_failure(void)
{
    void *a = NULL;
    struct ps5_shmmap_stats st;
    u64 idx;

    model_reset();
    obj.swap_has[2] = 1; obj.swap_fail[2] = 1;
    CHECK(ps5_ki_shm_map(&fShm, 4 * PGSZ, 0, &a) == 5);                   /* EIO */
    CHECK(a == NULL && ring_lines == 1 && n_free == 1 && obj.pg[2] == NULL);    /* the busied page is freed (dis 0x818470) */
    CHECK(pages_wired(&obj, 0, 2, 0) && n_unwire == 2 && n_qenter == 0);
    ps5_ad_shmmap_stats(&st);
    CHECK(st.refused - S0.refused == 1 && st.live == S0.live);
    check_balanced("pagein-failure first batch");
    /* the failure in the second batch: the first 32 pages are mapped and must be unmapped again */
    model_reset();
    shmfd.size = 40 * PGSZ;
    idx = 35; obj.swap_has[idx] = 1; obj.swap_fail[idx] = 1;
    a = NULL;
    CHECK(ps5_ki_shm_map(&fShm, 40 * PGSZ, 0, &a) == 5);
    CHECK(n_qenter == 1 && n_qremove == 2);                                /* the guard, then the 32 pages of the first batch */
    CHECK(n_unwire == 35 && pages_wired(&obj, 0, 35, 0) && obj.pg[35] == NULL);
    check_balanced("pagein-failure second batch");
}

static void test_args(void)
{
    void *a = NULL;
    struct ps5_shmmap_stats st;

    model_reset();
    CHECK(ps5_ki_shm_map(NULL, PGSZ, 0, &a) == 22);
    CHECK(ps5_ki_shm_map(&fPlain, PGSZ, 0, &a) == 22);
    CHECK(ps5_ki_shm_map(&fNoData, PGSZ, 0, &a) == 22);
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0, NULL) == 22);
    CHECK(ps5_ki_shm_map(&fShm, 0, 0, &a) == 22);
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, -(long long)PGSZ, &a) == 22);
    CHECK(ps5_ki_shm_map(&fShm, ~0ul, PGSZ, &a) == 22);                  /* offset + size wraps */
    CHECK(n_lock + wl_calls + n_grab + kva_n == 0 && ring_lines == 0 && a == NULL);
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0x40000, &a) == 22);               /* offset == size */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0x3c000, &a) == 22);           /* [0x3c000, 0x44000) leaves the object */
    CHECK(ps5_ki_shm_map(&fShm, 0x41000, 0, &a) == 22);                  /* beyond the object */
    CHECK(ps5_ki_shm_map(&fShm, 0x8000, 0x3c000, &a) == 22);
    CHECK(a == NULL);
    CHECK(n_grab == 0 && kva_n == 0 && shmfd.kmappings == 0 && idle_ok());   /* nothing taken, the table slot given back */
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0x1000, &a) == 22 && ring_lines == 1);  /* an offset inside a 16 KiB page: refused with a line */
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0x2000 + PGSZ, &a) == 22 && ring_lines == 2);
    ps5_ad_shmmap_stats(&st);
    CHECK(st.refused - S0.refused == 2 && st.live == S0.live);
    shmfd.object = 0;
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0, &a) == 22);
    shmfd.object = (u64)&obj;
    check_balanced("args");

    /* sizes that are not a multiple of 16 KiB map the page they end in; the unmap is exact in bytes */
    model_reset();
    shmfd.size = 0x5001;                                                  /* ftruncate(0x5001): shm_size keeps the byte length */
    CHECK(ps5_ki_shm_map(&fShm, 0x5000, 0, &a) == 0);
    CHECK(last_alloc_size == 3 * PGSZ && page_at(a, 0) != NULL && page_at(a, 1) != NULL && page_at(a, 2) == NULL);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 0x4000) == 22);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 0x5000) == 0);
    CHECK(ps5_ki_shm_map(&fShm, 0x5002, 0, &a) == 22);                   /* one byte past shm_size */
    CHECK(ps5_ki_shm_map(&fShm, 0x1000, 0x4000, &a) == 0);               /* [0x4000, 0x5000): the second object page */
    CHECK(page_at(a, 0) == obj.pg[1]);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 0x1000) == 0);
    check_balanced("sizes");
}

static void test_grab_null(void)
{
    void *a = NULL;

    model_reset();
    grab_null = 1;
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 12 && a == NULL && n_qenter == 0);
    grab_null = 0;
    check_balanced("grab null");
    /* exact fits and the object page index range */
    shmfd.size = 0x8000;
    CHECK(ps5_ki_shm_map(&fShm, 0x8000, 0, &a) == 0);                    /* the whole object */
    CHECK(ps5_ki_shm_unmap(&fShm, a, 0x8000) == 0);
    CHECK(ps5_ki_shm_map(&fShm, 0x4000, 0x4000, &a) == 0);               /* the last page, ending exactly at shm_size */
    CHECK(ps5_ki_shm_unmap(&fShm, a, 0x4000) == 0);
    CHECK(ps5_ki_shm_map(&fShm, 0x4001, 0x4000, &a) == 22);              /* one byte more */
    shmfd.size = 1ull << 47;
    n_grab = 0;
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 1ull << 46, &a) == 22 && n_grab == 0);       /* the page index does not fit the table entry */
    check_balanced("exact fit");
}
/* shm_map that never sleeps: a shortage half way through leaves nothing behind and says "again"; the waiting shm_map is unchanged. */
static void test_nowait(void)
{
    void *a = NULL, *b = NULL;

    model_reset();
    CHECK(ps5_ki_shm_map_nowait(&fShm, 4 * PGSZ, 0, &a) == 0 && a != NULL && n_nowait == 4 && n_slept == 0);
    CHECK(pages_wired(&obj, 0, 4, 1) && idle_ok());
    CHECK(ps5_ki_shm_unmap(&fShm, a, 4 * PGSZ) == 0);
    check_balanced("nowait map");

    model_reset();
    free_pages_left = 2;
    CHECK(ps5_ki_shm_map_nowait(&fShm, 4 * PGSZ, 0, &b) == PS5_SHMMAP_EAGAIN && b == NULL && n_slept == 0 && ring_lines == 0);
    CHECK(n_qenter == 0);
    check_balanced("nowait shortage");
    free_pages_left = -1;                                               /* pages are back: the same window maps */
    CHECK(ps5_ki_shm_map_nowait(&fShm, 4 * PGSZ, 0, &b) == 0 && b != NULL);
    CHECK(ps5_ki_shm_unmap(&fShm, b, 4 * PGSZ) == 0);
    check_balanced("nowait after shortage");

    model_reset();
    kva_fail = 1;
    CHECK(ps5_ki_shm_map_nowait(&fShm, PGSZ, 0, &a) == PS5_SHMMAP_EAGAIN && n_grab == 0 && ring_lines == 0);
    check_balanced("nowait kva");

    model_reset();
    free_pages_left = 0;
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0, &a) == 0 && n_slept == 1 && last_flags == 0);      /* imports: the bridge thread, which may sleep */
    CHECK(ps5_ki_shm_unmap(&fShm, a, PGSZ) == 0);
    check_balanced("waiting map");
}

static void test_kva_failure(void)
{
    void *a = NULL;

    model_reset();
    kva_fail = 1;
    CHECK(ps5_ki_shm_map(&fShm, 3 * PGSZ, 0, &a) == 12);
    CHECK(a == NULL && n_grab == 0 && n_qenter == 0 && ring_lines == 1);
    check_balanced("kva failure");
    kva_fail = 0;
    CHECK(ps5_ki_shm_map(&fShm, 3 * PGSZ, 0, &a) == 0);                  /* the table slot was given back */
    CHECK(ps5_ki_shm_unmap(&fShm, a, 3 * PGSZ) == 0);
    check_balanced("after kva failure");
}

static void test_cfi(void)
{
    void *a = NULL;

    model_reset();
    pagerops.haspage = (u64)m_haspage + 0x100000;                         /* not a member of the table */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && n_grab == 0 && ring_lines == 1);
    check_balanced("cfi haspage out of range");
    pagerops.haspage = (u64)m_haspage + 4;                                /* misaligned: the rotate rejects it */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && n_grab == 0 && ring_lines == 2);
    pagerops.haspage = mocks.cfi_haspage_lo + 14 * 8;                     /* one past the last thunk */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && n_grab == 0 && ring_lines == 3);
    pagerops.haspage = (u64)m_haspage; pagerops.unswapped = (u64)m_unswapped + 0x1000000;
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && n_grab == 0 && ring_lines == 4);
    pagerops.unswapped = mocks.cfi_unswapped_lo + 0x88a * 8;                /* one past the last thunk */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && n_grab == 0 && ring_lines == 5);
    pagerops.unswapped = 0;                                              /* a pager without pageunswapped: skipped */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 0 && n_unswapped == 0 && n_wire == 2);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 2 * PGSZ) == 0);
    pagerops.unswapped = (u64)m_unswapped;
    pager_tab[1] = 0;                                                    /* no ops for the object's type */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 5 && ring_lines == 6);
    pager_tab[1] = (u64)&pagerops;
    check_balanced("cfi");
}

static void test_xunbusy(void)
{
    void *a = NULL;

    model_reset();
    xunbusy_waiters = 1;                                                  /* the exclusive-busy word carries the waiters bit: cmpxchg(2 -> 1) fails */
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 0);
    CHECK(n_xunb == 2 && page_at(a, 0)->busy == 1 && page_at(a, 1)->busy == 1);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 2 * PGSZ) == 0);
    xunbusy_waiters = 0;
    CHECK(ps5_ki_shm_map(&fShm, 2 * PGSZ, 0, &a) == 0 && n_xunb == 2);    /* the fast path: no hard unbusy */
    CHECK(ps5_ki_shm_unmap(&fShm, a, 2 * PGSZ) == 0);
    check_balanced("xunbusy");
}

static void test_lost_page(void)
{
    void *a = NULL;
    struct ps5_shmmap_stats st;

    model_reset();
    CHECK(ps5_ki_shm_map(&fShm, 3 * PGSZ, 0, &a) == 0);
    obj.pg[1] = NULL;                                                     /* cannot happen with a wired page: the unmap still finishes and tells */
    CHECK(ps5_ki_shm_unmap(&fShm, a, 3 * PGSZ) == 0);
    ps5_ad_shmmap_stats(&st);
    CHECK(st.lost_pages - S0.lost_pages == 1 && ring_lines == 1 && kva_live == 0 && shmfd.kmappings == 0 && n_unwire == 2);
}

static void test_table_full(void)
{
    static void *mem[PS5_SHMMAP_MAX + 2];
    void *x = NULL;
    unsigned i;
    struct ps5_shmmap_stats st;

    model_reset();
    for (i = 0; i < PS5_SHMMAP_MAX; i++)
        if (ps5_ki_shm_map(&fShm, PGSZ, 0, &mem[i]) != 0) break;
    CHECK(i == PS5_SHMMAP_MAX);
    CHECK(shmfd.kmappings == (int)PS5_SHMMAP_MAX && obj.pg[0]->wire == PS5_SHMMAP_MAX);
    ps5_ad_shmmap_stats(&st);
    CHECK(st.live - S0.live == PS5_SHMMAP_MAX);
    ring_lines = 0;
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0, &x) == 12 && ring_lines == 1 && x == NULL);
    CHECK(shmfd.kmappings == (int)PS5_SHMMAP_MAX && obj.pg[0]->wire == PS5_SHMMAP_MAX && (unsigned)kva_live == PS5_SHMMAP_MAX && idle_ok());
    CHECK(ps5_ki_shm_unmap(&fShm, mem[17], PGSZ) == 0);                  /* a freed entry is reusable */
    CHECK(ps5_ki_shm_map(&fShm, PGSZ, 0, &x) == 0 && x != NULL);
    mem[17] = x;
    for (i = 0; i < PS5_SHMMAP_MAX; i++)
        CHECK(ps5_ki_shm_unmap(&fShm, mem[i], PGSZ) == 0);
    check_balanced("table full");
}

static void test_kextract(void)
{
    void *a = NULL;
    u64 dmap = 0xffff800000000000ull | (0x1feull << 39);
    int i;

    model_reset();
    kx_calls = 0;
    /* (a) a DMAP address: va - DMAP_BASE */
    CHECK(ps5_ki_pmap_kextract(dmap + 0x1234567000ull) == 0x1234567000ull && kx_last == dmap + 0x1234567000ull);
    CHECK(ps5_ki_pmap_kextract(dmap) == 0);
    /* (b) every 4 KiB piece of a pmap_qenter window: the page's physical address plus the offset inside the 16 KiB page */
    CHECK(ps5_ki_shm_map(&fShm, 3 * PGSZ, 0, &a) == 0);
    for (i = 0; i < 3 * 4; i++) {
        u64 va = (u64)a + (u64)i * 0x1000 + 0x123;
        CHECK(ps5_ki_pmap_kextract(va) == (u64)obj.pg[i / 4]->phys + (u64)(i % 4) * 0x1000 + 0x123);
    }
    /* (c) an address that is not mapped: the page offset only (the page table exists, its entry is 0), never a fault; the guard page likewise */
    CHECK(ps5_ki_pmap_kextract((u64)a - PGSZ) == 0 && ps5_ki_pmap_kextract((u64)a - PGSZ + 0x2345) == 0x2345);
    CHECK(ps5_ki_shm_unmap(&fShm, a, 3 * PGSZ) == 0);
    CHECK(ps5_ki_pmap_kextract((u64)a) == 0 && ps5_ki_pmap_kextract((u64)a + 0x5008) == 0x1008);
    /* a 2 MiB leaf, and an address no page table covers (its entry is read from low physical memory: garbage, not 0) */
    CHECK(ps5_ki_pmap_kextract(KX_LARGE_VA + 0x1fffff) == (KX_LARGE_PA | 0x1fffff));
    CHECK(ps5_ki_pmap_kextract(KX_NOPT_VA + 0x10) == (KX_GARBAGE | 0x10));
    CHECK(kx_calls == 2 + 12 + 2 + 2 + 2);                                /* one raw call per request, nothing else */
    check_balanced("kextract");
}

static void test_bind_install(void)
{
    struct ps5_bases b = { 0x7000000000ull, 0x7000000000ull };
    struct ps5_shmmap_raw r, keep;
    struct lkl_kimports imp;

    ps5_ad_shmmap_raw_get(&keep);
    ps5_ad_shmmap_bind(&b);
    ps5_ad_shmmap_raw_get(&r);
    CHECK((u64)r.rw_wlock == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_RW_WLOCK, &b) && (u64)r.rw_wunlock == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_RW_WUNLOCK, &b));
    CHECK((u64)r.mtx_lock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, &b) && (u64)r.mtx_unlock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, &b));
    CHECK((u64)r.page_lookup == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_LOOKUP, &b) && (u64)r.page_grab == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_GRAB, &b));
    CHECK((u64)r.page_wire == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_WIRE, &b) && (u64)r.page_unwire == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_UNWIRE, &b) && (u64)r.page_free == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_FREE, &b));
    CHECK((u64)r.page_xunbusy == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_XUNBUSY, &b) && (u64)r.page_zero_invalid == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_ZERO_INV, &b) && (u64)r.pager_getpages == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGER_GETPAGES, &b));
    CHECK((u64)r.kva_alloc == ps5_fw_text(PS5_FW_KIMPORTS_KVA_ALLOC, &b) && (u64)r.kva_free == ps5_fw_text(PS5_FW_KIMPORTS_KVA_FREE, &b));
    CHECK((u64)r.qenter == ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QENTER, &b) && (u64)r.qremove == ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QREMOVE, &b) && (u64)r.pmap_kextract == ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PMAP_KEXTRACT, &b));
    CHECK(r.pager_ops == ps5_fw_text(PS5_FW_PS5_DATA_SHMMAP_DATA_PAGER_OPS, &b) && r.page_locks == ps5_fw_text(PS5_FW_SYMBOL_PA_LOCK, &b));
    CHECK(r.cfi_haspage_lo == ps5_fw_text(PS5_FW_PS5_CFI_TABLE_SHMMAP_CFI_HASPAGE, &b) && r.cfi_haspage_n == ps5_fw(PS5_FW_PS5_CONST_SHMMAP_CFI_HASPAGE_N));
    CHECK(r.cfi_unswapped_lo == ps5_fw_text(PS5_FW_PS5_CFI_TABLE_SHMMAP_CFI_UNSWAPPED, &b) && r.cfi_unswapped_n == ps5_fw(PS5_FW_PS5_CONST_SHMMAP_CFI_UNSWAPPED_N));
    ps5_ad_shmmap_bind_raw(&keep);
    memset(&imp, 0, sizeof(imp));
    ps5_ad_shmmap_install(&imp);
    CHECK(*(u64 *)&imp.shm_map == (u64)ps5_ki_shm_map && *(u64 *)&imp.shm_unmap == (u64)ps5_ki_shm_unmap);
    CHECK(imp.shm_create == NULL && imp.kq_op == NULL && imp.shm_file_info == NULL);
    CHECK(*(u64 *)&imp.pmap_kextract == (u64)ps5_ki_pmap_kextract);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    bind_golden_table(argv[1]);
    mocks.rw_wlock = m_rwlock; mocks.rw_wunlock = m_rwunlock;
    mocks.mtx_lock = m_mtx_lock; mocks.mtx_unlock = m_mtx_unlock;
    mocks.page_lookup = m_lookup; mocks.page_grab = m_grab; mocks.page_wire = m_wire; mocks.page_unwire = m_unwire; mocks.page_free = m_free;
    mocks.page_xunbusy = m_xunbusy; mocks.page_zero_invalid = m_zeroinv; mocks.pager_getpages = m_getpages;
    mocks.kva_alloc = m_kva_alloc; mocks.kva_free = m_kva_free; mocks.qenter = m_qenter; mocks.qremove = m_qremove; mocks.pmap_kextract = m_kextract;
    mocks.pager_ops = (u64)pager_tab; mocks.page_locks = (u64)lockarr;
    mocks.cfi_haspage_n = 14; mocks.cfi_unswapped_n = 0x88a;
    model_reset();
    ps5_ad_shmmap_bind_raw(&mocks);
    test_basic();
    test_pager();
    test_pagein_failure();
    test_args();
    test_grab_null();
    test_nowait();
    test_kva_failure();
    test_cfi();
    test_xunbusy();
    test_lost_page();
    test_table_full();
    test_kextract();
    ps5_ad_shmmap_bind_raw(&mocks);
    test_bind_install();
    printf("%d checks, %d failures, %d violations\n", checks, failures, viol);
    return failures != 0 || viol != 0;
}
