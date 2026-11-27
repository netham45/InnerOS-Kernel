/*
 * core_frame_host.c - user-space test of core/frame/frame.c against a fake Linux (DRM ioctls through
 * lkl_syscall, mapping leases over a fake LKL RAM) and a fake host ops table.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include "lkl_frame.h"
#include "frame_uapi.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "uapi/asm/host_ops.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- fake host --------------------------------------------------------------------------- */
struct lkl_host_operations lkl_core_host_ops;
struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
static int mutexes_live, mem_live;
static void *f_mutex_alloc(int r) { (void)r; mutexes_live++; return malloc(1); }
static void f_mutex_free(void *m) { mutexes_live--; free(m); }
static void f_mutex_lock(void *m) { (void)m; pthread_mutex_lock(&big); }
static void f_mutex_unlock(void *m) { (void)m; pthread_mutex_unlock(&big); }
static void *f_mem_alloc(unsigned long n) { mem_live++; return malloc(n); }
static void f_mem_free(void *p) { mem_live--; free(p); }
static int dead;
int lkl_host_is_dead(void) { return dead; }
/* host wait/wake stand-ins (the real ones live in core/host): poll the word, wake is a no-op */
#include <time.h>
#include <unistd.h>
void lkl_host_wake(const void *word) { (void)word; }
int lkl_host_wait_ms_teardown(uint32_t *word, uint32_t val, uint32_t timeout_ms)
{
    uint32_t waited;
    for (waited = 0; waited < timeout_ms; waited++) {
        if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != val)
            return 0;
        usleep(1000);
    }
    return __atomic_load_n(word, __ATOMIC_SEQ_CST) != val ? 0 : 2;
}

#define RAM_PAGES 256
static uint8_t *ram;
unsigned long lkl_host_ram_base(void) { return (unsigned long)ram; }
unsigned long lkl_host_ram_size(void) { return RAM_PAGES * 4096ul; }

static int copyout_fail;
static int f_copyout(const void *k, void *u, lki_ulong n) { if (copyout_fail) return 14; memcpy(u, k, n); return 0; }

/* ---- fake Linux -------------------------------------------------------------------------- */
static int open_err;                 /* >0: openat fails with -open_err */
static int active_fb;                /* 0 = no framebuffer */
static unsigned fb_w, fb_h, fb_pitch, fb_bpp = 32, fb_depth = 24, fb_handle = 77;
static uint64_t dumb_offset = 0x10000000ull;
static unsigned long base_page = 10; /* RAM page where the framebuffer starts */
static int next_fd = 7, fds_open, handles_open, maps_open, ioctl_calls, syscall_calls;
static uint64_t next_map_id = 100, cur_map_id;
static unsigned scatter;             /* 1: pages backed in reverse order */


#define IOC_NR(c) ((c) & 0xff)
long lkl_syscall(long no, long *p)
{
    syscall_calls++;
    if (no == 56) {                                           /* openat */
        if (open_err) return -open_err;
        fds_open++;
        return next_fd++;
    }
    if (no == 57) { fds_open--; return 0; }
    if (no == 29) {
        unsigned cmd = (unsigned)p[1];
        void *arg = (void *)p[2];
        ioctl_calls++;
        switch (IOC_NR(cmd)) {
        case 0x1f: return 0;                                  /* DROP_MASTER */
        case 0xa0: {                                          /* GETRESOURCES */
            struct fx_card_res *r = arg;
            uint32_t *ids = (uint32_t *)(uintptr_t)r->crtc_id_ptr;
            if (r->count_crtcs < 2) return -22;
            ids[0] = 31; ids[1] = 32;
            r->count_crtcs = 2;
            return 0;
        }
        case 0xa1: {                                          /* GETCRTC */
            struct fx_crtc *c = arg;
            c->fb_id = (c->crtc_id == 32) ? (uint32_t)active_fb : 0;   /* only the second crtc scans out */
            return 0;
        }
        case 0xad: {                                          /* GETFB */
            struct fx_fb_cmd *f = arg;
            if (f->fb_id != (unsigned)active_fb) return -2;
            f->width = fb_w; f->height = fb_h; f->pitch = fb_pitch; f->bpp = fb_bpp; f->depth = fb_depth;
            f->handle = fb_handle;
            handles_open++;
            return 0;
        }
        case 0xb3: {                                          /* MAP_DUMB */
            struct fx_map_dumb *m = arg;
            if (m->handle != fb_handle) return -22;
            m->offset = dumb_offset;
            return 0;
        }
        case 0x09: handles_open--; return 0;                  /* GEM_CLOSE */
        }
    }
    return -38;
}

int lkl_external_drm_mapping_create(int fd, uint64_t length, uint32_t prot, uint64_t offset, uint64_t *id)
{
    if (fd < 0 || prot != 1 || offset != dumb_offset || (length & 4095)) return -22;
    maps_open++;
    cur_map_id = next_map_id++;
    *id = cur_map_id;
    return 0;
}
int lkl_external_mapping_close(uint64_t id) { if (id) maps_open--; return 0; }

struct lkl_external_mapping_transaction { int live; };
static struct lkl_external_mapping_transaction the_tx;
static int tx_begins, tx_ends, tx_wrote;
struct t_access { uint64_t id, off, len; uint32_t acc, res; };
struct t_page { uint64_t mapping_id, page_offset, backing_offset; uint32_t perm, res; };
int lkl_external_mapping_begin(const struct t_access *acc, uint32_t count, struct t_page pages[16], uint32_t *n,
    struct lkl_external_mapping_transaction **txo)
{
    uint32_t i, np;
    tx_begins++;
    if (count != 1 || acc->id != cur_map_id || acc->acc != 1 || (acc->off & 4095) || (acc->len & 4095) ||
        acc->len == 0 || acc->len > 16 * 4096) return -22;
    np = (uint32_t)(acc->len / 4096);
    for (i = 0; i < np; i++) {
        uint32_t k = scatter ? np - 1 - i : i;               /* page records out of order */
        uint64_t po = acc->off + (uint64_t)k * 4096;
        pages[i].mapping_id = acc->id;
        pages[i].page_offset = po;
        pages[i].backing_offset = (base_page + po / 4096) * 4096;
        pages[i].perm = 1;
        pages[i].res = 0;
    }
    *n = np;
    the_tx.live = 1;
    *txo = &the_tx;
    return 0;
}
int lkl_external_mapping_end(struct lkl_external_mapping_transaction *tx, int wrote)
{
    tx_ends++; tx_wrote |= wrote;
    if (tx != &the_tx || !the_tx.live) return -1;
    the_tx.live = 0;
    return 0;
}

static int binds, bound_now, max_bound;
static volatile int hold_bound, inside_bound;
static int run_bound(int (*fn)(void *), void *arg)
{
    int r;
    __atomic_store_n(&inside_bound, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&hold_bound, __ATOMIC_SEQ_CST))
        usleep(1000);
    binds++;
    bound_now++;
    if (bound_now > max_bound) max_bound = bound_now;
    r = fn(arg);
    bound_now--;
    return r;
}

static void fill_ram(uint8_t salt)
{
    unsigned i;
    for (i = 0; i < RAM_PAGES * 4096u; i++) ram[i] = (uint8_t)(i * 131u + (i >> 12) * 7u + salt);
}

static int call(struct lkl_ctl_frame_read_args *a, void *buf, uint32_t len, uint64_t last)
{
    memset(a, 0, sizeof(*a));
    a->size = sizeof(*a);
    a->buf = buf;
    a->buf_len = len;
    a->last_seq = last;
    return lkl_frame_read(LKL_CALL_KERNEL, a);
}

int main(void)
{
    struct lkl_frame_cfg cfg = { .run_bound = run_bound };
    struct lkl_ctl_frame_read_args a;
    struct lkl_frame_stats st;
    static uint8_t out[RAM_PAGES * 4096];
    uint64_t seq1, seq2;
    int e;

    ram = aligned_alloc(4096, RAM_PAGES * 4096ul);
    fill_ram(0);
    lkl_core_host_ops.mutex_alloc = (void *)f_mutex_alloc; lkl_core_host_ops.mutex_free = (void *)f_mutex_free;
    lkl_core_host_ops.mutex_lock = (void *)f_mutex_lock; lkl_core_host_ops.mutex_unlock = (void *)f_mutex_unlock;
    lkl_core_host_ops.mem_alloc = (void *)f_mem_alloc; lkl_core_host_ops.mem_free = (void *)f_mem_free;
    lkl_core_imports.copyout = f_copyout;

    /* not initialised */
    CHECK(call(&a, NULL, 0, 0) == 6 /* ENXIO */);
    CHECK(lkl_frame_init(NULL) == 22);
    CHECK(lkl_frame_init(&cfg) == 0);
    CHECK(lkl_frame_init(&cfg) == 0);                          /* idempotent */

    /* argument checks */
    memset(&a, 0, sizeof(a));
    CHECK(lkl_frame_read(LKL_CALL_KERNEL, &a) == 22);          /* size 0 */
    a.size = sizeof(a); a.scanout = 1;
    CHECK(lkl_frame_read(LKL_CALL_KERNEL, &a) == 22);          /* only scanout 0 */

    /* no DRM device, then no active framebuffer */
    open_err = 2;
    CHECK(call(&a, NULL, 0, 0) == 19 /* ENODEV */);
    open_err = 19;
    CHECK(call(&a, NULL, 0, 0) == 19);
    open_err = 0;
    active_fb = 0;
    CHECK(call(&a, NULL, 0, 0) == 35 /* EAGAIN */);
    CHECK(fds_open == 1);                                      /* opened once, kept (open failures did not count) */
    CHECK(call(&a, NULL, 0, 0) == 35);
    CHECK(fds_open == 1);

    /* unsupported format */
    active_fb = 5; fb_w = 64; fb_h = 32; fb_pitch = 256; fb_bpp = 16;
    CHECK(call(&a, NULL, 0, 0) == 45 /* EOPNOTSUPP */);
    CHECK(handles_open == 0 && maps_open == 0);                /* the transient GEM handle was closed again */
    fb_bpp = 32;
    fb_pitch = 100;                                            /* < width * 4 */
    CHECK(call(&a, NULL, 0, 0) == 45);
    CHECK(handles_open == 0);
    fb_pitch = 256;

    /* query: dims and size, nothing copied */
    CHECK(call(&a, NULL, 0, 0) == 0);
    CHECK(a.out_width == 64 && a.out_height == 32 && a.out_stride == 256 && a.out_len == 8192 &&
          a.out_format == LKL_FRAME_FORMAT_XRGB8888);
    seq1 = a.out_seq;
    CHECK(seq1 == 1 && handles_open == 1 && maps_open == 1 && tx_begins == 0);

    /* small buffer */
    memset(out, 0xEE, sizeof(out));
    CHECK(call(&a, out, 4096, 0) == 28 /* ENOSPC */);
    CHECK(a.out_len == 8192 && out[0] == 0xEE);

    /* first read: pixels equal RAM contents, new frame */
    CHECK(call(&a, out, sizeof(out), 0) == 0);
    CHECK(a.out_len == 8192 && a.out_seq == seq1 && memcmp(out, ram + base_page * 4096, 8192) == 0);
    CHECK(tx_begins == 1 && tx_ends == 1 && tx_wrote == 0);
    /* nothing new */
    memset(out, 0, 8192);
    CHECK(call(&a, out, sizeof(out), seq1) == 0);
    CHECK(a.out_len == 0 && a.out_seq == seq1);
    CHECK(memcmp(out, ram + base_page * 4096, 8192) == 0);     /* buffer holds the frame anyway */
    /* content changes without a flip */
    ram[base_page * 4096 + 5000] ^= 0x5a;
    CHECK(call(&a, out, sizeof(out), seq1) == 0);
    CHECK(a.out_len == 8192 && a.out_seq == seq1 + 1);
    CHECK(memcmp(out, ram + base_page * 4096, 8192) == 0);
    seq2 = a.out_seq;

    /* flip to a larger framebuffer spanning two lease chunks, pages reported out of order */
    active_fb = 6; fb_w = 128; fb_h = 200; fb_pitch = 512; fb_handle = 78; dumb_offset = 0x20000000ull;
    scatter = 1;
    CHECK(call(&a, out, sizeof(out), seq2) == 0);
    CHECK(a.out_width == 128 && a.out_height == 200 && a.out_stride == 512 && a.out_len == 102400);
    CHECK(a.out_seq == seq2 + 1);
    CHECK(memcmp(out, ram + base_page * 4096, 102400) == 0);
    CHECK(handles_open == 1 && maps_open == 1);                /* the old buffer and mapping were released */
    CHECK(tx_begins == 5 && tx_ends == 5);                     /* 1 + 1 + 1 reads + 2 lease chunks */
    scatter = 0;
    /* partial last page: 30 rows x 100 px = 12000 bytes, rounded 12288 */
    active_fb = 7; fb_w = 100; fb_h = 30; fb_pitch = 400; fb_handle = 79; dumb_offset = 0x30000000ull;
    memset(out, 0, sizeof(out));
    CHECK(call(&a, out, 12000, 0) == 0);
    CHECK(a.out_len == 12000 && memcmp(out, ram + base_page * 4096, 12000) == 0);
    CHECK(handles_open == 1 && maps_open == 1);
    /* the caller's buffer is not written past the frame */
    {
        static uint8_t guard[12008];
        memset(guard, 0xCC, sizeof(guard));
        CHECK(call(&a, guard, 12000, 0) == 0 && guard[12000] == 0xCC && guard[12007] == 0xCC);
    }

    /* user-pointer path: copyout failure -> EFAULT, success path through KI->copyout */
    copyout_fail = 1;
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.buf = out; a.buf_len = sizeof(out);
    CHECK(lkl_frame_read(LKL_CALL_USER, &a) == LKL_EFAULT);
    copyout_fail = 0;
    memset(out, 0, 12000);
    memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.buf = out; a.buf_len = sizeof(out);
    CHECK(lkl_frame_read(LKL_CALL_USER, &a) == 0 && a.out_len == 12000 && memcmp(out, ram + base_page * 4096, 12000) == 0);
    CHECK(lkl_frame_read(7, &a) == 22);

    /* the active CRTC disappears (EAGAIN) and comes back with the same fb id: no flip */
    active_fb = 0;
    CHECK(call(&a, out, sizeof(out), 0) == 35);
    active_fb = 7;
    CHECK(call(&a, NULL, 0, 0) == 0 && a.out_width == 100);
    lkl_frame_stats(&st);
    CHECK(st.fb_id == 7 && st.width == 100 && st.height == 30 && st.stride == 400);
    CHECK(st.flips == 3);
    CHECK(max_bound == 1);                                      /* the binding is never nested */

    /* dead core */
    dead = 1;
    CHECK(call(&a, NULL, 0, 0) == 6);
    dead = 0;

    /* fini waits for a FRAME_READ that is still inside run_bound (use-after-free regression): it must not free the lock/bounce
     * under it, returns 0 only after the reader left, and the reader still completes normally */
    {
        struct lkl_ctl_frame_read_args ra = { .size = sizeof(ra) };
        pthread_t th;
        struct { struct lkl_ctl_frame_read_args *a; int r; } rd = { &ra, -1 };
        int fr;
        void *reader(void *p) { struct { struct lkl_ctl_frame_read_args *a; int r; } *q = p; q->r = lkl_frame_read(LKL_CALL_KERNEL, q->a); return NULL; }

        __atomic_store_n(&hold_bound, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&inside_bound, 0, __ATOMIC_SEQ_CST);
        pthread_create(&th, NULL, reader, &rd);
        while (!__atomic_load_n(&inside_bound, __ATOMIC_SEQ_CST))
            usleep(1000);
        {
            pthread_t releaser;
            void *release(void *p) { (void)p; usleep(150000); __atomic_store_n(&hold_bound, 0, __ATOMIC_SEQ_CST); return NULL; }
            pthread_create(&releaser, NULL, release, NULL);
            fr = lkl_frame_fini();                      /* blocks ~150 ms until the reader is out */
            pthread_join(releaser, NULL);
        }
        pthread_join(th, NULL);
        CHECK(fr == 0);
        CHECK(mutexes_live == 0 && mem_live == 0);
        fds_open = 0;
        CHECK(lkl_frame_init(&cfg) == 0);               /* back to the state the following checks expect */
    }

    /* fini: no Linux calls, state forgotten, resources of the fake Linux untouched (they die with Linux) */
    {
        int before = syscall_calls;
        lkl_frame_fini();
        CHECK(syscall_calls == before);
        CHECK(mutexes_live == 0 && mem_live == 0);
        CHECK(call(&a, NULL, 0, 0) == 6);
        lkl_frame_fini();                                       /* idempotent */
    }
    /* re-init starts from scratch (RESET path): reopens the device */
    fds_open = 0;
    CHECK(lkl_frame_init(&cfg) == 0);
    CHECK(call(&a, NULL, 0, 0) == 0 && a.out_seq == 1 && fds_open == 1);
    lkl_frame_fini();
    CHECK(mutexes_live == 0 && mem_live == 0);

    e = failures != 0;
    printf("{\"test\":\"core_frame_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", checks, failures, e);
    return e;
}
