/*
 * mm_selftest.c - see lkl_mm_selftest.h.  Compiled only with LKL_CORE_TEST=1.
 *
 * Everything runs against REAL FreeBSD vmspaces and pmaps: the scratch address spaces are the lklctl child processes
 * that call SETUP/VERIFY/CLEANUP.  The "LKL RAM" is the host layer's own (8 MiB, frames filled with a pattern); a
 * mapping is correct when the process reads the pattern of the frame it was given through the PTE, and a write lands
 * in the frame exactly when the PTE is writable.
 */
#include <stddef.h>
#include "lkl_mm.h"
#include "lkl_mm_selftest.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"

#if defined(LKL_CORE_TEST) && LKL_CORE_TEST

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

#define PG 4096ul
#define WIN_BASE 0x300000000000ull                /* 48 TiB: far from anything lklctl maps */
#define E_PERM 1
#define E_BUSY 16
#define E_NODEV 19
#define E_INVAL 22
#define E_NOMEM 12

static lkl_u32 checks, fails, first_line;
#define CHECK(c) do { __atomic_add_fetch(&checks, 1, __ATOMIC_RELAXED); \
    if (!(c)) { __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED); if (!first_line) first_line = (lkl_u32)__LINE__; } } while (0)

struct slot {
    struct lkl_vmproj *vp;
    void *proc, *vmspace;
    lkl_u64 mm_id, base;
    lkl_u32 live, released;
};

static struct {
    int up;
    lkl_u32 busy;
    struct slot s[LKL_TEST_MM_ROLES];
    lkl_u8 buf[PG];
} T;

static void
zero(void *d, unsigned long n)
{
    lkl_u8 *p = d;

    while (n--)
        *p++ = 0;
}

static lkl_u8
pat(lkl_u32 frame, unsigned o)
{
    return (lkl_u8)(frame * 37u + o * 13u + 5u);
}

static void
fill_frame(lkl_u32 frame)
{
    lkl_u8 *p = (lkl_u8 *)(lkl_host_ram_base() + (unsigned long)frame * PG);
    unsigned o;

    for (o = 0; o < PG; o++)
        p[o] = pat(frame, o);
}

static void *
td_proc(void *td)
{
    return *(void **)((char *)td + KB->thread_td_proc);
}

static long
resident_of(void *vmspace)
{
    return *(volatile long *)((char *)vmspace + KB->vmspace_vm_pmap + KB->pmap_pm_stats);
}

static void
ms(int n)
{
    while (n-- > 0)
        (void)KI->pause_sbt("lklmm", 4294967ll, 0, 0);
}

/* ---- BEGIN / END ------------------------------------------------------------------------- */

static int
cmd_begin(struct lkl_ctl_test_mm_args *a)
{
    struct lkl_host_cfg cfg = { .kthread_pages = 0 };
    unsigned char *base;
    lkl_u32 i;
    int err;

    if (T.up)
        return LKL_EBUSY;
    zero(&T.s, sizeof(T.s));
    checks = fails = first_line = 0;
    err = lkl_host_init(&lkl_core_imports, &lkl_core_kabi, &cfg);
    a->init_err = (lkl_u32)err;
    if (err != 0)
        return 0;
    OPS->shmem_init(8ul << 20);
    base = OPS->shmem_mmap((void *)0x50000000, 0, 8ul << 20, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL && lkl_ram_frame != NULL && lkl_ram_nframes >= 2048);
    if (base == NULL) {
        lkl_host_mem_release();
        (void)lkl_host_fini();
        a->init_err = 1;
        return 0;
    }
    for (i = 0; i < 64; i++)
        fill_frame(i);
    T.up = 1;
    return 0;
}

static int
cmd_end(struct lkl_ctl_test_mm_args *a)
{
    struct lkl_mm_stats st;
    lkl_u32 r;

    if (!T.up)
        return LKL_EINVAL;
    for (r = 0; r < LKL_TEST_MM_ROLES; r++)
        if (T.s[r].live)
            return LKL_EBUSY;                                /* a role was not cleaned up */
    lkl_mm_stats(&st);
    a->st_map_ro = st.map_ro;
    a->st_map_rw = st.map_rw;
    a->st_unmap_pages = st.unmap_pages;
    a->st_protect_calls = st.protect_calls;
    a->st_stale_ops = st.stale_ops;
    a->st_errors = st.errors;
    a->st_attaches = st.attaches;
    a->st_releases = st.releases;
    a->st_vmproj_live = st.vmproj_live;
    a->st_attached = st.attached;
    CHECK(st.vmproj_live == 0 && st.attached == 0 && st.attaches == st.releases);
    lkl_host_mem_release();
    a->fini_err = (lkl_u32)lkl_host_fini();
    CHECK(a->fini_err == 0);
    T.up = 0;
    return 0;
}

/* ---- SETUP / CLEANUP (the role's own process) ------------------------------------------------ */

static int
cmd_setup(void *td, struct lkl_ctl_test_mm_args *a)
{
    struct slot *s;
    void *proc, *vm, *map;
    lkl_u64 granule = 0, base;
    int e;

    if (a->role >= LKL_TEST_MM_ROLES || !T.up)
        return LKL_EINVAL;
    s = &T.s[a->role];
    proc = td_proc(td);
    if (s->live)
        return LKL_EBUSY;
    vm = *(void **)((char *)proc + KB->proc_p_vmspace);
    map = (char *)vm + KB->vmspace_vm_map;
    base = WIN_BASE + (lkl_u64)a->role * 0x10000000ull;
    /* The placeholder exactly as core/proc creates it: object-less, protection NONE, max protection NONE, no MAP_NOFAULT
     * (a vm_fault on a MAP_NOFAULT entry panics; on this entry it fails with KERN_PROTECTION_FAILURE). */
    KI->vm_map_lock_(map, "lkl", 0);
    e = KI->vm_map_insert(map, NULL, 0, base, base + LKL_TEST_MM_PAGES * PG, 0 /* VM_PROT_NONE */, 0 /* max NONE */, 0);
    KI->vm_map_unlock_(map, "lkl", 0);
    CHECK(e == 0);
    if (e != 0) {
        (void)KI->vm_map_remove(map, base, base + LKL_TEST_MM_PAGES * PG);
        return LKL_EINVAL;
    }
    s->vp = lkl_mm_vmproj_create(proc);
    CHECK(s->vp != NULL);
    if (s->vp == NULL) {
        (void)KI->vm_map_remove(map, base, base + LKL_TEST_MM_PAGES * PG);
        return LKL_ENOMEM;
    }
    s->mm_id = 0x7e570000ull + a->role;
    e = lkl_mm_ops.attach(s->vp, s->mm_id, (lkl_s32)a->role + 100, (lkl_s32)a->role + 200, &granule);
    CHECK(e == 0 && (granule & 0xffffffffull) == PG);
    CHECK(lkl_mm_vmproj_state(s->vp) == 1 && lkl_mm_vmproj_mm_id(s->vp) == s->mm_id);
    CHECK(lkl_mm_ops.attach(s->vp, s->mm_id, 1, 1, &granule) == -E_BUSY);        /* one attach at a time */
    CHECK(lkl_mm_ops.attach(NULL, 1, 1, 1, &granule) == -E_INVAL && lkl_mm_ops.attach(s->vp, 0, 1, 1, &granule) == -E_INVAL);
    CHECK(lkl_mm_vmproj_destroy(s->vp) == LKL_EBUSY);                              /* attached: refuse */
    s->proc = proc;
    s->vmspace = vm;
    s->base = base;
    s->live = 1;
    s->released = 0;
    a->out_mm_id = s->mm_id;
    a->out_base = base;
    return 0;
}

static int
window_gone(struct slot *s, lkl_u32 pages)
{
    lkl_u32 i;

    for (i = 0; i < pages && i < LKL_TEST_MM_PAGES; i++)
        if (KI->copyin((void *)(unsigned long)(s->base + (lkl_u64)i * PG), T.buf, 8) == 0)
            return 0;                       /* still readable: a native entry survived */
    return 1;
}

static int
cmd_cleanup(void *td, struct lkl_ctl_test_mm_args *a)
{
    struct slot *s;
    void *map;

    if (a->role >= LKL_TEST_MM_ROLES || !T.up)
        return LKL_EINVAL;
    s = &T.s[a->role];
    if (!s->live)
        return LKL_EINVAL;
    if (td_proc(td) != s->proc)
        return LKL_EPERM;
    if (!s->released) {
        CHECK(lkl_mm_ops.release(s->vp, s->mm_id) == 0);
        s->released = 1;
    }
    CHECK(lkl_mm_ops.release(s->vp, s->mm_id) == 0);                                   /* idempotent */
    CHECK(lkl_mm_ops.release(s->vp, s->mm_id + 1) == 0);                               /* released: nothing left to mismatch */
    CHECK(lkl_mm_vmproj_state(s->vp) == 2 && lkl_mm_vmproj_resident(s->vp) == 0);
    CHECK(window_gone(s, LKL_TEST_MM_PAGES));                                                 /* no native entry in the window */
    {
        struct lkl_mm_projection late = { .kind = LKL_MM_PROJECT_MAP, .prot = 3, .address = s->base, .length = PG,
                                          .physical_offset = 0, .mm_id = s->mm_id };

        CHECK(lkl_mm_ops.project(s->vp, &late, 1) == -E_NODEV);                        /* MAP after release */
        late.kind = LKL_MM_PROJECT_UNMAP;
        CHECK(lkl_mm_ops.project(s->vp, &late, 1) == 0);                                /* UNMAP after release: no-op */
        CHECK(window_gone(s, 1));
    }
    map = (char *)s->vmspace + KB->vmspace_vm_map;
    CHECK(KI->vm_map_remove(map, s->base, s->base + LKL_TEST_MM_PAGES * PG) == 0);
    CHECK(lkl_mm_vmproj_destroy(s->vp) == 0);
    zero(s, sizeof(*s));
    return 0;
}

/* ---- PROJECT -------------------------------------------------------------------------------- */

static int
cmd_project(struct lkl_ctl_test_mm_args *a)
{
    lkl_u32 r;

    if (!T.up)
        return LKL_EINVAL;
    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        struct slot *s = &T.s[r];
        struct lkl_mm_projection ops[32];
        lkl_u32 n = 0, i;
        long before;

        a->out_err[r] = 0;
        a->out_delta[r] = 0;
        if (!(a->role_mask & (1u << r)) || !s->live)
            continue;
        if (a->npages > 32 || a->npages == 0 || a->page + a->npages > LKL_TEST_MM_PAGES)
            return LKL_EINVAL;
        zero(ops, sizeof(ops));
        if (a->kind == LKL_MM_PROJECT_MAP) {
            for (i = 0; i < a->npages; i++) {
                ops[i].kind = LKL_MM_PROJECT_MAP;
                ops[i].prot = a->prot;
                ops[i].address = s->base + (lkl_u64)(a->page + i) * PG;
                ops[i].length = PG;
                ops[i].physical_offset = (lkl_u64)(a->frame + i) * PG;
                ops[i].mm_id = s->mm_id;
            }
            n = a->npages;
        } else {
            ops[0].kind = a->kind;
            ops[0].prot = a->prot;
            ops[0].address = s->base + (lkl_u64)a->page * PG;
            ops[0].length = (lkl_u64)a->npages * PG;
            ops[0].mm_id = s->mm_id;
            n = 1;
        }
        for (i = 0; i < n; i++) {
            if (a->flags & LKL_TEST_MM_F_BAD_MMID)
                ops[i].mm_id++;
            if (a->flags & LKL_TEST_MM_F_UNALIGNED)
                ops[i].address++;
        }
        before = resident_of(s->vmspace);
        a->out_err[r] = lkl_mm_ops.project(s->vp, ops, n);
        a->out_delta[r] = resident_of(s->vmspace) - before;
    }
    return 0;
}

/* ---- VERIFY (the role's own process) ---------------------------------------------------------- */

static int
cmd_verify(void *td, struct lkl_ctl_test_mm_args *a)
{
    struct slot *s;
    lkl_u64 va;
    lkl_u8 *ram, nv[8] = { 0xa5, 0x5a, 0xc3, 0x3c, 0x81, 0x18, 0xe7, 0x7e };
    int e;
    unsigned o;

    if (a->role >= LKL_TEST_MM_ROLES || !T.up || a->page >= LKL_TEST_MM_PAGES)
        return LKL_EINVAL;
    s = &T.s[a->role];
    if (!s->live)
        return LKL_EINVAL;
    if (td_proc(td) != s->proc)
        return LKL_EPERM;
    va = s->base + (lkl_u64)a->page * PG;
    ram = (lkl_u8 *)(lkl_host_ram_base() + (unsigned long)a->verify_frame * PG);
    if (a->expect == LKL_TEST_MM_ABSENT) {
        /* a FreeBSD-side access to an unprojected page: EFAULT (not a panic) for both directions */
        CHECK(KI->copyin((void *)(unsigned long)va, T.buf, 8) == 14);
        CHECK(KI->copyout(T.buf, (void *)(unsigned long)va, 8) == 14);
        return 0;
    }
    zero(T.buf, sizeof(T.buf));
    e = KI->copyin((void *)(unsigned long)va, T.buf, PG);
    CHECK(e == 0);
    if (e == 0) {
        for (o = 0; o < PG; o++)
            if (T.buf[o] != pat(a->verify_frame, o)) {
                CHECK(0);
                break;
            }
    }
    if (a->expect == LKL_TEST_MM_RW) {
        e = KI->copyout(nv, (void *)(unsigned long)(va + 16), 8);
        CHECK(e == 0);
        for (o = 0; o < 8; o++)
            CHECK(ram[16 + o] == nv[o]);            /* the store went through the PTE into the LKL RAM frame */
        for (o = 0; o < 8; o++)
            ram[16 + o] = pat(a->verify_frame, 16 + o);
    } else {
        e = KI->copyout(nv, (void *)(unsigned long)(va + 16), 8);
        CHECK(e == 14);                             /* read-only PTE: the store fails with EFAULT ... */
        for (o = 0; o < 8; o++)
            CHECK(ram[16 + o] == pat(a->verify_frame, 16 + o));     /* ... and leave the frame alone */
    }
    return 0;
}

/* ---- RACE ----------------------------------------------------------------------------------------- */

static struct {
    struct slot *s;
    lkl_u32 released, stop;
    int release_ret;
    lkl_u32 map_ok, stale, err, ops;
} R;

static void
race_hammer(void *unused)
{
    lkl_u32 i = 0, after = 0;

    (void)unused;
    for (;;) {
        struct lkl_mm_projection o;
        int e;
        lkl_u32 k = i % 16, kind = i % 3;

        zero(&o, sizeof(o));
        o.address = R.s->base + (lkl_u64)k * PG;
        o.length = PG;
        o.mm_id = R.s->mm_id;
        if (kind == 0) {
            o.kind = LKL_MM_PROJECT_MAP;
            o.prot = 3;
            o.physical_offset = (lkl_u64)k * PG;
        } else if (kind == 1) {
            o.kind = LKL_MM_PROJECT_PROTECT;
            o.prot = 1;
        } else {
            o.kind = LKL_MM_PROJECT_UNMAP;
        }
        e = lkl_mm_ops.project(R.s->vp, &o, 1);
        __atomic_add_fetch(&R.ops, 1, __ATOMIC_RELAXED);
        if (e == 0) {
            if (kind == 0)
                __atomic_add_fetch(&R.map_ok, 1, __ATOMIC_RELAXED);
        } else if (e == -E_NODEV) {
            __atomic_add_fetch(&R.stale, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_add_fetch(&R.err, 1, __ATOMIC_RELAXED);
        }
        i++;
        if (__atomic_load_n(&R.released, __ATOMIC_ACQUIRE) && ++after > 300)
            break;
        if (i > 2000000)
            break;
    }
}

static void
race_release(void *unused)
{
    (void)unused;
    ms(3);
    R.release_ret = lkl_mm_ops.release(R.s->vp, R.s->mm_id);
    __atomic_store_n(&R.released, 1, __ATOMIC_RELEASE);
}

static int
cmd_race(void *td, struct lkl_ctl_test_mm_args *a)
{
    struct slot *s;
    lkl_thread_t t1, t2;

    if (a->role >= LKL_TEST_MM_ROLES || !T.up)
        return LKL_EINVAL;
    s = &T.s[a->role];
    if (!s->live || s->released)
        return LKL_EINVAL;
    if (td_proc(td) != s->proc)
        return LKL_EPERM;
    zero(&R, sizeof(R));
    R.s = s;
    t1 = OPS->thread_create(race_hammer, NULL);
    t2 = OPS->thread_create(race_release, NULL);
    CHECK(t1 != 0 && t2 != 0);
    if (t1 != 0)
        (void)OPS->thread_join(t1);
    if (t2 != 0)
        (void)OPS->thread_join(t2);
    s->released = 1;
    a->race_map_ok = R.map_ok;
    a->race_stale = R.stale;
    a->race_err = R.err;
    a->race_ops = R.ops;
    CHECK(R.release_ret == 0 && R.err == 0 && R.ops > 300);
    CHECK(R.stale >= 100);                           /* the hammer kept going after the release: all no-ops/ENODEV */
    CHECK(lkl_mm_vmproj_state(s->vp) == 2);
    CHECK(window_gone(s, 16));                       /* nothing mapped by the racing MAPs survived the release */
    return 0;
}

/* ---- dispatcher -------------------------------------------------------------------------------- */

int
lkl_mm_selftest(void *td, struct lkl_ctl_test_mm_args *a)
{
    int e;

    if (a->size < sizeof(*a))
        return LKL_EINVAL;
    if (!__atomic_compare_exchange_n(&T.busy, &(lkl_u32){0}, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return LKL_EBUSY;
    switch (a->cmd) {
    case LKL_TEST_MM_BEGIN:   e = cmd_begin(a); break;
    case LKL_TEST_MM_SETUP:   e = cmd_setup(td, a); break;
    case LKL_TEST_MM_PROJECT: e = cmd_project(a); break;
    case LKL_TEST_MM_VERIFY:  e = cmd_verify(td, a); break;
    case LKL_TEST_MM_RACE:    e = cmd_race(td, a); break;
    case LKL_TEST_MM_CLEANUP: e = cmd_cleanup(td, a); break;
    case LKL_TEST_MM_END:     e = cmd_end(a); break;
    default:                  e = LKL_EINVAL; break;
    }
    a->checks = checks;
    a->failures = fails;
    a->first_fail_line = first_line;
    __atomic_store_n(&T.busy, 0, __ATOMIC_RELEASE);
    return e;
}

#else
int
lkl_mm_selftest(void *td, struct lkl_ctl_test_mm_args *a)
{
    (void)td;
    (void)a;
    return LKL_ENOSYS;
}
#endif
