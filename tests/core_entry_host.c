/*
 * core_entry_host.c - Linux user-space unit test for core/entry: the
 * asm self-relocator, INIT table validation, vector cloning, the state
 * machine, lifetime counters and the RESET image restore.  The real core
 * sources (entry.S, blob_header.c, keep.c, vec.c, ctl.c) are linked in
 * unmodified; FreeBSD is replaced by plain structs described through a
 * hand-filled lkl_kabi.  Built with -DLKL_CORE_TEST=1 by core_entry_host.py.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include "lkl_keep.h"
#include "lkl_ctl_test.h"
#include "lkl_target.h"

int lkl_blob_ctl(void *td, unsigned op, void *arg, unsigned callflags);
void k1_set_pinned_threads(unsigned n);       /* core_entry_k1_host.c mock of lkl_host_pinned_threads() */
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }  /* the SMP lease sampler's lease-free report (core/entry/lease.c); the host layer is not linked */

int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; \
    if (_a != _b) { failures++; printf("FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* ---------------------------------------------------------------- relocator */
#define BLOBSZ 32768
#define IMGSZ  1024
#define ALIGN  16384

static unsigned char *new_blob(void)
{
    unsigned char *b = aligned_alloc(ALIGN, 4 * ALIGN);
    struct lkl_blob_header *h = (struct lkl_blob_header *)b;
    struct lkl_reloc *r = (struct lkl_reloc *)(b + 512);

    memset(b, 0xA5, 4 * ALIGN);
    memset(h, 0, sizeof(*h));
    h->magic = LKL_BLOB_MAGIC;
    h->version = LKL_CORE_ABI_VERSION;
    h->size = sizeof(*h);
    h->image_size = IMGSZ;
    h->total_size = BLOBSZ;
    h->align = ALIGN;
    h->reloc_off = 512;
    h->reloc_count = 3;
    r[0].offset = 600; r[0].addend = 700;
    r[1].offset = 608; r[1].addend = 0;
    r[2].offset = 616; r[2].addend = BLOBSZ;     /* one-past-end pointer */
    return b;
}

static void test_relocator(void)
{
    unsigned char *b = new_blob(), *c;
    struct lkl_blob_header *h = (struct lkl_blob_header *)b;
    unsigned long base = (unsigned long)b;

    CHECK_EQ(lkl_core_relocate(b), 0);
    CHECK_EQ(*(unsigned long *)(b + 600), base + 700);
    CHECK_EQ(*(unsigned long *)(b + 608), base);
    CHECK_EQ(*(unsigned long *)(b + 616), base + BLOBSZ);
    CHECK_EQ(h->relocated_base, base);
    CHECK_EQ(*(unsigned char *)(b + 624), 0xA5);          /* untouched neighbour */
    CHECK_EQ(lkl_core_relocate(b), 0);                    /* idempotent */
    CHECK_EQ(*(unsigned long *)(b + 600), base + 700);

    /* position independence: the unrelocated image moved elsewhere relocates there */
    free(b);
    b = new_blob();
    c = new_blob();
    CHECK_EQ(lkl_core_relocate(c), 0);
    CHECK_EQ(*(unsigned long *)(c + 600), (unsigned long)c + 700);
    CHECK_EQ(*(unsigned long *)(b + 600), 0xA5A5A5A5A5A5A5A5UL);   /* b never touched */
    free(c);

    /* every rejection leaves relocated_base 0 */
#define BAD(label, stmt) do { unsigned char *t = new_blob(); \
        struct lkl_blob_header *ht = (struct lkl_blob_header *)t; (void)ht; stmt; \
        CHECK_EQ(lkl_core_relocate(t), LKL_EINVAL); CHECK_EQ(ht->relocated_base, 0); free(t); } while (0)
    BAD(magic, ht->magic ^= 1);
    BAD(version, ht->version += 1);
    BAD(image_lt_hdr, ht->image_size = 256);
    BAD(image_gt_total, ht->image_size = BLOBSZ + 16);
    BAD(reloc_off, ht->reloc_off = IMGSZ + 8);
    BAD(count, ht->reloc_count = 100);
    BAD(offset, ((struct lkl_reloc *)(t + 512))[1].offset = BLOBSZ - 4);
    BAD(addend, ((struct lkl_reloc *)(t + 512))[2].addend = BLOBSZ + 1);
#undef BAD
    /* misaligned base */
    {
        unsigned char *big = aligned_alloc(ALIGN, 8 * ALIGN), *t;
        unsigned char *src = new_blob();
        t = big + 4096;
        memcpy(t, src, 4 * ALIGN - 4096);
        CHECK_EQ(lkl_core_relocate(t), LKL_EINVAL);
        free(src);
        free(big);
    }
    free(b);
}

static void test_reset_image(void)
{
    unsigned char *b = new_blob();
    struct lkl_blob_header *h = (struct lkl_blob_header *)b;
    unsigned long base = (unsigned long)b;
    struct lkl_reloc *r = (struct lkl_reloc *)(b + 512);
    unsigned i;

    /* data [2048,2048+64), pristine at 4096, bss [8192,8192+256) */
    h->data_off = 2048; h->data_size = 64; h->data_pristine_off = 4096;
    h->bss_off = 8192; h->bss_size = 256;
    h->reloc_count = 4;
    r[0].offset = 600; r[0].addend = 700;                 /* outside data */
    r[3].offset = 2056; r[3].addend = 3000;               /* inside data */
    r[1].offset = 2048; r[1].addend = 1000;
    r[2].offset = 2096; r[2].addend = 1500;
    CHECK_EQ(lkl_core_relocate(b), 0);
    for (i = 0; i < 64; i++) b[4096 + i] = (unsigned char)i;   /* unrelocated pristine copy */
    memset(b + 2048, 0xEE, 64);                                  /* dirtied data */
    memset(b + 8192, 0xFF, 256);                                 /* dirtied bss */
    b[8192 + 256] = 0x77; b[2048 + 64] = 0x77;                   /* just past the ranges */
    CHECK_EQ(lkl_core_reset_image(b), 0);
    CHECK_EQ(*(unsigned long *)(b + 2048), base + 1000);         /* relocated again */
    CHECK_EQ(*(unsigned long *)(b + 2056), base + 3000);
    CHECK_EQ(*(unsigned long *)(b + 2096), base + 1500);
    CHECK_EQ(b[2048 + 20], 20);                                  /* plain pristine byte */
    CHECK_EQ(*(unsigned long *)(b + 600), base + 700);           /* non-data reloc not redone/clobbered */
    for (i = 0; i < 256; i++) if (b[8192 + i]) { CHECK(0); break; }
    CHECK_EQ(b[8192 + 256], 0x77);
    CHECK_EQ(b[2048 + 64], 0x77);

    /* validation: nothing written on a bad range */
    memset(b + 2048, 0xEE, 64);
    h->bss_size = BLOBSZ;
    CHECK_EQ(lkl_core_reset_image(b), LKL_EINVAL);
    CHECK_EQ(b[2048], 0xEE);
    h->bss_size = 256;
    h->relocated_base = 0;                                       /* not relocated */
    CHECK_EQ(lkl_core_reset_image(b), LKL_EINVAL);
    free(b);
}

/* ---------------------------------------------------------------- fake FreeBSD */
#define NSYS 300
#define SYSENT_SZ 32
#define VEC_SZ 512
#define CTL_NUM 210

static unsigned char native_vec[VEC_SZ];
static unsigned char native_table[NSYS * SYSENT_SZ];
static unsigned char foreign_vec[VEC_SZ];
static struct { unsigned char pad[8]; void *p_sysent; } fproc;
static struct { unsigned char pad[16]; void *td_proc; } ftd;

static int fake_copyin(const void *u, void *k, unsigned long n)
{
    if ((unsigned long)u < 4096) return LKL_EFAULT;
    memcpy(k, u, n);
    return 0;
}
int (*test_copyout_hook)(const void *src, void *dst, unsigned long n);
static int fake_copyout(const void *k, void *u, unsigned long n)
{
    if ((unsigned long)u < 4096) return LKL_EFAULT;
    if (test_copyout_hook) {
        int e = test_copyout_hook(k, u, n);
        if (e) return e;
    }
    memcpy(u, k, n);
    return 0;
}
static void fake_fn(void) {}
/* HALT deadlines are measured against a sleeping pause_sbt, not a no-op
 * import: spinning through all mocked net-fini failures races the clock. */
static int fake_pause_sbt(const char *wmesg, lki_sbt sbt, lki_sbt pr, int flags)
{
    struct timespec ts;

    (void)wmesg; (void)pr; (void)flags;
    if (sbt <= 0)
        return 0;
    ts.tv_sec = sbt >> 32;
    ts.tv_nsec = ((lkl_u64)(sbt & 0xffffffffull) * 1000000000ull) >> 32;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
    return 0;
}
static void *fake_malloc(unsigned long n, void *t, int f) { (void)t; (void)f; return calloc(1, n); }
static void fake_free(void *p, void *t) { (void)t; free(p); }
static int n_lock, n_unlock;
static void *lock_word_seen, *unlock_word_seen;
static void fake_lock(void *w, int o, const char *f, int l) { n_lock++; lock_word_seen = w; }
static void fake_unlock(void *w, int o, const char *f, int l) { n_unlock++; unlock_word_seen = w; }

static struct lkl_kimports g_imp;
static struct lkl_kabi g_kabi;
static struct lkl_ctl_init_args g_args;

int g_mp_ncpus = 2;                  /* the kimport mp_ncpus variable: the CPUs the guest is told about (`lkl_vcpus=`) */

static void fill_tables(void)
{
    unsigned n = 1, i;
    struct lkl_kabi *k = &g_kabi;
    struct lkl_kimports *m = &g_imp;

    memset(k, 0, sizeof(*k));
    k->magic = LKL_KABI_MAGIC; k->version = LKL_KABI_VERSION; k->size = sizeof(*k);
#define X(s, f) k->s##_##f = 8 * n++;
    LKL_KABI_OFFSETS(X)
#undef X
#define X(s, f) k->s##_##f = LKL_KABI_ABSENT;
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
    k->thread_td_sa = 8 * n++; k->fork_req_fr_flags2 = 8 * n++;    /* optional since KABI 11, but capabilities == 0 requires td_sa */
#define X(s) k->sizeof_##s = 128;
    LKL_KABI_SIZES(X)
#undef X
    k->sizeof_sysentvec = VEC_SZ; k->sizeof_sysent = SYSENT_SZ;
    k->sysentvec_sv_size = 0; k->sysentvec_sv_table = 8; k->sysentvec_sv_sendsig = 16;
    k->sysentvec_sv_fetch_syscall_args = 24; k->sysentvec_sv_set_syscall_retval = 32;
    k->sysentvec_sv_flags = 40; k->sysentvec_sv_trap = 48;
    k->sysent_sy_call = 0; k->sysent_sy_narg = 16; k->sysent_sy_flags = 17; k->sysent_sy_thrcnt = 20;
    k->k_SY_THR_STATIC = 1;
    k->k_SYSENT_NARG_SIZE = 1; k->k_SYSENT_FLAGS_SIZE = 1;
    k->proc_p_sysent = 8; k->thread_td_proc = 16;

    memset(m, 0, sizeof(*m));
    m->magic = LKL_KIMPORTS_MAGIC; m->version = LKL_KIMPORTS_VERSION; m->size = sizeof(*m);
    /* every function pointer = fake_fn, then the real copy routines */
    for (i = 6 * 4; i + 8 <= sizeof(*m) - sizeof(m->reserved); i += 8)
        *(void **)((char *)m + i) = (void *)fake_fn;
    m->mp_ncpus = &g_mp_ncpus;
    m->copyin = fake_copyin; m->copyout = fake_copyout;
    m->malloc = fake_malloc; m->free = fake_free;
    m->mtx_lock_flags_ = fake_lock; m->mtx_unlock_flags_ = fake_unlock;
    m->pause_sbt = fake_pause_sbt;
    n_lock = n_unlock = 0;
    m->m_lkl = (void *)fake_fn;

    g_args.magic = LKL_INIT_ARGS_MAGIC; g_args.version = LKL_CORE_ABI_VERSION;
    g_args.size = sizeof(g_args); g_args.flags = 0; g_args.sys_ctl_num = CTL_NUM;
    g_args.kimports = &g_imp; g_args.kabi = &g_kabi;

    for (i = 0; i < VEC_SZ; i++) native_vec[i] = (unsigned char)(i * 7 + 3);
    *(int *)(native_vec + 0) = NSYS;
    *(void **)(native_vec + 8) = native_table;
    for (i = 0; i < sizeof(native_table); i++) native_table[i] = (unsigned char)(i * 13 + 1);
    for (i = 0; i < VEC_SZ; i++) foreign_vec[i] = (unsigned char)(i + 9);
    *(int *)foreign_vec = NSYS;
    *(void **)(foreign_vec + 8) = native_table;
    fproc.p_sysent = native_vec;
    ftd.td_proc = &fproc;
}

/* fresh core: all keep state, tables and the relocation gate cleared */
static struct lkl_blob_header *hdr(void) { return &lkl_blob_header; }
static void fresh(void)
{
    struct lkl_blob_header *h = hdr();

    memset(&lkl_keep, 0, offsetof(struct lkl_keep, ctl_mem));
    memset(&lkl_core_imports, 0, sizeof(lkl_core_imports));
    memset(&lkl_core_kabi, 0, sizeof(lkl_core_kabi));
    memset(&lkl_keep.ctl_mem, 0, sizeof(lkl_keep.ctl_mem));
    memset(&lkl_keep.linux64_mem, 0, sizeof(lkl_keep.linux64_mem));
    h->image_size = 1024; h->total_size = ALIGN; h->reloc_off = 1024; h->reloc_count = 0;
    h->data_off = h->data_size = h->data_pristine_off = h->bss_off = h->bss_size = 0;
    h->relocated_base = 0; h->boot_copyin = 0;
    h->kimports_version = LKL_KIMPORTS_VERSION; h->kabi_version = LKL_KABI_VERSION;
    fill_tables();
}

static int ctl(unsigned op, void *arg) { return lkl_blob_ctl(&ftd, op, arg, LKL_CALL_KERNEL); }
static int sys_ctl_user(unsigned op, void *arg)
{
    struct lkl_sys_ctl_args u = { op, 0, arg };
    return lkl_ctl_entry(&ftd, &u);
}
static int init_ok(void) { return ctl(LKL_CTL_INIT, &g_args); }
static unsigned state_of(void)
{
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    return ctl(LKL_CTL_STATE, &s) ? 99 : s.state;
}
static int test_op(unsigned op, unsigned which, long long value)
{
    struct lkl_ctl_test_args a = { sizeof(a), which, value };
    return ctl(op, &a);
}
static int lifecycle(unsigned flags, struct lkl_ctl_lifecycle_args *out)
{
    struct lkl_ctl_lifecycle_args a;
    int e;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.flags = flags;
    e = ctl(LKL_CTL_LIFECYCLE, &a);
    *out = a;
    return e;
}

static void expect_untouched(const char *what)
{
    (void)what;
    CHECK_EQ(lkl_keep.init_state, 0);
    CHECK_EQ(lkl_keep.state, LKL_STATE_NONE);
    CHECK_EQ(lkl_keep.ctl_vec, 0);
    CHECK_EQ(lkl_core_imports.magic, 0);
    CHECK_EQ(lkl_core_kabi.magic, 0);
    CHECK_EQ(lkl_keep.stage_lock, 0);
}

/* ---------------------------------------------------------------- gate */
static pthread_barrier_t bar;
static int thr_rc[16];
static void *gate_thread(void *p)
{
    int i = (int)(long)p;
    struct lkl_ctl_lifecycle_args a;
    memset(&a, 0, sizeof(a)); a.size = sizeof(a);
    pthread_barrier_wait(&bar);
    thr_rc[i] = lkl_blob_ctl(&ftd, LKL_CTL_LIFECYCLE, &a, LKL_CALL_KERNEL);
    return NULL;
}

static void test_gate(void)
{
    struct lkl_ctl_lifecycle_args a;
    pthread_t t[16];
    int i;

    fresh();
    hdr()->image_size = 0;                         /* an unusable header */
    CHECK_EQ(lifecycle(0, &a), LKL_EINVAL);        /* relocation refused, nothing dispatched */
    CHECK_EQ(lkl_keep.reloc_state, 0);
    CHECK_EQ(lkl_keep.inflight, 0);
    CHECK_EQ(hdr()->relocated_base, 0);

    hdr()->image_size = 1024;
    CHECK_EQ(lifecycle(0, &a), 0);                 /* first use relocates, then dispatches */
    CHECK_EQ(lkl_keep.reloc_state, 2);
    CHECK_EQ(hdr()->relocated_base, (unsigned long)hdr());
    CHECK_EQ(a.state, LKL_STATE_NONE);
    CHECK_EQ(a.unload_ok, 1);                      /* placed, never INITed: unloadable */

    /* another caller is mid-relocation (state 1): the entry returns EBUSY at once, changes nothing, dispatches nothing */
    lkl_keep.reloc_state = 1; hdr()->relocated_base = 0;
    CHECK_EQ(lifecycle(0, &a), LKL_EBUSY);
    CHECK_EQ(lkl_keep.reloc_state, 1); CHECK_EQ(hdr()->relocated_base, 0); CHECK_EQ(lkl_keep.inflight, 0);
    lkl_keep.reloc_state = 0;                      /* the owner gave up: the next caller relocates */
    CHECK_EQ(lifecycle(0, &a), 0); CHECK_EQ(lkl_keep.reloc_state, 2);

    for (int round = 0; round < 50; round++) {    /* concurrent first entry */
        lkl_keep.reloc_state = 0;
        hdr()->relocated_base = 0;
        pthread_barrier_init(&bar, NULL, 16);
        for (i = 0; i < 16; i++) pthread_create(&t[i], NULL, gate_thread, (void *)(long)i);
        for (i = 0; i < 16; i++) pthread_join(t[i], NULL);
        pthread_barrier_destroy(&bar);
        {   /* losers of the one-shot relocation get EBUSY and retry; nobody spins or blocks */
            int zeros = 0;
            for (i = 0; i < 16; i++) {
                CHECK(thr_rc[i] == 0 || thr_rc[i] == LKL_EBUSY);
                zeros += thr_rc[i] == 0;
            }
            CHECK(zeros >= 1);
            for (i = 0; i < 16; i++)
                if (thr_rc[i] == LKL_EBUSY) { struct lkl_ctl_lifecycle_args r; CHECK_EQ(lifecycle(0, &r), 0); }
        }
        CHECK_EQ(lkl_keep.reloc_state, 2);
        CHECK_EQ(hdr()->relocated_base, (unsigned long)hdr());
        CHECK_EQ(lkl_keep.inflight, 0);
    }
}

/* ---------------------------------------------------------------- INIT */
static void test_init_rejections(void)
{
    struct lkl_ctl_init_args a;
    struct lkl_ctl_state_args s;

    fresh();
    /* before INIT only INIT/STATE/LIFECYCLE are accepted */
    s.size = sizeof(s);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.state, LKL_STATE_NONE);
    {
        struct lkl_ctl_halt_args h = { sizeof(h) };
        struct lkl_ctl_attach_args at = { sizeof(at) };
        struct lkl_ctl_reset_args r = { sizeof(r) };
        CHECK_EQ(ctl(LKL_CTL_HALT, &h), LKL_ENXIO);
        CHECK_EQ(ctl(LKL_CTL_ATTACH, &at), LKL_ENXIO);
        CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_ENXIO);
        CHECK_EQ(ctl(LKL_CTL_BOOT, &r), LKL_ENXIO);
    }
    CHECK_EQ(ctl(LKL_CTL_NONE, &a), LKL_EINVAL);
    CHECK_EQ(ctl(LKL_CTL_OP_MAX, &a), LKL_EINVAL);
    CHECK_EQ(ctl(0x2000, &a), LKL_EINVAL);

#define REJECT(stmt) do { fresh(); stmt; CHECK_EQ(init_ok(), LKL_EINVAL); expect_untouched(#stmt); } while (0)
    REJECT(g_args.magic ^= 1);
    REJECT(g_args.version += 1);
    REJECT(g_args.size = 8);
    REJECT(g_args.flags = 1);
    REJECT(g_args.kimports = NULL);
    REJECT(g_args.kabi = NULL);
    REJECT(g_imp.magic ^= 1);
    REJECT(g_imp.version += 1);
    REJECT(g_imp.size = 16);
    REJECT(g_imp.copyin = NULL);
    REJECT(g_imp.copyout = NULL);
    REJECT(g_imp.m_lkl = NULL);
    REJECT(g_imp.malloc = NULL);
    REJECT(g_imp.free = NULL);
    REJECT(g_imp._sleep = NULL);
    REJECT(g_imp.mtx_lock_flags_ = NULL);
    REJECT(g_imp.sx_sunlock_ = NULL);
    REJECT(g_imp.kern_yield = NULL);
    REJECT(g_imp.kern_accept = NULL);                          /* generic check: every non-optional import */
    REJECT(g_imp.solisten_upcall_set = NULL);
    REJECT(g_imp.copyinstr = NULL);
    REJECT(g_kabi.magic ^= 1);
    REJECT(g_kabi.version += 1);
    REJECT(g_kabi.size = 16);
    REJECT(g_kabi.proc_p_sysent = LKL_KABI_ABSENT);
    REJECT(g_kabi.thread_td_proc = LKL_KABI_ABSENT);
    REJECT(g_kabi.sysentvec_sv_trap = LKL_KABI_ABSENT);
    REJECT(g_kabi.sizeof_sysent = 0);
    REJECT(g_kabi.sizeof_sysent = 128);                       /* beyond blob storage */
    REJECT(g_kabi.sizeof_sysentvec = 4096);
    REJECT(g_kabi.sysentvec_sv_table = VEC_SZ);                /* field outside the struct */
    REJECT(g_kabi.sysent_sy_call = SYSENT_SZ);
    REJECT(g_kabi.k_SYSENT_NARG_SIZE = 2);
    REJECT(g_kabi.proc_p_sysent = 4);                          /* misaligned pointer field */
    REJECT(g_args.sys_ctl_num = 0);
    REJECT(g_args.sys_ctl_num = NSYS);
    REJECT(ftd.td_proc = NULL);
    REJECT(fproc.p_sysent = NULL);
    REJECT(*(int *)native_vec = 0);
    REJECT(*(int *)native_vec = 5000);
    REJECT(hdr()->kimports_version = LKL_KIMPORTS_VERSION + 1);
    REJECT(hdr()->kabi_version = LKL_KABI_VERSION + 1);
#undef REJECT
    /* the entry could not read the args at all */
    fresh();
    CHECK_EQ(ctl(LKL_CTL_INIT, NULL), LKL_EINVAL);
    expect_untouched("null arg");
    /* printf is the only optional import */
    fresh();
    g_imp.printf = NULL;
    CHECK_EQ(init_ok(), 0);
    /* optional ABSENT offsets (11.4: no sv_onexit) are accepted */
    fresh();
    CHECK_EQ(init_ok(), 0);
    CHECK_EQ(g_kabi.sysentvec_sv_onexit, LKL_KABI_ABSENT);
}

static void test_init_success(void)
{
    unsigned i;
    unsigned char *cv, *lv;
    struct lkl_ctl_init_args a;

    fresh();
    a = g_args;
    CHECK_EQ(ctl(LKL_CTL_INIT, &a), 0);
    CHECK_EQ(a.out_state, LKL_STATE_BOOTING);
    CHECK_EQ(a.out_blob_version, LKL_CORE_ABI_VERSION);
    CHECK_EQ(a.out_base, (unsigned long)hdr());
    CHECK_EQ(state_of(), LKL_STATE_BOOTING);
    CHECK_EQ(lkl_keep.init_state, 2);
    CHECK(lkl_equal(&lkl_core_imports, &g_imp, sizeof(g_imp)));
    CHECK(lkl_equal(&lkl_core_kabi, &g_kabi, sizeof(g_kabi)));
    CHECK_EQ(lkl_keep.native_vec, (unsigned long)native_vec);
    CHECK_EQ(lkl_keep.sys_ctl_num, CTL_NUM);
    CHECK_EQ(fproc.p_sysent, native_vec);                      /* INIT alone installs nothing */

    cv = (unsigned char *)lkl_keep.ctl_vec;
    lv = (unsigned char *)lkl_keep.linux64_vec;
    CHECK_EQ(cv, lkl_keep.ctl_mem.vec);
    CHECK_EQ(lv, lkl_keep.linux64_mem.vec);
    /* ctl vector: byte-for-byte clone except sv_table */
    for (i = 0; i < VEC_SZ; i++) {
        if (i >= 8 && i < 16) continue;
        if (cv[i] != native_vec[i]) { CHECK(0); break; }
    }
    CHECK_EQ(*(void **)(cv + 8), lkl_keep.ctl_mem.table);
    CHECK_EQ(*(int *)cv, NSYS);
    /* linux64 vector: clone + core/vec overrides (sv_size 1, one dispatcher entry, hooks) */
    CHECK_EQ(*(int *)lv, 1);
    CHECK_EQ(*(void **)(lv + 8), lkl_keep.linux64_mem.table);
    CHECK(*(void **)(lv + 16) != NULL && *(void **)(lv + 16) != *(void **)(native_vec + 16));   /* sendsig */
    CHECK(*(void **)(lv + 24) != *(void **)(native_vec + 24));   /* fetch_syscall_args */
    CHECK(*(void **)(lv + 32) != *(void **)(native_vec + 32));   /* set_syscall_retval */
    CHECK(*(void **)(lv + 48) != *(void **)(native_vec + 48));   /* sv_trap */
    for (i = 0; i < VEC_SZ; i++) {
        /* overridden: sv_size [0,4), sv_table [8,16), sendsig, fetch, retval [16,40), sv_trap [48,56) */
        int overridden = i < 4 || (i >= 8 && i < 40) || (i >= 48 && i < 56);

        if (!overridden && lv[i] != native_vec[i]) { CHECK(0); break; }   /* every other field cloned */
    }
    {
        const unsigned char *e = lkl_keep.linux64_mem.table;
        CHECK(*(void **)e != NULL);                              /* lkl_dispatch */
        CHECK_EQ(e[16], 6);                                      /* narg */
        CHECK_EQ(*(unsigned *)(e + 20), 1);                      /* thrcnt = SY_THR_STATIC: never drained */
    }
    for (i = 0; i < NSYS; i++) {
        const unsigned char *n = native_table + i * SYSENT_SZ;
        const unsigned char *c = lkl_keep.ctl_mem.table + i * SYSENT_SZ;
        if (i == CTL_NUM) {
            unsigned j, zero = 1;
            CHECK_EQ(*(void **)c, (void *)&lkl_ctl_entry);
            CHECK_EQ(c[16], 2);
            for (j = 8; j < SYSENT_SZ; j++) if (j != 16 && (j < 20 || j >= 24) && c[j]) zero = 0;
            CHECK(zero);                                       /* everything else zero */
            CHECK_EQ(*(unsigned *)(c + 20), 1);                /* thrcnt = SY_THR_STATIC: 10.60's syscall_thread_enter panics on a dynamic entry (first console use of slot 210) */
        } else {
            CHECK(memcmp(c, n, SYSENT_SZ) == 0);
        }
    }

    /* repeat: identical -> EALREADY, no change; different -> EINVAL */
    a = g_args;
    CHECK_EQ(ctl(LKL_CTL_INIT, &a), LKL_EALREADY);
    CHECK_EQ(a.out_state, LKL_STATE_BOOTING);
    CHECK_EQ(state_of(), LKL_STATE_BOOTING);
    g_kabi.k_LKL_KICK_SIG += 1;
    CHECK_EQ(ctl(LKL_CTL_INIT, &g_args), LKL_EINVAL);
    CHECK(!lkl_equal(&lkl_core_kabi, &g_kabi, sizeof(g_kabi)));
    g_kabi.k_LKL_KICK_SIG -= 1;
    g_args.sys_ctl_num = CTL_NUM + 1;
    CHECK_EQ(ctl(LKL_CTL_INIT, &g_args), LKL_EINVAL);
    g_args.sys_ctl_num = CTL_NUM;
    g_args.magic ^= 1;
    CHECK_EQ(ctl(LKL_CTL_INIT, &g_args), LKL_EINVAL);
    g_args.magic ^= 1;
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    CHECK_EQ(lkl_keep.inflight, 0);
}

static void test_user_pointers(void)
{
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    struct lkl_ctl_init_args a;

    fresh();
    /* no boot_copyin: user-pointer INIT cannot read its args */
    CHECK_EQ(sys_ctl_user(LKL_CTL_INIT, &g_args), LKL_ENXIO);
    expect_untouched("no boot_copyin");
    hdr()->boot_copyin = (unsigned long)fake_copyin;
    CHECK_EQ(sys_ctl_user(LKL_CTL_INIT, (void *)8), LKL_EFAULT);     /* bad pointer */
    expect_untouched("efault");
    CHECK_EQ(sys_ctl_user(LKL_CTL_STATE, &s), LKL_ENXIO);            /* no copyout before INIT */
    a = g_args;
    CHECK_EQ(sys_ctl_user(LKL_CTL_INIT, &a), 0);
    CHECK_EQ(a.out_state, LKL_STATE_BOOTING);                        /* copied out through kimports->copyout */
    CHECK_EQ(sys_ctl_user(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.state, LKL_STATE_BOOTING);
    CHECK_EQ(sys_ctl_user(LKL_CTL_STATE, (void *)8), LKL_EFAULT);
    CHECK_EQ(lkl_keep.inflight, 0);
}

static void test_attach_and_vector_dispatch(void)
{
    struct lkl_ctl_attach_args at = { sizeof(at) };
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    unsigned char *slot;
    int (*call)(void *, void *);
    struct lkl_sys_ctl_args u;

    fresh();
    CHECK_EQ(init_ok(), 0);
    CHECK_EQ(ctl(LKL_CTL_ATTACH, &at), 0);
    CHECK_EQ(at.out_already, 0);
    CHECK_EQ(n_lock, 1);                                          /* p_sysent store is under PROC_LOCK */
    CHECK_EQ(n_unlock, 1);
    CHECK_EQ(lock_word_seen, (void *)((char *)&fproc + g_kabi.proc_p_mtx + g_kabi.mtx_mtx_lock));
    CHECK_EQ(unlock_word_seen, lock_word_seen);
    CHECK_EQ(fproc.p_sysent, (void *)lkl_keep.ctl_vec);
    memset(&at, 0, sizeof(at)); at.size = sizeof(at);
    CHECK_EQ(ctl(LKL_CTL_ATTACH, &at), 0);
    CHECK_EQ(at.out_already, 1);
    CHECK_EQ(fproc.p_sysent, (void *)lkl_keep.ctl_vec);

    /* what amd64_syscall does: vec->sv_table[LKL_SYS_CTL].sy_call(td, args) */
    slot = (*(unsigned char **)((unsigned char *)fproc.p_sysent + 8)) + CTL_NUM * SYSENT_SZ;
    call = *(int (**)(void *, void *))slot;
    u.op = LKL_CTL_STATE; u.op_pad = 0; u.arg = &s;
    hdr()->boot_copyin = 0;
    CHECK_EQ(call(&ftd, &u), 0);
    CHECK_EQ(s.state, LKL_STATE_BOOTING);

    /* a process on another vector is not converted */
    fproc.p_sysent = foreign_vec;
    memset(&at, 0, sizeof(at)); at.size = sizeof(at);
    CHECK_EQ(ctl(LKL_CTL_ATTACH, &at), LKL_EINVAL);
    CHECK_EQ(n_lock, n_unlock);                                   /* released on the error path too */
    CHECK_EQ(fproc.p_sysent, foreign_vec);
    fproc.p_sysent = native_vec;
    CHECK_EQ(ctl(LKL_CTL_ATTACH, (void *)0), LKL_EINVAL);
    CHECK_EQ(lkl_keep.inflight, 0);
}

static void test_state_machine(void)
{
    struct lkl_ctl_halt_args h = { sizeof(h) };
    struct lkl_ctl_reset_args r = { sizeof(r) };
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    struct lkl_ctl_lifecycle_args lc;
    int k;

    fresh();
    CHECK_EQ(init_ok(), 0);
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);               /* BOOTING: not resettable */
    CHECK_EQ(ctl(LKL_CTL_BOOT, &r), LKL_EINVAL);               /* arg struct too small */
    CHECK_EQ(ctl(LKL_CTL_SPAWN, &r), LKL_ENXIO);                 /* no endpoints without an init path */
    CHECK_EQ(ctl(LKL_CTL_LOG_READ, &r), LKL_EINVAL);
    CHECK_EQ(ctl(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(state_of(), LKL_STATE_HALTED);
    CHECK_EQ(ctl(LKL_CTL_HALT, &h), 0);                         /* idempotent */
    CHECK_EQ(state_of(), LKL_STATE_HALTED);
    /* RESET refuses while anything is alive */
    for (k = 0; k < LKL_LIFE_COUNT; k++) {
        CHECK_EQ(test_op(LKL_CTL_TEST_LIFE, k, 1), 0);
        CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);
        CHECK_EQ(state_of(), LKL_STATE_HALTED);
        CHECK_EQ(test_op(LKL_CTL_TEST_LIFE, k, -1), 0);
    }
    /* A failed host init that left an unstarted thread behind (host_up stays 0 and the core is HALTED as 'never booted'): lifecycle accounting must still count
     * the pinned thread, so RESET and unload are refused until it has run and drained; RESET would zero the pinned host state under a live native thread. */
    k1_set_pinned_threads(1);
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.nkthread, 1);
    CHECK_EQ(lc.unload_ok, 0);
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);
    CHECK_EQ(state_of(), LKL_STATE_HALTED);
    k1_set_pinned_threads(0);
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.nkthread, 0);
    CHECK_EQ(lc.unload_ok, 1);
    lkl_keep.reset_active = 1;                                  /* a RESET already running */
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), LKL_EBUSY);
    lkl_keep.reset_active = 0;
    lkl_keep.inflight = 1;                                      /* another thread inside */
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);
    lkl_keep.inflight = 0;
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), 0);
    CHECK_EQ(state_of(), LKL_STATE_BOOTING);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.boot_generation, 1);
    CHECK_EQ(lkl_keep.init_state, 2);                           /* tables survive: no second INIT */
    CHECK(lkl_equal(&lkl_core_imports, &g_imp, sizeof(g_imp)));
    CHECK_EQ(lkl_keep.reset_active, 0);
    CHECK_EQ(lkl_keep.inflight, 0);
    {                                                           /* LKL_CTL_DMEMPOOL: a FreeBSD-target core has no pools (ENOSYS, before it reads its arguments); the op is in range, so it is not EINVAL */
        struct lkl_ctl_dmempool_args dp = { sizeof(dp) };

        dp.cmd = LKL_DMEMPOOL_QUERY;
        CHECK_EQ(ctl(LKL_CTL_DMEMPOOL, &dp), LKL_TARGET_DMEM_POOL ? 0 : LKL_ENOSYS);
    }

    /* DEAD: reports a reason; RESET allowed once drained */
    CHECK_EQ(test_op(LKL_CTL_TEST_SET_STATE, 0, LKL_STATE_RUNNING), 0);
    CHECK_EQ(test_op(LKL_CTL_TEST_DEAD, 0, 42), 0);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.state, LKL_STATE_DEAD);
    CHECK_EQ(s.dead_reason, 42);
    CHECK_EQ(test_op(LKL_CTL_TEST_DEAD, 0, 43), 0);              /* first reason sticks */
    ctl(LKL_CTL_STATE, &s);
    CHECK_EQ(s.dead_reason, 42);
    CHECK_EQ(test_op(LKL_CTL_TEST_LIFE, LKL_LIFE_KTHREAD, 1), 0);
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), LKL_EBUSY);                 /* DEAD but not drained */
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.unload_ok, 0);
    CHECK_EQ(lc.nkthread, 1);
    CHECK_EQ(test_op(LKL_CTL_TEST_LIFE, LKL_LIFE_KTHREAD, -1), 0);
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.unload_ok, 1);
    CHECK_EQ(ctl(LKL_CTL_RESET, &r), 0);
    CHECK_EQ(state_of(), LKL_STATE_BOOTING);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), 0);
    CHECK_EQ(s.boot_generation, 2);
    CHECK_EQ(s.dead_reason, 0);
    CHECK_EQ(lkl_keep.inflight, 0);
}

static void test_lifecycle(void)
{
    struct lkl_ctl_lifecycle_args lc;
    struct lkl_ctl_halt_args h = { sizeof(h) };
    struct lkl_ctl_attach_args at = { sizeof(at) };
    struct lkl_ctl_state_args s = { .size = sizeof(s) };
    struct lkl_ctl_init_args a = {0};
    int k;

    /* pre-INIT: unloadable; SEAL blocks a later INIT */
    fresh();
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_NONE);
    CHECK_EQ(lc.unload_ok, 1);
    CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_SEALED);
    CHECK_EQ(ctl(LKL_CTL_INIT, &g_args), LKL_ENXIO);
    CHECK_EQ(ctl(LKL_CTL_STATE, &s), LKL_ENXIO);
    CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), 0);                   /* already sealed: still unload_ok */
    CHECK_EQ(lifecycle(LKL_LC_UNSEAL, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_NONE);
    CHECK_EQ(lifecycle(LKL_LC_UNSEAL, &lc), LKL_EINVAL);        /* not sealed */
    CHECK_EQ(lifecycle(LKL_LC_SEAL | LKL_LC_UNSEAL, &lc), LKL_EINVAL);
    CHECK_EQ(lifecycle(0x80, &lc), LKL_EINVAL);
    CHECK_EQ(ctl(LKL_CTL_INIT, &g_args), 0);

    /* BOOTING, no BOOT: unloadable */
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_BOOTING);
    CHECK_EQ(lc.unload_ok, 1);
    /* every counter independently blocks SEAL */
    for (k = 0; k < LKL_LIFE_COUNT; k++) {
        test_op(LKL_CTL_TEST_LIFE, k, 1);
        CHECK_EQ(lifecycle(0, &lc), 0);
        CHECK_EQ(lc.unload_ok, 0);
        CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), LKL_EBUSY);
        CHECK_EQ(lc.state, LKL_STATE_BOOTING);                   /* nothing changed */
        test_op(LKL_CTL_TEST_LIFE, k, -1);
    }
    test_op(LKL_CTL_TEST_BOOTED, 0, 1);
    CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), LKL_EBUSY);            /* BOOT happened: halt first */
    test_op(LKL_CTL_TEST_BOOTED, 0, 0);
    lkl_keep.inflight += 1;                                      /* another thread inside the blob */
    CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), LKL_EBUSY);
    CHECK_EQ(lc.nin_blob, 1);
    CHECK_EQ(lkl_keep.state, LKL_STATE_BOOTING);
    lkl_keep.inflight -= 1;
    test_op(LKL_CTL_TEST_SET_STATE, 0, LKL_STATE_RUNNING);
    CHECK_EQ(lifecycle(0, &lc), 0);
    CHECK_EQ(lc.unload_ok, 0);                                   /* RUNNING is never unloadable */
    CHECK_EQ(ctl(LKL_CTL_HALT, &h), 0);
    CHECK_EQ(lifecycle(LKL_LC_SEAL, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_SEALED);
    CHECK_EQ(ctl(LKL_CTL_ATTACH, &at), LKL_ENXIO);               /* sealed: nothing attaches */
    CHECK_EQ(ctl(LKL_CTL_HALT, &h), LKL_ENXIO);
    CHECK_EQ(ctl(LKL_CTL_INIT, &a), LKL_ENXIO);
    CHECK_EQ(lifecycle(LKL_LC_UNSEAL, &lc), 0);
    CHECK_EQ(lc.state, LKL_STATE_HALTED);
    CHECK_EQ(state_of(), LKL_STATE_HALTED);
    CHECK_EQ(lkl_keep.inflight, 0);
}

void *k1_td(void) { return &ftd; }
void k1_fresh(void) { fresh(); if (init_ok() != 0) { failures++; printf("FAIL k1_fresh INIT\n"); } }
void k1_run(void);
void k1_log_only(void);
void k1_mocks_init(void);
void k1_net_halt_only(void);

int main(int argc, char **argv)
{
    k1_mocks_init();
    if (argc == 2 && strcmp(argv[1], "k1-net-halt") == 0) {
        k1_net_halt_only();
        printf("core_entry_host: %d checks, %d failures\n", checks, failures);
        return failures ? 1 : 0;
    }
#ifdef LKL_TEST_LOG_ONLY
    k1_log_only();
#else
    test_relocator();
    test_reset_image();
    test_gate();
    test_init_rejections();
    test_init_success();
    test_user_pointers();
    test_attach_and_vector_dispatch();
    test_state_machine();
    test_lifecycle();
    k1_run();
#endif
    printf("core_entry_host: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
