/*
 * core_mm_host.c - user-space unit test of core/mm/mm_proj.c with MOCKED kernel
 * imports (pmap_enter/remove/protect, vmspace refs) on top of the shared host
 * mock (core_host_mock.h) and the real core/host layer.
 *
 * Covers: projector (vmproj) attach/release/destroy lifecycle, the Linux-side
 * fan-out as Linux performs it (MAP only on the faulting opaque, UNMAP/PROTECT
 * on every opaque), write mappings only when Linux sent WRITE, frame lookup in
 * lkl_ram_frame, resident counts, and a release racing a revoke.
 * Build/run: python3 tests/core_mm_host.py
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_mm.h"
#include "lkl_mm_counter.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static void __attribute__((unused)) sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static _Thread_local int mock_counter_cpu = -1;
int lkl_mm_counter_cpu(void) { return mock_counter_cpu; }

#include "core_host_mock.h"

#ifdef MOCK_PS5
/* PS5 build (docs/PS5_PORT_PLAN.md 5.5): the real core/target/ps5 projector (mm_proj_target.inc, mm_pte.c, ps5_mm_adapt.c) over a scripted model of the Sony 10.60 user pmap. */
#include "core_mm_ps5_host.inc"
#else
/* ---- mock pmap / vmspace ------------------------------------------------------ */

#define MAX_ENT 1024
struct mpmap_stats { long resident_count, wired_count; };
struct mpmap {
    struct mpmap_stats stats;           /* offset 0: pm_stats.resident_count, like struct pmap's pm_stats */
    pthread_mutex_t mu;
    struct { unsigned long long va; void *page; unsigned prot; int used, accessed; } e[MAX_ENT];
    int busy;                           /* test: the pmap lock is held elsewhere (the young thunk only tries it) */
};
struct mvm {
    long refs;
    int freed;
    char pad[24];
    struct mpmap pmap;
};
struct mproc { struct mvm *vm; };

static long bad_access, enter_calls, enter_flags_bad;
static unsigned long long last_enter_va;
static unsigned last_enter_prot, last_enter_flags;
static void *last_enter_page;

static void *mock_vmspace_acquire_ref(void *p)
{
    struct mproc *pr = p;
    struct mvm *vm = pr->vm;

    if (!vm)
        return NULL;
    __atomic_add_fetch(&vm->refs, 1, __ATOMIC_SEQ_CST);
    return vm;
}
static void mock_vmspace_free(void *p)
{
    struct mvm *vm = p;

    if (__atomic_sub_fetch(&vm->refs, 1, __ATOMIC_SEQ_CST) == 0)
        vm->freed = 1;
}
static int pmap_live(struct mpmap *pm)
{
    struct mvm *vm = (struct mvm *)((char *)pm - offsetof(struct mvm, pmap));

    if (vm->freed || __atomic_load_n(&vm->refs, __ATOMIC_SEQ_CST) <= 0) {
        __atomic_add_fetch(&bad_access, 1, __ATOMIC_SEQ_CST);     /* pmap used after the last ref went */
        return 0;
    }
    return 1;
}
static int enter_fail_next;                    /* test: the next pmap_enter fails (host memory exhausted) */
static int enter_shortage_next;                /* test: the next pmap_enter returns KERN_RESOURCE_SHORTAGE (NOSLEEP: no page for a page-table page) */
static int mock_pmap_enter(void *pmap, unsigned long long va, void *m, unsigned char prot, unsigned flags, unsigned char psind)
{
    struct mpmap *pm = pmap;
    int i, slot = -1;

    (void)psind;
    if (!pmap_live(pm))
        return 5;
    if (__atomic_load_n(&enter_shortage_next, __ATOMIC_SEQ_CST) &&
        __atomic_exchange_n(&enter_shortage_next, 0, __ATOMIC_SEQ_CST))
        return 6;                                               /* KERN_RESOURCE_SHORTAGE */
    if (__atomic_load_n(&enter_fail_next, __ATOMIC_SEQ_CST) &&
        __atomic_exchange_n(&enter_fail_next, 0, __ATOMIC_SEQ_CST))
        return 12;                                              /* pmap_enter(PMAP_ENTER_NOSLEEP-less) cannot allocate a page-table page */
    __atomic_add_fetch(&enter_calls, 1, __ATOMIC_SEQ_CST);
    last_enter_va = va; last_enter_prot = prot; last_enter_flags = flags; last_enter_page = m;
    if (flags != (prot | 0x100u))                               /* access bits | PMAP_ENTER_NOSLEEP: the core never sleeps for a page under the lease */
        __atomic_add_fetch(&enter_flags_bad, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&pm->mu);
    for (i = 0; i < MAX_ENT; i++) {
        if (pm->e[i].used && pm->e[i].va == va) { slot = i; break; }
        if (!pm->e[i].used && slot < 0) slot = i;
    }
    if (slot < 0) abort();
    if (!pm->e[slot].used) {
        pm->e[slot].used = 1;
        pm->stats.resident_count++;
    }
    pm->e[slot].va = va; pm->e[slot].page = m; pm->e[slot].prot = prot;
    pm->e[slot].accessed = 1;                                   /* FreeBSD's pmap_enter sets PG_A */
    pthread_mutex_unlock(&pm->mu);
    return 0;
}
/* The loader's accessed-bit thunk (lkl_kimports.h pmap_young): try-lock, clear every accessed bit of [sva, eva), 1 when one was set or the lock was busy. */
static long young_calls;
static int mock_pmap_young(void *pmap, unsigned long long sva, unsigned long long eva)
{
    struct mpmap *pm = pmap;
    int i, young = 0;

    __atomic_add_fetch(&young_calls, 1, __ATOMIC_SEQ_CST);
    if (!pmap_live(pm))
        return 0;
    if (pm->busy || pthread_mutex_trylock(&pm->mu) != 0)
        return 1;
    for (i = 0; i < MAX_ENT; i++)
        if (pm->e[i].used && pm->e[i].va >= sva && pm->e[i].va < eva && pm->e[i].accessed) {
            pm->e[i].accessed = 0;
            young = 1;
        }
    pthread_mutex_unlock(&pm->mu);
    return young;
}
static void pmap_touch(struct mvm *vm, unsigned long long va)       /* the program's CPU access sets the native accessed bit */
{
    int i;

    pthread_mutex_lock(&vm->pmap.mu);
    for (i = 0; i < MAX_ENT; i++)
        if (vm->pmap.e[i].used && vm->pmap.e[i].va == va)
            vm->pmap.e[i].accessed = 1;
    pthread_mutex_unlock(&vm->pmap.mu);
}
static void mock_pmap_remove(void *pmap, unsigned long long sva, unsigned long long eva)
{
    struct mpmap *pm = pmap;
    int i;

    if (!pmap_live(pm))
        return;
    pthread_mutex_lock(&pm->mu);
    for (i = 0; i < MAX_ENT; i++)
        if (pm->e[i].used && pm->e[i].va >= sva && pm->e[i].va < eva) {
            pm->e[i].used = 0;
            pm->stats.resident_count--;
        }
    pthread_mutex_unlock(&pm->mu);
}
static long remove_rounds;
static void mock_pmap_remove_ranges(void *pmap, const struct lkl_pmap_range *range, unsigned int count)
{
    CHECK(count > 0 && count <= LKL_PMAP_RANGES);
    __atomic_add_fetch(&remove_rounds, 1, __ATOMIC_SEQ_CST);
    while (count--)
        mock_pmap_remove(pmap, range[count].start, range[count].end);
}
static void mock_pmap_protect(void *pmap, unsigned long long sva, unsigned long long eva, unsigned char prot)
{
    struct mpmap *pm = pmap;
    int i;

    if (!pmap_live(pm))
        return;
    pthread_mutex_lock(&pm->mu);
    for (i = 0; i < MAX_ENT; i++)
        if (pm->e[i].used && pm->e[i].va >= sva && pm->e[i].va < eva)
            pm->e[i].prot &= prot;       /* downgrade only, never broadens */
    pthread_mutex_unlock(&pm->mu);
}
static int pmap_find(struct mvm *vm, unsigned long long va, unsigned *prot, void **page)
{
    int i, found = 0;

    pthread_mutex_lock(&vm->pmap.mu);
    for (i = 0; i < MAX_ENT; i++)
        if (vm->pmap.e[i].used && vm->pmap.e[i].va == va) {
            found = 1;
            if (prot) *prot = vm->pmap.e[i].prot;
            if (page) *page = vm->pmap.e[i].page;
        }
    pthread_mutex_unlock(&vm->pmap.mu);
    return found;
}

static const void *registered_ops;
int lkl_ext_user_register_projection_ops(const void *ops) { registered_ops = ops; return 0; }

/* ---- Linux-side behaviour we model: per-mm projector list, fan-out ------------- */

struct mm_model {
    unsigned long long id;
    struct lkl_vmproj *vp[8];
    int n;
    pthread_mutex_t projection_lock;     /* Linux serializes project/release per mm with this */
};
static int mm_attach(struct mm_model *mm, struct lkl_vmproj *vp, int pid)
{
    unsigned long long granule = 0;
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.attach(vp, mm->id, pid, pid, &granule);
    if (e == 0) {
        CHECK(granule == 4096);
        mm->vp[mm->n++] = vp;
    }
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_revoke(struct mm_model *mm, unsigned kind, unsigned long long va, unsigned long long len, unsigned prot)
{
    struct lkl_mm_projection o = { .kind = kind, .prot = prot, .address = va, .length = len, .mm_id = mm->id };
    int i, e = 0;

    pthread_mutex_lock(&mm->projection_lock);
    for (i = 0; i < mm->n && e == 0; i++)
        e = lkl_mm_ops.project(mm->vp[i], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_map(struct mm_model *mm, int target, unsigned long long va, unsigned long long off, unsigned prot)
{
    struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_MAP, .prot = prot, .address = va, .length = 4096,
                                   .physical_offset = off, .mm_id = mm->id };
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.project(mm->vp[target], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_release_all(struct mm_model *mm)
{
    int i, e = 0;

    pthread_mutex_lock(&mm->projection_lock);
    for (i = 0; i < mm->n; i++)
        e |= lkl_mm_ops.release(mm->vp[i], mm->id);
    mm->n = 0;
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}

#define VA(n) (0x400000ull + (unsigned long long)(n) * 4096)
#define RAM   (64ul * 1024)              /* 16 frames */

static struct mvm *new_vm(void)
{
    struct mvm *vm = calloc(1, sizeof(*vm));

    vm->refs = 1;                        /* the process's own reference */
    pthread_mutex_init(&vm->pmap.mu, NULL);
    return vm;
}

static void test_lifecycle_and_fanout(void)
{
    struct mproc pr[3];
    struct mvm *vm[3];
    struct lkl_vmproj *vp[3];
    struct mm_model mm = { .id = 7, .projection_lock = PTHREAD_MUTEX_INITIALIZER };
    struct lkl_mm_stats s;
    unsigned prot;
    void *page;
    int i;

    for (i = 0; i < 3; i++) {
        vm[i] = new_vm();
        pr[i].vm = vm[i];
        vp[i] = lkl_mm_vmproj_create(&pr[i]);
        CHECK(vp[i] != NULL);
        CHECK(lkl_mm_vmproj_state(vp[i]) == 0);
    }
    CHECK(lkl_mm_vmproj_create(NULL) == NULL);
    lkl_mm_stats(&s);
    CHECK(s.vmproj_live == 3 && s.attached == 0);
    /* not attached yet: project is refused, resident reads 0 */
    {
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_UNMAP, .address = VA(0), .length = 4096, .mm_id = 7 };

        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == -22);
    }
    CHECK(lkl_mm_vmproj_resident(vp[0]) == 0);
    for (i = 0; i < 3; i++)
        CHECK(mm_attach(&mm, vp[i], 100 + i) == 0);
    CHECK(mm_attach(&mm, vp[0], 100) == -16);               /* already attached */
    for (i = 0; i < 3; i++)
        CHECK(vm[i]->refs == 2);                            /* attach took a reference */
    lkl_mm_stats(&s);
    CHECK(s.attached == 3 && s.attaches == 3);
    CHECK(lkl_mm_vmproj_state(vp[1]) == 1 && lkl_mm_vmproj_mm_id(vp[1]) == 7);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == LKL_EBUSY);       /* still attached */

    /* MAP goes to the faulting vmspace only; the frame comes from lkl_ram_frame[offset>>12] */
    CHECK(mm_map(&mm, 0, VA(3), 5 * 4096, LKL_MM_PROT_READ) == 0);
    CHECK(last_enter_page == lkl_ram_frame[5].page && last_enter_va == VA(3));
    CHECK(pmap_find(vm[0], VA(3), &prot, &page) && prot == LKL_MM_PROT_READ && page == lkl_ram_frame[5].page);
    CHECK(!pmap_find(vm[1], VA(3), NULL, NULL) && !pmap_find(vm[2], VA(3), NULL, NULL));
    CHECK(lkl_mm_vmproj_resident(vp[0]) == 1 && lkl_mm_vmproj_resident(vp[1]) == 0);
    CHECK(mm_map(&mm, 2, VA(3), 5 * 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);
    CHECK(mm_map(&mm, 1, VA(4), 6 * 4096, LKL_MM_PROT_READ | LKL_MM_PROT_EXEC) == 0);
    CHECK(lkl_mm_vmproj_resident(vp[2]) == 1 && lkl_mm_vmproj_resident(vp[1]) == 1);
    CHECK(enter_flags_bad == 0);                            /* pmap_enter flags == access bits | NOSLEEP, nothing else */

    /* write mappings exist only because Linux sent WRITE; read installs stay read-only */
    CHECK(pmap_find(vm[2], VA(3), &prot, NULL) && prot == (LKL_MM_PROT_READ | LKL_MM_PROT_WRITE));
    CHECK(pmap_find(vm[0], VA(3), &prot, NULL) && !(prot & LKL_MM_PROT_WRITE));
    lkl_mm_stats(&s);
    CHECK(s.map_rw == 1 && s.map_ro == 2);

    /* upgrade by a later MAP on the same VA (write fault on a now-dirty PTE) replaces the entry */
    CHECK(mm_map(&mm, 0, VA(3), 5 * 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);
    CHECK(pmap_find(vm[0], VA(3), &prot, NULL) && (prot & LKL_MM_PROT_WRITE));
    CHECK(lkl_mm_vmproj_resident(vp[0]) == 1);              /* replaced, not duplicated */

    /* PROTECT fans out to every projector and never broadens */
    CHECK(mm_revoke(&mm, LKL_MM_PROJECT_PROTECT, VA(3), 4096, LKL_MM_PROT_READ) == 0);
    CHECK(pmap_find(vm[0], VA(3), &prot, NULL) && prot == LKL_MM_PROT_READ);
    CHECK(pmap_find(vm[2], VA(3), &prot, NULL) && prot == LKL_MM_PROT_READ);
    CHECK(mm_revoke(&mm, LKL_MM_PROJECT_PROTECT, VA(3), 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);
    CHECK(pmap_find(vm[0], VA(3), &prot, NULL) && prot == LKL_MM_PROT_READ);     /* no upgrade */
    CHECK(mm_revoke(&mm, LKL_MM_PROJECT_PROTECT, VA(4), 4096, 0) == 0);          /* nothing remains: removed */
    CHECK(!pmap_find(vm[1], VA(4), NULL, NULL));

    /* UNMAP fans out to all */
    CHECK(mm_map(&mm, 1, VA(3), 5 * 4096, LKL_MM_PROT_READ) == 0);
    CHECK(pmap_find(vm[0], VA(3), NULL, NULL) && pmap_find(vm[1], VA(3), NULL, NULL) && pmap_find(vm[2], VA(3), NULL, NULL));
    CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(0), 16 * 4096, 0) == 0);
    for (i = 0; i < 3; i++)
        CHECK(!pmap_find(vm[i], VA(3), NULL, NULL) && lkl_mm_vmproj_resident(vp[i]) == 0);
    {
        lkl_u64 seq = 4;
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_MAP,
            .address = VA(12), .length = 4096, .physical_offset = 12 * 4096,
            .prot = LKL_MM_PROT_READ, .mm_id = 7 };
        long before = enter_calls;

        CHECK(lkl_mm_ops.project_checked(vp[0], &o, 1, &seq, 3) == -116);
        CHECK(enter_calls == before && !pmap_find(vm[0], VA(12), NULL, NULL));
        CHECK(lkl_mm_ops.project_checked(vp[0], &o, 1, &seq, 4) == 0);
        CHECK(pmap_find(vm[0], VA(12), NULL, NULL));
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(12), 4096, 0) == 0);
        CHECK(!pmap_find(vm[0], VA(12), NULL, NULL));
    }

    /* the UNMAPs of one call are removed in one round, all of them before it returns; a MAP behind an UNMAP of its address stays */
    {
        struct lkl_mm_projection o[LKL_PMAP_RANGES + 2] = {{ 0 }};
        long before;
        unsigned n;

        for (n = 12; n < 15; n++)
            CHECK(mm_map(&mm, 0, VA(n), n * 4096, LKL_MM_PROT_READ) == 0);
        for (n = 0; n < LKL_PMAP_RANGES + 2; n++)
            o[n] = (struct lkl_mm_projection){ .kind = LKL_MM_PROJECT_UNMAP, .address = VA(2 * n), .length = 4096, .mm_id = 7 };
        o[1].address = VA(13);
        before = remove_rounds;
        CHECK(lkl_mm_ops.project(vp[0], o, 3) == 0 && remove_rounds == before + 1);
        CHECK(!pmap_find(vm[0], VA(13), NULL, NULL) && pmap_find(vm[0], VA(12), NULL, NULL) && pmap_find(vm[0], VA(14), NULL, NULL));
        CHECK(lkl_mm_ops.project(vp[0], o, LKL_PMAP_RANGES + 2) == 0 && remove_rounds == before + 3);
        CHECK(!pmap_find(vm[0], VA(12), NULL, NULL) && !pmap_find(vm[0], VA(14), NULL, NULL));
        o[2] = (struct lkl_mm_projection){ .kind = LKL_MM_PROJECT_MAP, .address = VA(13), .length = 4096, .physical_offset = 9 * 4096, .prot = LKL_MM_PROT_READ, .mm_id = 7 };
        CHECK(lkl_mm_ops.project(vp[0], o, 3) == 0);
        CHECK(pmap_find(vm[0], VA(13), NULL, &page) && page == lkl_ram_frame[9].page);
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(13), 4096, 0) == 0);
    }

    /* validation: every rejection happens before any pmap call */
    {
        long before = enter_calls;

        CHECK(mm_map(&mm, 0, VA(1), 4096 * 16, LKL_MM_PROT_READ) == -34);              /* beyond RAM */
        CHECK(mm_map(&mm, 0, VA(1), 100, LKL_MM_PROT_READ) == -22);                    /* unaligned frame */
        CHECK(mm_map(&mm, 0, VA(1) + 1, 0, LKL_MM_PROT_READ) == -22);                  /* unaligned VA */
        CHECK(mm_map(&mm, 0, VA(1), 0, LKL_MM_PROT_WRITE) == -22);                     /* write-only */
        CHECK(mm_map(&mm, 0, VA(1), 0, 0) == -22);
        CHECK(mm_map(&mm, 0, VA(1), 0, 8) == -22);
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_PARK, VA(1), 4096, 0) == -22);
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(1), 0, 0) == -22);
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(1), 100, 0) == -22);
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, 0xffffffffffff0000ull, 0x20000, 0) == -22);   /* wraps */
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, 1ull << 47, 4096, 0) == -22);                  /* kernel half */
        CHECK(enter_calls == before);
        mm.id = 8;                                                                      /* stale mm identity */
        CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(1), 4096, 0) == -22);
        mm.id = 7;
    }

    /* release: synchronously revokes every mapping, is terminal and idempotent */
    CHECK(mm_map(&mm, 0, VA(2), 2 * 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);
    CHECK(pmap_find(vm[0], VA(2), NULL, NULL));
    {
        lkl_u64 bogus = 0;
        struct lkl_vmproj *first = mm.vp[0];

        CHECK(lkl_mm_ops.release(first, 99) == -22);                    /* wrong mm identity */
        CHECK(lkl_mm_vmproj_state(first) == 1);
        CHECK(mm_release_all(&mm) == 0);
        (void)bogus;
    }
    for (i = 0; i < 3; i++) {
        CHECK(vm[i]->refs == 2 && !vm[i]->freed);                       /* destroy drops the projector's reference */
        CHECK(vm[i]->pmap.stats.resident_count == 0);
        CHECK(lkl_mm_vmproj_state(vp[i]) == 2);
    }
    CHECK(lkl_mm_ops.release(vp[0], 7) == 0);                           /* idempotent */
    CHECK(vm[0]->refs == 2);
    {
        unsigned long long g;
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_UNMAP, .address = VA(2), .length = 4096, .mm_id = 7 };
        long before;

        CHECK(lkl_mm_ops.attach(vp[0], 9, 1, 1, &g) == -108);           /* released is terminal */
        before = bad_access;
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0);                   /* stale revoke: no-op */
        o.kind = LKL_MM_PROJECT_MAP; o.prot = LKL_MM_PROT_READ; o.length = 4096;
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == -19);                 /* stale MAP: ENODEV */
        CHECK(bad_access == before);
    }
    lkl_mm_stats(&s);
    CHECK(s.attached == 0 && s.releases == 3 && s.stale_ops >= 2 && s.errors > 10);
    for (i = 0; i < 3; i++) {
        CHECK(lkl_mm_vmproj_destroy(vp[i]) == 0);
        CHECK(vm[i]->refs == 1 && !vm[i]->freed);
        free(vm[i]);
    }
    lkl_mm_stats(&s);
    CHECK(s.vmproj_live == 0);
    {
        struct mproc dead = { NULL };
        struct lkl_vmproj *v = lkl_mm_vmproj_create(&dead);
        unsigned long long g;

        CHECK(lkl_mm_ops.attach(v, 1, 1, 1, &g) == -3);                 /* no vmspace: ESRCH */
        CHECK(lkl_mm_ops.attach(v, 0, 1, 1, &g) == -22);                /* mm identity 0 invalid */
        CHECK(lkl_mm_vmproj_destroy(v) == 0);
    }
}

/* --- release racing a revoke --- */
struct race_ctx {
    struct mm_model *mm;
    long maps_ok, maps_nodev, bad;
    int stop;
};
static void *race_projector(void *p)
{
    struct race_ctx *c = p;
    int i;

    for (i = 0; !__atomic_load_n(&c->stop, __ATOMIC_SEQ_CST); i++) {
        struct lkl_mm_projection o[2] = {
            { .kind = LKL_MM_PROJECT_MAP, .prot = LKL_MM_PROT_READ | LKL_MM_PROT_WRITE, .address = VA(i % 16),
              .length = 4096, .physical_offset = (unsigned long long)(i % 16) * 4096, .mm_id = c->mm->id },
            { .kind = LKL_MM_PROJECT_UNMAP, .address = VA((i + 8) % 16), .length = 4096, .mm_id = c->mm->id },
        };
        int e = lkl_mm_ops.project(c->mm->vp[0], &o[0], 2);

        if (e == 0)
            c->maps_ok++;
        else if (e == -19)
            c->maps_nodev++;
        else
            c->bad++;
        if (e == -19)
            break;                          /* released under us */
    }
    return NULL;
}
static void *race_releaser(void *p)
{
    struct race_ctx *c = p;

    usleep(200 + (unsigned)(now_ns() % 700));
    CHECK(lkl_mm_ops.release(c->mm->vp[0], c->mm->id) == 0);
    return NULL;
}
static void test_release_race(void)
{
    int round;
    long total_ok = 0, total_nodev = 0;

    for (round = 0; round < 60; round++) {
        struct mproc pr;
        struct mvm *vm = new_vm();
        struct mm_model mm = { .id = 100 + round, .projection_lock = PTHREAD_MUTEX_INITIALIZER };
        struct lkl_vmproj *vp;
        struct race_ctx c = { .mm = &mm };
        pthread_t a, b;
        long ba = bad_access;
        unsigned long long g;

        pr.vm = vm;
        vp = lkl_mm_vmproj_create(&pr);
        mm.vp[0] = vp;
        mm.n = 1;
        CHECK(lkl_mm_ops.attach(vp, mm.id, 1, 1, &g) == 0);
        pthread_create(&a, NULL, race_projector, &c);
        pthread_create(&b, NULL, race_releaser, &c);
        pthread_join(b, NULL);
        __atomic_store_n(&c.stop, 1, __ATOMIC_SEQ_CST);
        pthread_join(a, NULL);
        CHECK(c.bad == 0);
        CHECK(bad_access == ba);                       /* no pmap call after mappings were released */
        CHECK(vm->refs == 2 && !vm->freed);
        CHECK(vm->pmap.stats.resident_count == 0);     /* release cleaned up whatever the projector installed */
        CHECK(lkl_mm_vmproj_state(vp) == 2);
        CHECK(lkl_mm_vmproj_destroy(vp) == 0);
        CHECK(vm->refs == 1 && !vm->freed);
        total_ok += c.maps_ok;
        total_nodev += c.maps_nodev;
        free(vm);
    }
    CHECK(total_ok > 0);                               /* the projector really ran before the release */
    (void)total_nodev;
}

/* A MAP whose pmap_enter returns KERN_RESOURCE_SHORTAGE (PMAP_ENTER_NOSLEEP: the host has no page for a page-table page) returns -EAGAIN, counts nothing as installed, leaves the
 * projection usable, opens the backoff window (a thread about to fault naps OUTSIDE the lease for it) and the retry succeeds. */
static void test_map_shortage(void)
{
    struct mproc pr;
    struct mvm *vm = new_vm();
    struct mm_model mm = { .id = 301, .projection_lock = PTHREAD_MUTEX_INITIALIZER };
    struct lkl_vmproj *vp;
    struct lkl_mm_stats s0, s1;
    unsigned long long g;
    unsigned naps;

    pr.vm = vm;
    vp = lkl_mm_vmproj_create(&pr);
    CHECK(vp != NULL);
    mm.vp[0] = vp;
    mm.n = 1;
    CHECK(lkl_mm_ops.attach(vp, mm.id, 1, 1, &g) == 0);
    CHECK(lkl_mm_shortage_backoff() == 0);                   /* no shortage seen yet: no nap */
    lkl_mm_stats(&s0);
    __atomic_store_n(&enter_shortage_next, 1, __ATOMIC_SEQ_CST);
    CHECK(mm_map(&mm, 0, VA(1), 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == -11);      /* -EAGAIN, exactly */
    lkl_mm_stats(&s1);
    CHECK(s1.map_shortage == s0.map_shortage + 1 && s1.map_rw == s0.map_rw && vm->pmap.stats.resident_count == 0);
    naps = lkl_mm_shortage_backoff();                        /* the window is open: the faulting thread naps (5 ms each) until it closes */
    CHECK(naps >= 1 && naps <= 16);
    CHECK(lkl_mm_shortage_backoff() == 0);                   /* closed again */
    lkl_mm_stats(&s1);
    CHECK(s1.map_backoff_naps >= naps);
    CHECK(mm_map(&mm, 0, VA(1), 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);        /* the retry installs it */
    CHECK(vm->pmap.stats.resident_count == 1);
}

/* A MAP whose pmap_enter fails for lack of memory returns -ENOMEM and nothing else: the projection stays attached and usable, installs and counts
 * nothing for the failed page, leaves any earlier mapping alone, and the retry succeeds.  The Linux side (mm_kernel_fault.inc) turns exactly this
 * -ENOMEM into SIGBUS for the faulting task instead of a core panic. */
static void test_map_enomem(void)
{
    struct mproc pr;
    struct mvm *vm = new_vm();
    struct mm_model mm = { .id = 300, .projection_lock = PTHREAD_MUTEX_INITIALIZER };
    struct lkl_vmproj *vp;
    struct lkl_mm_stats s0, s1;
    unsigned long long g;
    long ec;

    pr.vm = vm;
    vp = lkl_mm_vmproj_create(&pr);
    CHECK(vp != NULL);
    mm.vp[0] = vp;
    mm.n = 1;
    CHECK(lkl_mm_ops.attach(vp, mm.id, 1, 1, &g) == 0);
    CHECK(mm_map(&mm, 0, VA(0), 0, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);
    CHECK(vm->pmap.stats.resident_count == 1);
    lkl_mm_stats(&s0);
    ec = enter_calls;
    __atomic_store_n(&enter_fail_next, 1, __ATOMIC_SEQ_CST);
    CHECK(mm_map(&mm, 0, VA(1), 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == -12);     /* -ENOMEM, exactly */
    lkl_mm_stats(&s1);
    CHECK(s1.map_rw == s0.map_rw && s1.map_ro == s0.map_ro);       /* a failed MAP is not counted as installed */
    CHECK(vm->pmap.stats.resident_count == 1);                    /* the earlier page is untouched, the failed one is absent */
    CHECK(enter_calls == ec);
    CHECK(lkl_mm_vmproj_state(vp) == 1);                          /* still attached: no teardown, no DEAD-like state */
    CHECK(mm_map(&mm, 0, VA(1), 4096, LKL_MM_PROT_READ | LKL_MM_PROT_WRITE) == 0);       /* the retry installs it */
    CHECK(vm->pmap.stats.resident_count == 2);
    CHECK(mm_revoke(&mm, LKL_MM_PROJECT_UNMAP, VA(0), 2 * 4096, 0) == 0);   /* revocation is unaffected and complete */
    CHECK(vm->pmap.stats.resident_count == 0);
    CHECK(mm_release_all(&mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp) == 0);
    free(vm);
}

/* The kernel's fault-service protection rule (kernel/arch/lkl/kernel/ext_user/mm_prot.h, the code lkl_kernel_lookup runs) against the native side's MAP rule
 * (one_op: READ required): every prot the kernel can ask to MAP must be accepted by the core.  A PROT_WRITE-only VMA used to yield WRITE without READ,
 * the core answered -EINVAL and the kernel panicked the core. */
#include <stdbool.h>
typedef uint32_t u32;
#define LKL_EXT_USER_PROT_READ LKL_MM_PROT_READ
#define LKL_EXT_USER_PROT_WRITE LKL_MM_PROT_WRITE
#define LKL_EXT_USER_PROT_EXEC LKL_MM_PROT_EXEC
#include "../kernel/arch/lkl/kernel/ext_user/mm_prot.h"

static void test_fault_prot(void)
{
    unsigned vma, pte, wf;
    int checked = 0;

    for (vma = 0; vma < 8; vma++)                         /* R=1 W=2 X=4 as VM_READ/VM_WRITE/VM_EXEC */
        for (pte = 1; pte < 8; pte++) {                   /* present PTEs always grant READ on x86; model every grant mix anyway */
            for (wf = 0; wf < 2; wf++) {
                u32 prot = lkl_kernel_fault_prot(pte, vma & 1, vma & 2, vma & 4, wf);

                if (prot == 0)
                    continue;
                /* what the kernel would MAP must satisfy the core, and never exceed the VMA */
                CHECK((pte & LKL_MM_PROT_READ) ? (prot & LKL_MM_PROT_READ) != 0 : 1);
                CHECK((prot & LKL_MM_PROT_WRITE) == 0 || ((vma & 2) && wf));
                CHECK((prot & LKL_MM_PROT_EXEC) == 0 || (vma & 4));
                checked++;
            }
        }
    CHECK(checked > 0);
    /* the cases that mattered: */
    CHECK(lkl_kernel_fault_prot(7, 0, 1, 0, 1) == (LKL_MM_PROT_READ | LKL_MM_PROT_WRITE));      /* PROT_WRITE-only VMA, write fault: R+W, not W */
    CHECK(lkl_kernel_fault_prot(7, 0, 1, 0, 0) == LKL_MM_PROT_READ);                            /* read fault on it: allowed on x86, maps R */
    CHECK(lkl_kernel_fault_prot(7, 0, 0, 1, 0) == (LKL_MM_PROT_READ | LKL_MM_PROT_EXEC));       /* exec-only VMA: readable on x86 */
    CHECK(lkl_kernel_fault_prot(7, 0, 0, 0, 1) == 0);                                           /* PROT_NONE: nothing */
    CHECK(lkl_kernel_fault_prot(7, 1, 0, 0, 1) == LKL_MM_PROT_READ);                            /* read-only VMA, write fault: no write */
    CHECK(lkl_kernel_fault_prot(3, 1, 1, 0, 1) == (LKL_MM_PROT_READ | LKL_MM_PROT_WRITE));
}

/* Accessed bit on the FreeBSD targets (memory-design 3.6.1): young reads and clears the native bit of ONE projector, only while it is attached to that mm; Linux asks
 * every projector of a shared mm (two vmspaces here). */
static void test_young(void)
{
    struct mproc pr[2];
    struct mvm *vm[2];
    struct lkl_vmproj *vp[2];
    struct mm_model mm = { .id = 9, .projection_lock = PTHREAD_MUTEX_INITIALIZER };
    int i;

    for (i = 0; i < 2; i++) {
        vm[i] = new_vm();
        pr[i].vm = vm[i];
        vp[i] = lkl_mm_vmproj_create(&pr[i]);
    }
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(0), 4096) == 0);                       /* not attached: nothing to read, and nothing touched */
    for (i = 0; i < 2; i++)
        CHECK(mm_attach(&mm, vp[i], 300 + i) == 0);
    CHECK(mm_map(&mm, 0, VA(1), 1 * 4096, LKL_MM_PROT_READ) == 0);
    CHECK(mm_map(&mm, 1, VA(1), 1 * 4096, LKL_MM_PROT_READ) == 0);
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(1), 4096) == 1);                       /* installed accessed */
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(1), 4096) == 0);                       /* cleared by the first read */
    CHECK(lkl_mm_ops.young(vp[1], 9, VA(1), 4096) == 1);                       /* the other vmspace has its own bit */
    pmap_touch(vm[1], VA(1));
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(1), 4096) == 0 && lkl_mm_ops.young(vp[1], 9, VA(1), 4096) == 1);
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(0), 16 * 4096) == 0);                  /* a range: nothing left */
    pmap_touch(vm[0], VA(1));
    CHECK(lkl_mm_ops.young(vp[0], 10, VA(1), 4096) == 0);                      /* another mm's id: not this projection */
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(0), 16 * 4096) == 1);
    vm[0]->pmap.busy = 1;
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(1), 4096) == 1);                       /* a busy pmap lock counts as used, it is never waited for */
    vm[0]->pmap.busy = 0;
    CHECK(lkl_mm_ops.young(vp[0], 9, VA(1) + 1, 4096) == -22 && lkl_mm_ops.young(vp[0], 9, VA(1), 0) == -22);
    CHECK(mm_release_all(&mm) == 0);
    {
        long before = young_calls;

        CHECK(lkl_mm_ops.young(vp[0], 9, VA(1), 4096) == 0 && young_calls == before);   /* released: the pmap is never touched again */
    }
    for (i = 0; i < 2; i++) {
        CHECK(lkl_mm_vmproj_destroy(vp[i]) == 0);
        mock_vmspace_free(vm[i]);
    }
    {
        struct mproc p = { new_vm() };
        struct lkl_vmproj *v = lkl_mm_vmproj_create(&p);
        struct mm_model m2 = { .id = 11, .projection_lock = PTHREAD_MUTEX_INITIALIZER };

        lkl_core_imports.pmap_young = NULL;
        CHECK(mm_attach(&m2, v, 400) == -38);                                    /* a loader without the thunk cannot age pages: refused, never a NULL call */
        lkl_core_imports.pmap_young = (void *)mock_pmap_young;
        lkl_core_imports.pmap_remove_ranges = NULL;
        CHECK(mm_attach(&m2, v, 400) == -38);
        lkl_core_imports.pmap_remove_ranges = (void *)mock_pmap_remove_ranges;
        CHECK(lkl_mm_vmproj_destroy(v) == 0);
        mock_vmspace_free(p.vm);
    }
}

static void test_register(void)
{
    CHECK(lkl_mm_register() == 0);
    CHECK(registered_ops == &lkl_mm_ops);
    CHECK(lkl_mm_ops.attach && lkl_mm_ops.project && lkl_mm_ops.release && lkl_mm_ops.young);
}

static void *watchdog_fn(void *unused)
{
    (void)unused;
    sleep(120);
    fprintf(stderr, "WATCHDOG: test hung\n");
    _exit(124);
    return NULL;
}

int main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0 };
    pthread_t wd;
    int rc;

    pthread_create(&wd, NULL, watchdog_fn, NULL);
    setup_mock();
    ki.vmspace_acquire_ref = mock_vmspace_acquire_ref;
    ki.vmspace_free = mock_vmspace_free;
    ki.pmap_enter = (void *)mock_pmap_enter;
    ki.pmap_remove = (void *)mock_pmap_remove;
    ki.pmap_protect = (void *)mock_pmap_protect;
    ki.pmap_young = (void *)mock_pmap_young;
    ki.pmap_remove_ranges = (void *)mock_pmap_remove_ranges;
    kabi.vmspace_vm_pmap = offsetof(struct mvm, pmap);
    kabi.pmap_pm_stats = offsetof(struct mpmap, stats);
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    lkl_core_host_ops.shmem_init(RAM);
    CHECK(lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, RAM, LKL_PROT_READ | LKL_PROT_WRITE) != NULL);
    CHECK(lkl_ram_nframes == 16);

    test_fault_prot();
    test_register();
    test_lifecycle_and_fanout();
    test_release_race();
    test_map_enomem();
    test_map_shortage();
    test_young();

    lkl_host_mem_release();
    CHECK(lkl_host_fini() == 0);
    rc = g_fail ? 1 : 0;
    printf("{\"test\":\"core_mm_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, rc);
    fflush(stdout);
    _exit(rc);
}
#endif /* MOCK_PS5 */
