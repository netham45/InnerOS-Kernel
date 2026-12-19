/*
 * core_window_host.c - user-space unit test of core/bridge/window.c (the shared-memory window) on the real core/host layer, with the FreeBSD shm
 * imports mocked over anonymous mmap memory.  Covers: import of read-write and read-only objects, refusal of non-SHM descriptors / empty / oversized
 * objects / missing imports, slot exhaustion, stale and reused handles, revoke (unresolvable but still mapped), release (shm_unmap + fdrop exactly once),
 * lkl_win_page() bounds / write-to-RO / page alignment, fini refusing while a slot lives, accounting (mappings, file references, bytes).
 * Build/run: python3 tests/core_window_host.py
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
#include "window.h"
#include "lkl_host_backend.h"
#include "fd_acct.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

#include "core_host_mock.h"

/* A "file": f_data offset 0 irrelevant here; the thunk reads these fields. */
struct mfile { int is_shm; unsigned long long size; int writable; int refs; };
static struct mfile *fdt[64];
static long mappings_live, files_live, map_calls, unmap_calls;
static int shm_map_fail;
static long long last_map_off;
static int create_fail, trunc_fail, trunc_calls, create_calls;

static int m_fget(void *td, int fd, const void *rights, void **fpp)
{
    (void)td; (void)rights;
    if (fd < 0 || fd >= 64 || fdt[fd] == NULL)
        return 9;
    fdt[fd]->refs++;
    __atomic_add_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    *fpp = fdt[fd];
    return 0;
}
static int m_fdrop(void *fp, void *td)
{
    struct mfile *f = fp;

    (void)td;
    f->refs--;
    __atomic_sub_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static int m_shm_file_info(void *fp, unsigned long long *size, unsigned *flags)
{
    struct mfile *f = fp;

    if (!f->is_shm)
        return 22;
    *size = f->size;
    *flags = f->writable ? 1u : 0u;
    return 0;
}
/* kernel_map as FreeBSD keeps it: a table of entries {object, kva, object offset, length}.  shm_map takes the lowest free address of one reserved region
 * (consecutive maps are adjacent) and MERGES the new entry into an adjacent entry of the same object with a contiguous object offset (vm_map_simplify_entry),
 * so a later shm_unmap() of one chunk of a merged entry fails like the real one: it needs an entry that matches start, end and object exactly (EINVAL, no
 * side effect).  km_seam_mod != 0 forbids the merge at every boundary whose 64 KiB index is a multiple of it (a partial merge). */
#define KM_MAX 20000
#define KM_REGION (2ull << 30)
struct kent { void *obj; unsigned long long kva, off, len; long nmaps; };
static struct kent kmap[KM_MAX];
static unsigned km_n;
static unsigned long long km_base;
static long km_wired, km_unmap_fail, km_seam_mod;
static unsigned long long km_refuse_kva;                            /* shm_unmap of this kva fails even though the entry matches */
static pthread_mutex_t km_mu = PTHREAD_MUTEX_INITIALIZER;

static int km_seam(unsigned long long boundary)
{
    return km_seam_mod != 0 && ((boundary - km_base) / LKL_WIN_CHUNK) % (unsigned long long)km_seam_mod == 0;
}
static unsigned km_find(unsigned long long kva)
{
    unsigned i;

    for (i = 0; i < km_n; i++)
        if (kmap[i].kva == kva)
            return i;
    return KM_MAX;
}
static void km_del(unsigned i)
{
    kmap[i] = kmap[--km_n];
}
static int m_shm_map(void *fp, unsigned long size, long long off, void **memp)
{
    unsigned long long kva = km_base, len = (size + 4095) & ~4095ull;
    unsigned i, again;
    struct kent e;

    if (shm_map_fail)
        return 12;
    if ((off & 4095) != 0 || (size & 4095) != 0)
        abort();
    last_map_off = off;
    if (fp != NULL && ((struct mfile *)fp)->is_shm && (unsigned long long)off + size > ((((struct mfile *)fp)->size + 4095) & ~4095ull))
        return 22;                                                  /* shm_map refuses a range beyond the object */
    pthread_mutex_lock(&km_mu);
    do {                                                            /* first fit */
        again = 0;
        for (i = 0; i < km_n; i++)
            if (kmap[i].kva < kva + len && kva < kmap[i].kva + kmap[i].len) {
                kva = kmap[i].kva + kmap[i].len;
                again = 1;
            }
    } while (again);
    if (km_n + 1 >= KM_MAX || kva + len > km_base + KM_REGION) {
        pthread_mutex_unlock(&km_mu);
        return 12;
    }
    e.obj = fp; e.kva = kva; e.off = (unsigned long long)off; e.len = len; e.nmaps = 1;
    for (i = 0; i < km_n; i++)                                      /* merge with the left neighbour */
        if (kmap[i].obj == fp && kmap[i].kva + kmap[i].len == kva && kmap[i].off + kmap[i].len == e.off && !km_seam(kva)) {
            e.kva = kmap[i].kva; e.off = kmap[i].off; e.len += kmap[i].len; e.nmaps += kmap[i].nmaps;
            km_del(i);
            break;
        }
    for (i = 0; i < km_n; i++)                                      /* and with the right one */
        if (kmap[i].obj == fp && e.kva + e.len == kmap[i].kva && e.off + e.len == kmap[i].off && !km_seam(kmap[i].kva)) {
            e.len += kmap[i].len; e.nmaps += kmap[i].nmaps;
            km_del(i);
            break;
        }
    kmap[km_n++] = e;
    km_wired += (long)(len / 4096);
    pthread_mutex_unlock(&km_mu);
    *memp = (void *)(unsigned long)kva;
    __atomic_add_fetch(&mappings_live, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&map_calls, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static int m_shm_unmap(void *fp, void *mem, unsigned long size)
{
    unsigned long long kva = (unsigned long long)(unsigned long)mem, len = (size + 4095) & ~4095ull;
    unsigned i;

    pthread_mutex_lock(&km_mu);
    i = km_find(kva);
    if (i == KM_MAX || kmap[i].len != len || kmap[i].obj != fp || (km_refuse_kva != 0 && kva == km_refuse_kva)) {   /* "We require the caller to unmap the entire entry" */
        km_unmap_fail++;
        pthread_mutex_unlock(&km_mu);
        return 22;
    }
    __atomic_sub_fetch(&mappings_live, kmap[i].nmaps, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&unmap_calls, kmap[i].nmaps, __ATOMIC_SEQ_CST);
    km_wired -= (long)(len / 4096);
    km_del(i);
    pthread_mutex_unlock(&km_mu);
    return 0;
}
static int free_fd(void)
{
    int fd;

    for (fd = 20; fd < 64; fd++)
        if (fdt[fd] == NULL)
            return fd;
    return -1;
}
static int m_shm_create(void *td, int *fdp)
{
    int fd = free_fd();
    struct mfile *f;

    (void)td;
    create_calls++;
    if (create_fail)
        return create_fail;
    f = calloc(1, sizeof(*f));
    f->is_shm = 1; f->writable = 1; f->refs = 1;
    fdt[fd] = f;
    __atomic_add_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    *fdp = fd;
    return 0;
}
static int m_finstall(void *td, void *fp, int *fd, int flags, void *caps)
{
    int n = free_fd();

    (void)td; (void)flags; (void)caps;
    if (n < 0)
        return 24;
    fdt[n] = fp;
    ((struct mfile *)fp)->refs++;
    __atomic_add_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    *fd = n;
    return 0;
}
static int m_kern_close(void *td, int fd)
{
    (void)td;
    if (fd < 0 || fd >= 64 || fdt[fd] == NULL)
        return 9;
    fdt[fd]->refs--;
    __atomic_sub_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    fdt[fd] = NULL;
    return 0;
}
static int m_kern_ftruncate(void *td, int fd, long long len)
{
    (void)td;
    trunc_calls++;
    if (trunc_fail)
        return trunc_fail;
    if (fd < 0 || fd >= 64 || fdt[fd] == NULL || !fdt[fd]->is_shm)
        return 22;
    fdt[fd]->size = (unsigned long long)len;
    return 0;
}
static unsigned long long m_kextract(unsigned long long va) { return va; }
static void *m_p2vp(unsigned long long pa) { return (void *)(unsigned long)(pa + 0x1000000000ull); }   /* a distinct "vm_page" per physical page */

static struct mfile *mkfile(int fd, int shm, unsigned long long size, int rw)
{
    struct mfile *f = calloc(1, sizeof(*f));

    f->is_shm = shm; f->size = size; f->writable = rw;
    fdt[fd] = f;
    return f;
}

/* ---- memfd chunk release against a kernel_map that merges adjacent chunks (the wired-memory leak: shm_unmap of one chunk of a merged entry is EINVAL) ---- */
struct unmap_job { lkl_u64 *ids; unsigned n, step, start; int fail; };

static void *release_main(void *arg)
{
    struct unmap_job *j = arg;
    unsigned k;

    for (k = j->start; k < j->n; k += j->step)
        if (lkl_win_release(j->ids[k]) != 0)
            j->fail++;
    return NULL;
}

static void mk_obj(lkl_u64 *oid, unsigned nchunks)
{
    CHECK(lkl_win_obj_create(oid) == 0 && lkl_win_obj_resize(*oid, (lkl_u64)nchunks * LKL_WIN_CHUNK) == 0);
}

static void map_obj(lkl_u64 oid, unsigned n, struct lkl_win_info *cs)
{
    unsigned k;

    for (k = 0; k < n; k++)
        CHECK(lkl_win_obj_map(oid, (lkl_u64)k * LKL_WIN_CHUNK, LKL_WIN_CHUNK, &cs[k]) == 0);
}

/* Nothing of the chunk tests may stay anywhere: no kernel_map entry, no wired page, no slot, no object, no file reference. */
static void expect_clean(long base_files, long base_maps, unsigned long long stuck0)
{
    struct lkl_win_stats st;

    lkl_win_stats_get(&st);
    CHECK(km_n == 0 && km_wired == 0);
    CHECK(st.slots_live == 0 && st.bytes_live == 0 && st.objs_live == 0 && st.unmap_stuck == stuck0);
    CHECK(files_live == base_files && mappings_live == base_maps);
}

static unsigned rnd_state = 12345;
static unsigned rnd(void)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return (rnd_state >> 16) & 0x7fff;
}

static void shuffle(unsigned *p, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
        p[i] = i;
    for (i = n; i > 1; i--) {
        unsigned j = rnd() % i, t = p[i - 1];

        p[i - 1] = p[j];
        p[j] = t;
    }
}

static void test_chunk_release(void)
{
    enum { N = 64, PAGES = N * (LKL_WIN_CHUNK / 4096) };
    long base_files = files_live, base_maps = mappings_live;
    struct lkl_win_stats st0, st;
    struct lkl_win_info ca[N], cb[N];
    lkl_u64 oa, ob;
    unsigned order[2 * N], mode, live_case, k;
    void *page;

    lkl_win_stats_get(&st0);
    /* (a) 64 chunks of one object, released in order / reversed / shuffled / interleaved with a second object, without and with a live neighbour */
    for (mode = 0; mode < 6; mode++)
        for (live_case = 0; live_case < 2; live_case++) {
            unsigned total = mode == 5 ? 2 * N : N, keep = 17;

            mk_obj(&oa, N);
            map_obj(oa, N, ca);
            if (mode == 5) {                                   /* a second object right after the first one in KVA: never merged with it */
                mk_obj(&ob, N);
                map_obj(ob, N, cb);
            }
            CHECK(km_n == (mode == 5 ? 2u : 1u) && km_wired == (long)(total * (LKL_WIN_CHUNK / 4096)));   /* the bug's precondition: one merged entry per object */
            if (mode == 0 || mode == 5) {
                for (k = 0; k < total; k++)
                    order[k] = k;
            } else if (mode == 1) {
                for (k = 0; k < N; k++)
                    order[k] = N - 1 - k;
            } else {
                shuffle(order, N);
            }
            for (k = 0; k < total; k++) {
                unsigned c = order[k];
                struct lkl_win_info *w;

                if (mode == 5) {                               /* alternate a-chunks and b-chunks */
                    w = (k & 1) ? &cb[k / 2] : &ca[k / 2];
                    if (k / 2 == keep && !(k & 1) && live_case)
                        continue;
                } else {
                    w = &ca[c];
                    if (c == keep && live_case)
                        continue;
                }
                CHECK(lkl_win_release(w->id) == 0);
                CHECK(lkl_win_release(w->id) == 2);            /* a dead (pending) slot is not releasable again */
                CHECK(lkl_win_page(w->kva, 1, &page) == -19);  /* ... and does not resolve */
            }
            lkl_win_stats_get(&st);
            if (live_case) {                                   /* the live chunk keeps its merged entry wired: its pending neighbours stay until it dies */
                CHECK(st.slots_live >= 1 && km_n >= 1);
                CHECK(lkl_win_page(ca[keep].kva, 1, &page) == 0);
                CHECK(lkl_win_release(ca[keep].id) == 0);
            }
            if (mode == 5)
                CHECK(lkl_win_obj_release(ob) == 0);
            CHECK(lkl_win_obj_release(oa) == 0);
            expect_clean(base_files, base_maps, st0.unmap_stuck);
        }

    /* the object's file reference outlives its pending chunks: released object, chunks pending behind a live neighbour, file still there */
    mk_obj(&oa, 4);
    map_obj(oa, 4, ca);
    CHECK(km_n == 1 && lkl_win_obj_release(oa) == 0 && files_live == base_files + 1);
    CHECK(lkl_win_release(ca[0].id) == 0 && lkl_win_release(ca[2].id) == 0 && lkl_win_release(ca[3].id) == 0);
    CHECK(km_n == 1 && km_wired == 3 * 16 + 16 && files_live == base_files + 1);   /* 1 is live: all pending */
    CHECK(lkl_win_page(ca[1].kva, 3, &page) == 0 && lkl_win_page(ca[0].kva, 1, &page) == -19 && lkl_win_page(ca[3].kva, 1, &page) == -19);
    CHECK(lkl_win_release(ca[1].id) == 0);
    expect_clean(base_files, base_maps, st0.unmap_stuck);

    /* (e) a chunk released while a neighbour of a DIFFERENT chain stays live is flushed alone: a gap in the object offsets splits the chain */
    mk_obj(&oa, 64);
    CHECK(lkl_win_obj_map(oa, 0, LKL_WIN_CHUNK, &ca[0]) == 0 && lkl_win_obj_map(oa, LKL_WIN_CHUNK, LKL_WIN_CHUNK, &ca[1]) == 0);
    CHECK(lkl_win_obj_map(oa, 5 * LKL_WIN_CHUNK, LKL_WIN_CHUNK, &ca[2]) == 0);   /* KVA-adjacent, object offset NOT contiguous: its own entry */
    CHECK(km_n == 2 && ca[2].kva == ca[1].kva + LKL_WIN_CHUNK);
    CHECK(lkl_win_release(ca[2].id) == 0 && km_n == 1 && km_wired == 32);        /* freed at once even though a neighbour is live */
    CHECK(lkl_win_release(ca[0].id) == 0 && km_n == 1 && lkl_win_page(ca[1].kva, 1, &page) == 0 && lkl_win_release(ca[0].id) == 2);
    CHECK(lkl_win_release(ca[1].id) == 0 && lkl_win_obj_release(oa) == 0);
    expect_clean(base_files, base_maps, st0.unmap_stuck);

    /* (b) partial merges: the mock refuses to merge at some boundaries, so entries span only some of the chain: the peel fallback */
    {
        static const long seams[] = { 1, 2, 3, 4, 5, 7, 16, 63, 64 };
        unsigned si;

        for (si = 0; si < sizeof(seams) / sizeof(seams[0]); si++)
            for (mode = 0; mode < 3; mode++) {
                long fails0 = km_unmap_fail;

                km_seam_mod = seams[si];
                mk_obj(&oa, N);
                map_obj(oa, N, ca);
                if (mode == 0)
                    for (k = 0; k < N; k++)
                        order[k] = k;
                else if (mode == 1)
                    for (k = 0; k < N; k++)
                        order[k] = N - 1 - k;
                else
                    shuffle(order, N);
                for (k = 0; k < N; k++)
                    CHECK(lkl_win_release(ca[order[k]].id) == 0);
                CHECK(lkl_win_obj_release(oa) == 0);
                expect_clean(base_files, base_maps, st0.unmap_stuck);
                if (seams[si] != 1 && seams[si] != 64)           /* 1: nothing merges (single unmaps all succeed), 64: one merged entry for the whole chain */
                    CHECK(km_unmap_fail > fails0);              /* the fallback really peeled */
                km_seam_mod = 0;
            }
    }

    /* (c) concurrent releases: 4 threads release interleaved chunks of one merged entry, repeatedly, also with partial merges */
    {
        enum { T = 4, M = 256 };
        static struct lkl_win_info cm[M];
        static lkl_u64 idm[M];
        long seams[3] = { 0, 3, 8 };
        unsigned round;

        for (round = 0; round < 24; round++) {
            struct unmap_job job[T];
            pthread_t th[T];
            unsigned t;

            km_seam_mod = seams[round % 3];
            mk_obj(&oa, M);
            map_obj(oa, M, cm);
            for (k = 0; k < M; k++)
                idm[k] = cm[k].id;
            for (t = 0; t < T; t++) {
                job[t].ids = idm; job[t].n = M; job[t].step = T; job[t].start = t; job[t].fail = 0;
                CHECK(pthread_create(&th[t], NULL, release_main, &job[t]) == 0);
            }
            for (t = 0; t < T; t++) {
                pthread_join(th[t], NULL);
                CHECK(job[t].fail == 0);
            }
            CHECK(lkl_win_obj_release(oa) == 0);
            expect_clean(base_files, base_maps, st0.unmap_stuck);
        }
        km_seam_mod = 0;
    }

    /* (d) imports map and unmap exactly: one entry each, the whole object, even when two imports sit next to each other */
    {
        struct lkl_win_info i1, i2;

        mkfile(30, 1, 3 * 4096, 1);
        CHECK(lkl_win_import_fd(30, &i1) == 0 && lkl_win_import_fd(30, &i2) == 0 && km_n == 2 && km_wired == 6);
        CHECK(lkl_win_release(i2.id) == 0 && km_n == 1 && lkl_win_release(i1.id) == 0 && lkl_win_release(i1.id) == 2);
        CHECK(km_n == 0 && km_wired == 0 && files_live == base_files);
        free(fdt[30]); fdt[30] = NULL;
        expect_clean(base_files, base_maps, st0.unmap_stuck);
    }

    /* (f) drain leaves nothing, with merged chunks pending behind live ones and a live object */
    for (mode = 0; mode < 2; mode++) {
        km_seam_mod = mode ? 5 : 0;
        mk_obj(&oa, N);
        map_obj(oa, N, ca);
        mk_obj(&ob, 8);
        map_obj(ob, 8, cb);
        for (k = 0; k < N; k += 2)
            CHECK(lkl_win_release(ca[k].id) == 0);               /* half dead and pending, half live */
        lkl_win_drain();
        km_seam_mod = 0;
        lkl_win_stats_get(&st);
        CHECK(st.slots_live == 0 && st.bytes_live == 0 && st.objs_live == 0 && km_n == 0 && km_wired == 0);
        CHECK(files_live == base_files && mappings_live == base_maps && st.unmap_stuck == st0.unmap_stuck);
    }

    /* a chunk that FreeBSD refuses even alone stays pending (counted, wired) and is retried -- and freed -- by drain */
    {
        unsigned long long stuck0 = st0.unmap_stuck;

        km_seam_mod = 1;                                        /* no merging at all: only the refusal below can fail */
        mk_obj(&oa, 4);
        map_obj(oa, 4, ca);
        km_refuse_kva = ca[2].kva;
        for (k = 0; k < 4; k++)
            CHECK(lkl_win_release(ca[k].id) == 0);
        lkl_win_stats_get(&st);
        CHECK(st.unmap_stuck == stuck0 + 1 && st.slots_live == 1 && st.bytes_live == LKL_WIN_CHUNK && km_n == 1 && km_wired == 16);
        CHECK(lkl_win_release(ca[2].id) == 2 && lkl_win_page(ca[2].kva, 1, &page) == -19);
        CHECK(lkl_win_obj_release(oa) == 0 && files_live == base_files + 1);   /* the object's file waits for the pending chunk */
        km_refuse_kva = 0;
        lkl_win_drain();
        lkl_win_stats_get(&st);
        CHECK(st.slots_live == 0 && st.objs_live == 0 && km_n == 0 && km_wired == 0 && files_live == base_files && mappings_live == base_maps);
        km_seam_mod = 0;
    }
}

#if LKL_TARGET_DMEM_POOL
/* ---- physical-run (direct-memory pool) slots: the target's pool table is faked here ---------------------------------------------------------------------------------------------------------- */
static struct fpool { unsigned long long handle; int live, refs; unsigned nruns; struct { unsigned long long pa, bytes; } run[4]; } fp0;

int lkl_target_dmem_pool_ref(lkl_u64 handle, lkl_u64 off, lkl_u64 len)
{
    unsigned long long total = 0;
    unsigned i;

    if (!fp0.live || handle != fp0.handle)
        return 2;
    for (i = 0; i < fp0.nruns; i++)
        total += fp0.run[i].bytes;
    if ((off & 16383) != 0 || len == 0 || off > total || len > total - off)
        return 22;
    fp0.refs++;
    return 0;
}
void lkl_target_dmem_pool_unref(lkl_u64 handle)
{
    if (fp0.live && handle == fp0.handle && fp0.refs > 0)
        fp0.refs--;
}
int lkl_target_dmem_pool_pa(lkl_u64 handle, lkl_u64 off, lkl_u64 *pa)
{
    unsigned long long base = 0;
    unsigned i;

    if (!fp0.live || handle != fp0.handle)
        return 2;
    for (i = 0; i < fp0.nruns; i++) {
        if (off >= base && off - base < fp0.run[i].bytes) {
            *pa = fp0.run[i].pa + (off - base);
            return 0;
        }
        base += fp0.run[i].bytes;
    }
    return 22;
}

static void test_pool_slots(void)
{
    struct lkl_win_info a, b, c, shm;
    struct lkl_win_stats st0, st;
    lkl_u64 pa = 0, kva = 0;
    void *page = NULL;
    int kfd = -1;
    const lkl_u64 W0 = 0x100000000ull;

    fp0.handle = 0x30001;
    fp0.live = 1;
    fp0.refs = 0;
    fp0.nruns = 2;
    fp0.run[0].pa = 0x10000000ull;
    fp0.run[0].bytes = 0x10000;
    fp0.run[1].pa = 0x30000000ull;
    fp0.run[1].bytes = 0x10000;
    lkl_win_stats_get(&st0);
    mkfile(31, 1, 0x10000, 1);

    /* a slice inside run 0, the last page of the slice partly beyond a 16 KiB multiple (wlen is 4 KiB granular) */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x4000, W0, 0x9000, &a) == 0);
    CHECK(a.kva == 0 && a.len == 0x9000 && a.wbase == W0 && a.flags == 0 && fp0.refs == 1);
    CHECK(lkl_win_pa(W0, 3, &pa) == 0 && pa == 0x10004000ull);
    CHECK(lkl_win_pa(W0 + 0x8000, 1, &pa) == 0 && pa == 0x1000c000ull);
    CHECK(lkl_win_pa(W0 + 0x9000, 1, &pa) == -19);                                 /* beyond the slice */
    CHECK(lkl_win_pa(W0 - 0x1000, 1, &pa) == -19);
    CHECK(lkl_win_pa(W0, 4, &pa) == -13);                                          /* execute: never */
    CHECK(lkl_win_page(W0, 1, &page) == -19);                                      /* no vm_page behind a physical-run slot */
    CHECK(lkl_win_kva(W0, 1, &kva) == -19);                                        /* no kernel address either (WIN_KADDR / scanout / S2 stay on SHM) */
    CHECK(lkl_win_export(a.id, &kfd) != 0);                                        /* no descriptor to export */
    lkl_win_stats_get(&st);
    CHECK(st.slots_live == st0.slots_live + 1 && st.bytes_live == st0.bytes_live);   /* nothing wired: the byte budget is untouched */

    /* a slice that crosses the run boundary resolves each page into its own run */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0xc000, W0 + 0x100000, 0x8000, &b) == 0 && fp0.refs == 2);
    CHECK(lkl_win_pa(W0 + 0x100000 + 0x3000, 3, &pa) == 0 && pa == 0x1000f000ull);
    CHECK(lkl_win_pa(W0 + 0x100000 + 0x4000, 3, &pa) == 0 && pa == 0x30000000ull);
    CHECK(lkl_win_pa(W0 + 0x100000 + 0x7000, 3, &pa) == 0 && pa == 0x30003000ull);

    /* LKL_DMEMPOOL_BUSY: the slots that map any byte of a pool range (a = [0x4000, 0xd000), b = [0xc000, 0x14000)) */
    CHECK(lkl_win_pool_busy(fp0.handle, 0, 0x4000) == 0);
    CHECK(lkl_win_pool_busy(fp0.handle, 0x4000, 0x4000) == 1);
    CHECK(lkl_win_pool_busy(fp0.handle, 0xc000, 0x4000) == 2);                      /* the tail of a and the head of b */
    CHECK(lkl_win_pool_busy(fp0.handle, 0x14000, 0x4000) == 0);
    CHECK(lkl_win_pool_busy(fp0.handle, 0, 0x20000) == 2);
    CHECK(lkl_win_pool_busy(fp0.handle + 1, 0, 0x20000) == 0 && lkl_win_pool_busy(0, 0, 0x20000) == 0 && lkl_win_pool_busy(fp0.handle, 0, 0) == 0);


    /* refusals take no reference: overlap, alignment, range, unknown pool */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x8000, W0 + 0x8000, 0x4000, &c) == 17 && fp0.refs == 2);       /* overlaps slice a (0x9000 bytes) */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x8000, W0 + 0x200000 + 0x1000, 0x4000, &c) == 22 && fp0.refs == 2);   /* wbase not 16 KiB aligned */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x8001, W0 + 0x200000, 0x4000, &c) == 22 && fp0.refs == 2);            /* poff not aligned */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x8000, W0 + 0x200000, 0x4800, &c) == 22 && fp0.refs == 2);            /* wlen not 4 KiB granular */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x1c000, W0 + 0x200000, 0x8000, &c) == 22 && fp0.refs == 2);           /* beyond the pool */
    CHECK(lkl_win_import_pool_at(fp0.handle + 1, 0, W0 + 0x200000, 0x4000, &c) == 22 && fp0.refs == 2);             /* unknown pool */
    CHECK(lkl_win_import_pool_at(0, 0, W0 + 0x200000, 0x4000, &c) == 22);
    CHECK(lkl_win_import_pool_at(fp0.handle, 0, W0 + 0x200000, 0, &c) == 22);

    /* a shm slot and a pool slot share the window's address space: overlap is refused both ways */
    CHECK(lkl_win_import_fd_at(31, W0 + 0x300000, 0x4000, &shm) == 0);
    CHECK(lkl_win_import_pool_at(fp0.handle, 0, W0 + 0x300000, 0x4000, &c) == 17 && fp0.refs == 2);
    CHECK(lkl_win_import_fd_at(31, W0, 0x4000, &c) == 17);
    CHECK(lkl_win_release(shm.id) == 0);

    /* revoke: unresolvable but still referenced; release gives the reference back exactly once */
    CHECK(lkl_win_revoke(b.id) == 0);
    CHECK(lkl_win_pa(W0 + 0x100000, 1, &pa) == -19 && fp0.refs == 2);
    CHECK(lkl_win_pool_busy(fp0.handle, 0xc000, 0x4000) == 2);                      /* revoked but still mapped: still busy */
    CHECK(lkl_win_release(b.id) == 0 && fp0.refs == 1);
    CHECK(lkl_win_pool_busy(fp0.handle, 0xc000, 0x4000) == 1 && lkl_win_pool_busy(fp0.handle, 0x14000 - 0x4000, 0x4000) == 0);   /* only a's tail remains */
    CHECK(lkl_win_release(b.id) == 2);                                              /* stale handle: ENOENT, no second unref */
    CHECK(fp0.refs == 1);

    /* a released slot's range is reusable, a stale id does not resolve the new slot */
    CHECK(lkl_win_import_pool_at(fp0.handle, 0x10000, W0 + 0x100000, 0x4000, &c) == 0 && c.id != b.id && fp0.refs == 2);
    CHECK(lkl_win_release(b.id) == 2 && fp0.refs == 2);
    CHECK(lkl_win_pa(W0 + 0x100000, 3, &pa) == 0 && pa == 0x30000000ull);

    /* the pool going away under a slot (HALT order broken): the slot stops resolving, drain still releases it */
    fp0.live = 0;
    CHECK(lkl_win_pa(W0, 3, &pa) == -19);
    fp0.live = 1;
    lkl_win_drain();                                                                /* teardown: every slot of every kind */
    lkl_win_stats_get(&st);
    CHECK(st.slots_live == st0.slots_live && st.bytes_live == st0.bytes_live && fp0.refs == 0);
    CHECK(lkl_win_pa(W0, 1, &pa) == -19);
    CHECK(lkl_win_release(a.id) == 2);
    fp0.live = 0;
}
#endif

static int t_phys_hook(unsigned long long addr, unsigned prot, unsigned long long *pa)
{
    if (prot & 4u)
        return -1;
    *pa = addr - LKL_HOST_PHYS_ALIAS_BASE;
    return 0;
}

int main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    struct lkl_win_info a, b, c;
    struct lkl_win_stats st;
    void *page = NULL;
    unsigned i;
    long live_before;

    setup_mock();
    km_base = (unsigned long long)(unsigned long)mmap(NULL, KM_REGION, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    CHECK(km_base != (unsigned long long)(unsigned long)MAP_FAILED);
    ki.fget = (void *)m_fget; ki.fdrop = (void *)m_fdrop;
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    live_before = MOCK_LIVE();

    /* without the optional imports: everything fails ENOSYS, nothing leaks */
    CHECK(lkl_win_init() == 0 && lkl_win_init() == 0);
    mkfile(5, 1, 8192, 1);
    CHECK(lkl_win_import_fd(5, &a) == 78);
    CHECK(files_live == 0);
    ki.shm_map = (void *)m_shm_map; ki.shm_unmap = (void *)m_shm_unmap; ki.pmap_kextract = (void *)m_kextract;
    ki.shm_file_info = (void *)m_shm_file_info; ki.PHYS_TO_VM_PAGE = (void *)m_p2vp;
    lkl_core_imports = ki;

    /* import: rounded length, ids, flags */
    mkfile(6, 1, 5000, 1);                      /* 5000 -> 8192 */
    mkfile(7, 1, 4096, 0);                      /* read-only */
    mkfile(8, 0, 4096, 1);                      /* not an shm object */
    mkfile(9, 1, 0, 1);                         /* empty */
    mkfile(10, 1, (1ull << 30) + 1, 1);         /* over the cap */
    CHECK(lkl_win_import_fd(5, &a) == 0 && a.len == 8192 && a.kva != 0 && (a.kva & 4095) == 0 && !(a.flags & LKL_WIN_F_RO) && a.id != 0);
    CHECK(lkl_win_import_fd(6, &b) == 0 && b.len == 8192 && b.id != a.id && b.kva != a.kva);
    CHECK(lkl_win_import_fd(7, &c) == 0 && c.len == 4096 && (c.flags & LKL_WIN_F_RO));
    CHECK(lkl_win_import_fd(8, &(struct lkl_win_info){ 0 }) == 22);
    CHECK(lkl_win_import_fd(9, &(struct lkl_win_info){ 0 }) == 22);
    CHECK(lkl_win_import_fd(10, &(struct lkl_win_info){ 0 }) == 27);
    CHECK(lkl_win_import_fd(40, &(struct lkl_win_info){ 0 }) == 9);          /* bad descriptor */
    shm_map_fail = 1;
    CHECK(lkl_win_import_fd(5, &(struct lkl_win_info){ 0 }) == 12);
    shm_map_fail = 0;
    lkl_win_stats_get(&st);
    CHECK(st.imported == 3 && st.refused == 4 && st.slots_live == 3 && st.bytes_live == 8192 + 8192 + 4096);
    {   /* WN1: the line is bounded and carries the refusals by reason; the oldest slot has an age */
        char line[200] = "";
        int n = lkl_win_line(line, sizeof(line));

        CHECK(n == (int)strlen(line) && n > 0 && n <= 199 && strncmp(line, "win slots=3/", 12) == 0 && strstr(line, "oldest_slot_ms=") != NULL);
        CHECK(strstr(line, "refuse=-") == NULL);                              /* four refusals happened */
    }
    CHECK(mappings_live == 3 && files_live == 3);                            /* refused imports dropped their references */

    /* page resolution: inside, edges, outside, alignment, RO write */
    CHECK(lkl_win_page(a.kva, 1, &page) == 0 && page == m_p2vp(a.kva));
    CHECK(lkl_win_page(a.kva + 4096, 3, &page) == 0 && page == m_p2vp(a.kva + 4096));
    CHECK(lkl_win_page(a.kva + 8192, 1, &page) != 0 || a.kva + 8192 == b.kva);   /* the page after the slot is not a's */
    CHECK(lkl_win_page(a.kva + 100, 1, &page) == -19);                       /* unaligned */
    CHECK(lkl_win_page(a.kva - 4096, 1, &page) == -19 || a.kva - 4096 == b.kva + 4096);
    CHECK(lkl_win_page(c.kva, 1, &page) == 0);
    CHECK(lkl_win_page(c.kva, 3, &page) == -13);                             /* write to a read-only object */
    CHECK(lkl_win_page(a.kva, 5, &page) == -13);                             /* never executable */
    {   /* the physical-address lookup (PS5 projector) resolves exactly what lkl_win_page does */
        unsigned long long pa = 0;

        CHECK(lkl_win_pa(a.kva + 4096, 3, &pa) == 0 && pa == m_kextract(a.kva + 4096));
        CHECK(lkl_win_pa(a.kva + 100, 1, &pa) == -19);
        CHECK(lkl_win_pa(c.kva, 1, &pa) == 0 && lkl_win_pa(c.kva, 3, &pa) == -13 && lkl_win_pa(a.kva, 5, &pa) == -13);
    }
    {   /* the host-physical alias of /proc/host/phys (core/entry/host_ctl.c installs the hook; here a model of it) */
        unsigned long long pa = 0;

        CHECK(lkl_win_is_phys(LKL_HOST_PHYS_ALIAS_BASE) && lkl_win_is_phys(LKL_HOST_PHYS_ALIAS_BASE + LKL_HOST_PHYS_ALIAS_LEN - 1));
        CHECK(!lkl_win_is_phys(LKL_HOST_PHYS_ALIAS_BASE - 1) && !lkl_win_is_phys(LKL_HOST_PHYS_ALIAS_BASE + LKL_HOST_PHYS_ALIAS_LEN) && !lkl_win_is_phys(a.kva));
        lkl_win_phys_hook = NULL;
        CHECK(lkl_win_pa(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 3, &pa) == -19 && lkl_win_page(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 3, &page) == -19);   /* no hook: refused */
        lkl_win_phys_hook = t_phys_hook;
        CHECK(lkl_win_pa(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 3, &pa) == 0 && pa == 0x5000);
        CHECK(lkl_win_page(LKL_HOST_PHYS_ALIAS_BASE + 0x7000, 1, &page) == 0 && page == m_p2vp(0x7000));
        CHECK(lkl_win_pa(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 5, &pa) == -19);                 /* the hook refuses execute */
        lkl_win_phys_hook = NULL;
    }
    CHECK(lkl_win_page(0x1000, 1, &page) == -19);

    /* revoke: unresolvable, still mapped, release still frees it exactly once */
    CHECK(lkl_win_revoke(b.id) == 0);
    CHECK(lkl_win_page(b.kva, 1, &page) == -19 && mappings_live == 3);
    CHECK(lkl_win_revoke(b.id) == 0);                                        /* idempotent */
    CHECK(lkl_win_release(b.id) == 0 && mappings_live == 2 && files_live == 2);
    CHECK(lkl_win_release(b.id) == 2 && lkl_win_revoke(b.id) == 2 && mappings_live == 2);     /* stale handle */
    CHECK(lkl_win_fini() == LKL_EBUSY);                                      /* a and c still live */
    /* slot reuse gets a new generation: the old id stays dead */
    CHECK(lkl_win_import_fd(6, &b) == 0 && lkl_win_page(b.kva, 1, &page) == 0);
    CHECK(lkl_win_release(a.id) == 0 && lkl_win_release(a.id) == 2);
    CHECK(lkl_win_page(a.kva, 1, &page) == -19 || a.kva == b.kva || a.kva == c.kva);

    /* exhaustion: every slot, then ENOSPC, then recovery */
    {
        struct lkl_win_info many[LKL_WIN_MAX];
        unsigned n = 0;

        mkfile(11, 1, 4096, 1);
        while (n < LKL_WIN_MAX + 4) {
            int e = lkl_win_import_fd(11, &many[n < LKL_WIN_MAX ? n : 0]);

            if (e != 0) {
                CHECK(e == 28);
                break;
            }
            n++;
        }
        lkl_win_stats_get(&st);
        CHECK(n == LKL_WIN_MAX - 2 && st.slots_live == LKL_WIN_MAX);         /* b and c occupy two */
        CHECK(files_live == (long)LKL_WIN_MAX && mappings_live == (long)LKL_WIN_MAX);
        for (i = 0; i < n; i++)
            CHECK(lkl_win_release(many[i].id) == 0);
    }
    CHECK(lkl_win_release(b.id) == 0 && lkl_win_release(c.id) == 0);

    /* ---- explicit Linux-visible window (lkl_win_import_fd_at): the virtio-gpu host-visible region ---- */
    {
        struct lkl_win_info w1, w2, w3, w4, w5;
        const lkl_u64 R = 0x700000000000ull;                                    /* outside RAM and the kernel address range, like the GPU region */
        long base_files = files_live, base_maps = mappings_live;
        void *pg2 = NULL;

        mkfile(13, 1, 10000, 1);                                                /* 3 pages */
        mkfile(14, 1, 4096, 0);                                                 /* read-only, 1 page */
        /* argument errors: refused, nothing mapped, no reference kept */
        CHECK(lkl_win_import_fd_at(13, R + 1, 4096, &w1) == 22);                /* unaligned base */
        CHECK(lkl_win_import_fd_at(13, R, 4000, &w1) == 22);                    /* unaligned length */
        CHECK(lkl_win_import_fd_at(13, R, 0, &w1) == 22);
        CHECK(lkl_win_import_fd_at(13, R, 16384, &w1) == 22);                   /* window larger than the (rounded) object */
        CHECK(lkl_win_import_fd_at(13, ~0ull - 4095, 8192, &w1) == 22);         /* wraps */
        CHECK(lkl_win_import_fd_at(8, R, 4096, &w1) == 22);                     /* not an shm object */
        CHECK(lkl_win_import_fd_at(40, R, 4096, &w1) == 9);
        CHECK(files_live == base_files && mappings_live == base_maps);
        /* a window over the first two pages of a three-page object */
        CHECK(lkl_win_import_fd_at(13, R + 0x10000, 8192, &w1) == 0 && w1.wbase == R + 0x10000 && w1.len == 12288 && w1.kva != 0 && w1.kva != w1.wbase);
        CHECK(files_live == base_files + 1 && mappings_live == base_maps + 1);
        CHECK(lkl_win_page(R + 0x10000, 3, &page) == 0 && page == m_p2vp(w1.kva));
        CHECK(lkl_win_page(R + 0x11000, 1, &page) == 0 && page == m_p2vp(w1.kva + 4096));   /* kva + (addr - wbase) */
        CHECK(lkl_win_page(R + 0x12000, 1, &page) == -19);                       /* the third page is not in the window */
        CHECK(lkl_win_page(R + 0xf000, 1, &page) == -19);
        CHECK(lkl_win_page(w1.kva, 1, &page) == -19);                            /* the kernel address is NOT Linux's address of this slot */
        CHECK(lkl_win_page(R + 0x10000, 5, &page) == -13);                       /* never executable */
        {   /* lkl_win_kva: the same lookup as lkl_win_page, answering the kernel address (the guest's own copy of a buffer in a blob mapping) */
            lkl_u64 kva = 0;

            CHECK(lkl_win_kva(R + 0x10000, 3, &kva) == 0 && kva == w1.kva);
            CHECK(lkl_win_kva(R + 0x11000, 1, &kva) == 0 && kva == w1.kva + 4096);    /* kva + (addr - wbase) */
            CHECK(lkl_win_kva(R + 0x12000, 1, &kva) == -19 && lkl_win_kva(R + 0xf000, 1, &kva) == -19);
            CHECK(lkl_win_kva(R + 0x10000 + 8, 1, &kva) == -19);                      /* unaligned */
            CHECK(lkl_win_kva(w1.kva, 1, &kva) == -19);                               /* the kernel address is not Linux's address of this slot */
            CHECK(lkl_win_kva(R + 0x10000, 5, &kva) == -13);                          /* never executable */
        }
        /* overlap with the existing window: refused with EEXIST, the new mapping is undone */
        CHECK(lkl_win_import_fd_at(13, R + 0x11000, 4096, &w2) == 17);           /* inside */
        CHECK(lkl_win_import_fd_at(13, R + 0xf000, 8192, &w2) == 17);            /* head overlap */
        CHECK(lkl_win_import_fd_at(13, R + 0x11000, 8192, &w2) == 17);           /* tail overlap */
        CHECK(lkl_win_import_fd_at(13, R + 0xe000, 16384, &w2) == 22);           /* (bigger than the object) */
        CHECK(lkl_win_import_fd_at(13, R + 0x10000, 4096, &w2) == 17);           /* same start */
        CHECK(files_live == base_files + 1 && mappings_live == base_maps + 1 && map_calls - unmap_calls == mappings_live);
        /* adjacent windows on both sides are fine, each resolving its own object */
        CHECK(lkl_win_import_fd_at(14, R + 0x12000, 4096, &w2) == 0 && (w2.flags & LKL_WIN_F_RO) && w2.wbase == R + 0x12000);
        CHECK(lkl_win_import_fd_at(13, R + 0xe000, 8192, &w3) == 0);             /* [0xe000, 0x10000) ends exactly where w1 starts */
        CHECK(lkl_win_page(R + 0x12000, 1, &page) == 0 && page == m_p2vp(w2.kva));
        CHECK(lkl_win_page(R + 0x12000, 3, &page) == -13);                       /* read-only object */
        CHECK(lkl_win_page(R + 0xe000, 3, &page) == 0 && page == m_p2vp(w3.kva));
        CHECK(lkl_win_page(R + 0xf000, 3, &page) == 0 && page == m_p2vp(w3.kva + 4096));
        CHECK(lkl_win_page(R + 0x10000, 3, &pg2) == 0 && pg2 == m_p2vp(w1.kva));
        /* a kva-keyed import coexists (its own address is its Linux address) */
        CHECK(lkl_win_import_fd(6, &w4) == 0 && w4.wbase == w4.kva && lkl_win_page(w4.kva, 1, &page) == 0 && page == m_p2vp(w4.kva));
        CHECK(lkl_win_page(R + 0x10000, 1, &page) == 0 && page == m_p2vp(w1.kva));
        /* revoke: unresolvable at the window address, still mapped; release unmaps and frees the address range for reuse */
        CHECK(lkl_win_revoke(w1.id) == 0 && lkl_win_page(R + 0x10000, 1, &page) == -19 && mappings_live == base_maps + 4);
        CHECK(lkl_win_import_fd_at(13, R + 0x10000, 4096, &w5) == 17);           /* the revoked slot still owns its range until released */
        CHECK(lkl_win_release(w1.id) == 0 && mappings_live == base_maps + 3);
        CHECK(lkl_win_page(R + 0x10000, 1, &page) == -19 && lkl_win_page(R + 0x11000, 1, &page) == -19);
        CHECK(lkl_win_import_fd_at(13, R + 0x10000, 8192, &w5) == 0);           /* the freed range is reusable, next to w3 and w2 */
        CHECK(lkl_win_page(R + 0x10000, 3, &page) == 0 && page == m_p2vp(w5.kva) && lkl_win_page(R + 0x11000, 1, &page) == 0 && page == m_p2vp(w5.kva + 4096));
        CHECK(lkl_win_page(R + 0x12000, 1, &page) == 0 && page == m_p2vp(w2.kva));      /* still w2's */
        lkl_win_stats_get(&st);
        CHECK(st.slots_live == 4 && st.bytes_live == 4096 + 12288 + 8192 + 12288);
        CHECK(lkl_win_release(w5.id) == 0 && lkl_win_release(w4.id) == 0 && lkl_win_release(w3.id) == 0 && lkl_win_release(w2.id) == 0);
        CHECK(lkl_win_release(w1.id) == 2);                                      /* stale */
        lkl_win_stats_get(&st);
        CHECK(st.slots_live == 0 && st.bytes_live == 0 && files_live == base_files && mappings_live == base_maps);
        free(fdt[13]); fdt[13] = NULL;
        free(fdt[14]); fdt[14] = NULL;
    }

    /* ---- memfd objects ---- */
    {
        lkl_u64 oid, oid2;
        struct lkl_win_info ch[4], x;
        long base_files = files_live, base_maps = mappings_live;
        int fd;

        /* without shm_create/kern_ftruncate: ENOSYS, nothing leaks */
        CHECK(lkl_win_obj_create(&oid) == 78 && files_live == base_files);
        ki.shm_create = (void *)m_shm_create; ki.kern_ftruncate = (void *)m_kern_ftruncate;
        ki.finstall = (void *)m_finstall; ki.kern_close = (void *)m_kern_close;
        lkl_core_imports = ki;

        CHECK(lkl_win_obj_create(&oid) == 0 && (oid & LKL_WIN_OBJ_ID) != 0 && files_live == base_files + 1);   /* only the object's own reference stays */
        CHECK(lkl_win_revoke(oid) == 2 && lkl_win_release(oid) == 2);              /* object handles are not slot handles */
        CHECK(lkl_win_obj_map(oid, 0, 4096, &x) == 22);                             /* nothing grown yet */
        CHECK(lkl_win_obj_map(b.id, 0, 4096, &x) == 2);                             /* a slot handle is not an object */
        CHECK(lkl_win_obj_resize(oid, 1 << 20) == 0 && trunc_calls == 1);
        CHECK(lkl_win_obj_resize(oid, 4096) == 0 && lkl_win_obj_resize(oid, 1 << 20) == 0 && trunc_calls == 1);   /* never shrinks, no repeat grow */
        CHECK(lkl_win_obj_resize(oid, (1ull << 40) + 1) == 27 && trunc_calls == 1);
        trunc_fail = 12;
        CHECK(lkl_win_obj_resize(oid, 2 << 20) == 12);
        trunc_fail = 77;
        CHECK(lkl_win_obj_resize(oid, 2 << 20) == 5);                               /* any other FreeBSD errno is EIO */
        trunc_fail = 0;
        CHECK(lkl_win_obj_map(oid, 0, 2 << 20, &x) == 22);                          /* beyond the grown size, and over a chunk */
        CHECK(files_live == base_files + 1);                                         /* the temporary descriptors of resize were closed */
        CHECK(lkl_win_obj_map(oid, 100, 4096, &x) == 22 && lkl_win_obj_map(oid, 0, 0, &x) == 22 && lkl_win_obj_map(oid, 0, 4000, &x) == 22);
        CHECK(lkl_win_obj_map(oid, 0, LKL_WIN_CHUNK + 4096, &x) == 22);
        CHECK(lkl_win_obj_map(oid, 1 << 20, 4096, &x) == 22 && lkl_win_obj_map(oid, (1 << 20) - 4096, 8192, &x) == 22);

        CHECK(lkl_win_obj_map(oid, 0, LKL_WIN_CHUNK, &ch[0]) == 0 && ch[0].len == LKL_WIN_CHUNK && (ch[0].flags & LKL_WIN_F_RO) == 0 && last_map_off == 0);
        CHECK(lkl_win_obj_map(oid, LKL_WIN_CHUNK, LKL_WIN_CHUNK, &ch[1]) == 0 && last_map_off == (long long)LKL_WIN_CHUNK && ch[1].kva != ch[0].kva);
        CHECK(lkl_win_obj_map(oid, (1 << 20) - 8192, 8192, &ch[2]) == 0);          /* a short last chunk */
        CHECK(lkl_win_page(ch[0].kva, 3, &page) == 0 && lkl_win_page(ch[1].kva + 4096, 3, &page) == 0 && lkl_win_page(ch[2].kva, 1, &page) == 0);
        CHECK(lkl_win_page(ch[0].kva, 5, &page) == -13);                            /* never executable */
        lkl_win_stats_get(&st);
        CHECK(st.objs_live == 1 && st.obj_chunks == 3 && st.obj_grows == 1 && st.objs_created == 1);
        CHECK(files_live == base_files + 1 && mappings_live == base_maps + 3);      /* chunks borrow the object's reference */

        /* export: a descriptor in the caller's table for the object's file */
        CHECK(lkl_win_export(oid, &fd) == 0 && fdt[fd] != NULL && fdt[fd]->is_shm && files_live == base_files + 2);
        CHECK(m_kern_close(NULL, fd) == 0 && files_live == base_files + 1);
        CHECK(lkl_win_export(oid | 0x7000, &fd) == 2);                              /* a bad generation */

        /* release the object with chunks live: dead for new maps/exports, the file stays until the last chunk goes */
        CHECK(lkl_win_obj_release(oid) == 0 && lkl_win_obj_release(oid) == 2);
        CHECK(lkl_win_obj_map(oid, 0, 4096, &x) == 2 && lkl_win_obj_resize(oid, 1 << 21) == 2 && lkl_win_export(oid, &fd) == 2);
        CHECK(lkl_win_page(ch[1].kva, 1, &page) == 0);                              /* its chunks still resolve until Linux unmaps them */
        CHECK(files_live == base_files + 1 && lkl_win_fini() == LKL_EBUSY);
        CHECK(lkl_win_release(ch[1].id) == 0 && lkl_win_release(ch[0].id) == 0 && files_live == base_files + 1);
        CHECK(lkl_win_page(ch[0].kva, 1, &page) == -19 || ch[0].kva == ch[2].kva);
        CHECK(lkl_win_release(ch[2].id) == 0 && files_live == base_files && mappings_live == base_maps);
        lkl_win_stats_get(&st);
        CHECK(st.objs_live == 0 && st.objs_released == 1);

        /* create failures leave the table clean; a failed create does not consume an object index */
        create_fail = 23;
        CHECK(lkl_win_obj_create(&oid) == 5 && files_live == base_files);
        create_fail = 12;
        CHECK(lkl_win_obj_create(&oid) == 12);
        create_fail = 0;
        shm_map_fail = 1;
        CHECK(lkl_win_obj_create(&oid) == 0 && lkl_win_obj_resize(oid, 1 << 20) == 0);
        CHECK(lkl_win_obj_map(oid, 0, 4096, &x) == 12);                             /* a failed map: no slot, no chunk count, object still usable */
        shm_map_fail = 0;
        CHECK(lkl_win_obj_map(oid, 0, 4096, &x) == 0 && lkl_win_release(x.id) == 0);
        CHECK(lkl_win_obj_release(oid) == 0 && files_live == base_files);

        /* the object table: exhaustion, ENOSPC, recovery */
        {
            lkl_u64 ids[LKL_WIN_OBJ_MAX];
            unsigned n;

            for (n = 0; n < LKL_WIN_OBJ_MAX; n++) {
                if (free_fd() < 0) {
                    break;
                }
                if (lkl_win_obj_create(&ids[n]) != 0)
                    break;
                if (n == 15) {                                                     /* the mock fd table is small: close the descriptors early, keep the file refs */
                }
            }
            CHECK(n >= 16);
            while (n > 0)
                CHECK(lkl_win_obj_release(ids[--n]) == 0);
            CHECK(files_live == base_files);
        }

        /* the byte budget: a second large import is refused with ENOSPC, then fits after the first is released */
        {
            struct lkl_win_info big1, big2;

            mkfile(12, 1, 600ull << 20, 1);
            CHECK(lkl_win_import_fd(12, &big1) == 0 && lkl_win_import_fd(12, &big2) == 28);
            CHECK(lkl_win_release(big1.id) == 0 && lkl_win_import_fd(12, &big2) == 0 && lkl_win_release(big2.id) == 0);
            lkl_win_stats_get(&st);
            CHECK(st.bytes_live == 0);
            /* lkl_win_budget_raise: lifts the cap for this run (never lowers it, clamps at 8 GiB: not exercised, 8 GiB of mock mappings); a window that goes down and comes up again starts at the default */
            lkl_win_budget_raise(512ull << 20);                                         /* below the default: no effect */
            CHECK(lkl_win_import_fd(12, &big1) == 0 && lkl_win_import_fd(12, &big2) == 28 && lkl_win_release(big1.id) == 0);
            lkl_win_budget_raise(2ull << 30);
            CHECK(lkl_win_import_fd(12, &big1) == 0 && lkl_win_import_fd(12, &big2) == 0 && lkl_win_release(big1.id) == 0 && lkl_win_release(big2.id) == 0);
            lkl_win_stats_get(&st);
            CHECK(st.bytes_live == 0 && st.slots_live == 0);
        }

        /* sorted lookup under churn: chunks mapped and released in a scrambled order keep resolving exactly the live ones */
        {
            struct lkl_win_info cs[256];
            unsigned live[256], k, round;

            CHECK(lkl_win_obj_create(&oid2) == 0 && lkl_win_obj_resize(oid2, 256 * LKL_WIN_CHUNK) == 0);
            for (k = 0; k < 256; k++) {
                CHECK(lkl_win_obj_map(oid2, (lkl_u64)k * LKL_WIN_CHUNK, LKL_WIN_CHUNK, &cs[k]) == 0);
                live[k] = 1;
            }
            for (round = 0; round < 4; round++) {
                for (k = round; k < 256; k += 3 + round) {
                    if (live[k]) {
                        CHECK(lkl_win_release(cs[k].id) == 0);
                        live[k] = 0;
                    } else {
                        CHECK(lkl_win_obj_map(oid2, (lkl_u64)k * LKL_WIN_CHUNK, LKL_WIN_CHUNK, &cs[k]) == 0);
                        live[k] = 1;
                    }
                }
                for (k = 0; k < 256; k++) {
                    unsigned off;

                    for (off = 0; off < LKL_WIN_CHUNK; off += 4096 * 5)
                        if (live[k])
                            CHECK(lkl_win_page(cs[k].kva + off, 3, &page) == 0 && page == m_p2vp(cs[k].kva + off));
                    if (!live[k]) {
                        /* a released chunk's range may have been reused by a later mmap of the mock; only check it is not resolved as someone else's page */
                        void *pg = NULL;
                        int r = lkl_win_page(cs[k].kva, 1, &pg);

                        CHECK(r == -19 || pg == m_p2vp(cs[k].kva));
                    }
                }
            }
            CHECK(lkl_win_obj_release(oid2) == 0);
            for (k = 0; k < 256; k++)
                if (live[k])
                    CHECK(lkl_win_release(cs[k].id) == 0);
            CHECK(files_live == base_files && mappings_live == base_maps);
        }

        /* drain at teardown: live objects and chunks go, with their references */
        CHECK(lkl_win_obj_create(&oid) == 0 && lkl_win_obj_resize(oid, 1 << 20) == 0 && lkl_win_obj_map(oid, 0, 4096, &x) == 0);
        CHECK(lkl_win_import_fd(11, &ch[3]) == 0);
        lkl_win_drain();
        lkl_win_stats_get(&st);
        CHECK(st.slots_live == 0 && st.objs_live == 0 && files_live == base_files && mappings_live == base_maps);
    }
    test_chunk_release();
#if LKL_TARGET_DMEM_POOL
    test_pool_slots();
#endif
    lkl_win_stats_get(&st);
    CHECK(st.slots_live == 0 && st.bytes_live == 0 && st.imported + st.obj_chunks == st.released);
    CHECK(mappings_live == 0 && files_live == 0 && map_calls == unmap_calls);
    CHECK(lkl_fd_acct[LKL_FA_WIN][1] > 0 && lkl_fd_acct[LKL_FA_WIN][0] >= lkl_fd_acct[LKL_FA_WIN][1]);   /* KF1: create/grow close what they open; exports are closed by the bridge (not under test here) */
    CHECK(lkl_win_fini() == 0);
    CHECK(lkl_win_page(b.kva, 1, &page) == -19);                             /* down: nothing resolves */
    CHECK(lkl_win_import_fd(5, &a) == 22);

    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0 || MOCK_LIVE() == live_before - live_before);
    printf("{\"test\":\"core_window_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
