/*
 * frame.c - FRAME_READ (see lkl_frame.h).
 *
 * One serialised reader (g.lock).  All Linux interaction (DRM ioctls, the mapping registration, the page
 * leases) runs inside frame_bound(), which cfg.run_bound executes with the launcher task bound.  Nothing
 * here prints; failures are returned as FreeBSD errnos.
 */
#include <stddef.h>
#include "lkl_frame.h"
#include "frame_uapi.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "uapi/asm/host_ops.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
#define KI (&lkl_core_imports)
#define OPS (&lkl_core_host_ops)

/* kernel/tools/lkl/include/lkl_external_task.h (signatures verbatim; LKL_EXTERNAL_MAPPING_*). */
struct lkl_external_mapping_access {
    lkl_u64 mapping_id, offset, length;
    lkl_u32 access, reserved;
};
struct lkl_external_mapping_page {
    lkl_u64 mapping_id, page_offset, backing_offset;
    lkl_u32 permissions, reserved;
};
struct lkl_external_mapping_transaction;
#define FX_MAP_READ      1u
#define FX_MAP_MAX_PAGES 16u
extern long lkl_syscall(long no, long *params);
extern int lkl_external_drm_mapping_create(int fd, lkl_u64 length, lkl_u32 prot, lkl_u64 offset, lkl_u64 *id);
extern int lkl_external_mapping_close(lkl_u64 id);
extern int lkl_external_mapping_begin(const struct lkl_external_mapping_access *accesses, lkl_u32 count,
    struct lkl_external_mapping_page pages[FX_MAP_MAX_PAGES], lkl_u32 *page_count,
    struct lkl_external_mapping_transaction **transaction_out);
extern int lkl_external_mapping_end(struct lkl_external_mapping_transaction *transaction, int wrote);

/* FreeBSD errnos (the core ABI only names a few) */
#define E_IO         5
#define E_NOMEM      12
#define E_NODEV      19
#define E_INVAL      22
#define E_NOSPC      28
#define E_AGAIN      35
#define E_OPNOTSUPP  45
#define E_NXIO       6

#define PAGE_BYTES   4096ul
#define CHUNK_PAGES  FX_MAP_MAX_PAGES
#define CHUNK_BYTES  (CHUNK_PAGES * PAGE_BYTES)

/* Use gate: lkl_frame_read()/stats count themselves in `users`; lkl_frame_fini() clears `ready` and waits for them to leave
 * before it frees the lock/bounce buffer (a FRAME_READ ctl call routinely runs while HALT tears the core down). */
static lkl_u32 users;
static int g_ready;                     /* outside `g`: late gate_enter() callers read it while g is reset */

static void
gate_leave(void)
{
    if (__atomic_sub_fetch(&users, 1, __ATOMIC_SEQ_CST) == 0)
        lkl_host_wake(&users);              /* the last user out wakes lkl_frame_fini */
}

static int
gate_enter(void)
{
    __atomic_add_fetch(&users, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_ready, __ATOMIC_SEQ_CST))
        return 1;
    gate_leave();
    return 0;
}

static struct {
    struct lkl_frame_cfg cfg;
    void    *lock;
    lkl_u8  *bounce;                    /* CHUNK_BYTES */
    /* scanout */
    int      fd;
    lkl_u32  crtc_id, fb_id, handle, width, height, stride;
    lkl_u64  map_id, map_len;
    /* content tracking */
    int      hash_valid;
    lkl_u64  hash, seq;
    struct lkl_frame_stats st;
} g;

static void
cp(void *dst, const void *src, unsigned long n)
{
    lkl_u8 *d = dst;
    const lkl_u8 *s = src;

    while (n--)
        *d++ = *s++;
}

static void
zero(void *p, unsigned long n)
{
    lkl_u8 *d = p;

    while (n--)
        *d++ = 0;
}

static long
sc(long no, long a, long b, long c)
{
    long p[6] = { a, b, c, 0, 0, 0 };

    return lkl_syscall(no, p);
}

static int
drm_ioctl(int fd, lkl_u32 cmd, void *arg)
{
    return (int)sc(FX_NR_IOCTL, fd, (long)cmd, (long)arg);
}

/* Linux errno (positive) -> FreeBSD errno of the ctl call. */
static int
lx2bsd(int lx)
{
    switch (lx) {
    case FX_LX_ENOENT:
    case FX_LX_ENODEV:
    case 6:                     /* ENXIO */
        return E_NODEV;
    case FX_LX_EAGAIN:  return E_AGAIN;
    case FX_LX_ENOMEM:  return E_NOMEM;
    case FX_LX_EINVAL:  return E_INVAL;
    case 95:                    /* EOPNOTSUPP */
        return E_OPNOTSUPP;
    default:            return E_IO;
    }
}

static void
release_buffer(void)
{
    if (g.map_id != 0) {
        (void)lkl_external_mapping_close(g.map_id);
        g.map_id = 0;
    }
    if (g.handle != 0 && g.fd >= 0) {
        struct fx_gem_close c = { .handle = g.handle };

        (void)drm_ioctl(g.fd, FX_GEM_CLOSE, &c);
    }
    g.handle = 0;
    g.fb_id = 0;
}

/* Bound.  0, or a negative Linux errno (EAGAIN: no active framebuffer yet). */
static int
refresh(void)
{
    lkl_u32 crtcs[32];
    struct fx_card_res res;
    struct fx_crtc active, crtc;
    struct fx_fb_cmd fb;
    struct fx_map_dumb map;
    lkl_u64 bytes, rounded, id = 0;
    int r;
    lkl_u32 i;

    zero(&res, sizeof(res));
    zero(&active, sizeof(active));
    if (g.fd < 0) {
        r = (int)sc(FX_NR_OPENAT, FX_AT_FDCWD, (long)"/dev/dri/card0", FX_O_RDWR | FX_O_NONBLOCK);
        if (r < 0)
            return r;
        g.fd = r;
        (void)drm_ioctl(g.fd, FX_DROP_MASTER, NULL);        /* never keep an accidentally acquired master */
    }
    res.crtc_id_ptr = (lkl_u64)(unsigned long)crtcs;
    res.count_crtcs = 32;
    r = drm_ioctl(g.fd, FX_GETRESOURCES, &res);
    if (r != 0)
        return r;
    if (res.count_crtcs == 0 || res.count_crtcs > 32)
        return -FX_LX_ENODEV;
    for (i = 0; i < res.count_crtcs; i++) {
        zero(&crtc, sizeof(crtc));
        crtc.crtc_id = crtcs[i];
        r = drm_ioctl(g.fd, FX_GETCRTC, &crtc);
        if (r != 0)
            return r;
        if (crtc.fb_id != 0) {
            active = crtc;
            break;
        }
    }
    if (active.fb_id == 0)
        return -FX_LX_EAGAIN;
    if (g.fb_id == active.fb_id)
        return 0;

    zero(&fb, sizeof(fb));
    fb.fb_id = active.fb_id;
    r = drm_ioctl(g.fd, FX_GETFB, &fb);
    if (r != 0)
        return r;
    if (fb.handle == 0 || fb.width == 0 || fb.height == 0 || fb.bpp != 32 || fb.depth != 24 ||
        fb.pitch < fb.width * 4u) {
        r = -95;
        goto close_new;
    }
    zero(&map, sizeof(map));
    map.handle = fb.handle;
    r = drm_ioctl(g.fd, FX_MAP_DUMB, &map);
    if (r != 0)
        goto close_new;
    bytes = (lkl_u64)fb.pitch * fb.height;
    rounded = (bytes + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
    r = lkl_external_drm_mapping_create(g.fd, rounded, FX_MAP_READ, map.offset, &id);
    if (r != 0)
        goto close_new;

    release_buffer();                                        /* the previous framebuffer, if any */
    g.crtc_id = active.crtc_id;
    g.fb_id = active.fb_id;
    g.handle = fb.handle;
    g.width = fb.width;
    g.height = fb.height;
    g.stride = fb.pitch;
    g.map_id = id;
    g.map_len = rounded;
    g.hash_valid = 0;
    g.seq++;
    g.st.flips++;
    return 0;

close_new:
    {
        struct fx_gem_close c = { .handle = fb.handle };

        if (fb.handle != 0)
            (void)drm_ioctl(g.fd, FX_GEM_CLOSE, &c);
    }
    return r;
}

struct frame_call {
    lkl_u32 callflags;
    struct lkl_ctl_frame_read_args *a;
    int err;                    /* FreeBSD errno of the ctl call */
};

static int
put_out(lkl_u32 callflags, void *dst, const void *src, unsigned long n)
{
    if (callflags == LKL_CALL_KERNEL) {
        cp(dst, src, n);
        return 0;
    }
    return KI->copyout(src, dst, n) != 0 ? LKL_EFAULT : 0;
}

/* Bound: lease CHUNK_BYTES at a time, copy through the bounce buffer, hash, copy out. */
static int
read_pixels(struct frame_call *c, lkl_u64 bytes, lkl_u64 *hash_out)
{
    lkl_u64 pos, hash = 0xcbf29ce484222325ull;
    lkl_u8 *dst = c->a->buf;
    const lkl_u64 rounded = g.map_len;
    const lkl_u64 ram = (lkl_u64)lkl_host_ram_base(), ram_size = (lkl_u64)lkl_host_ram_size();

    for (pos = 0; pos < bytes; pos += CHUNK_BYTES) {
        struct lkl_external_mapping_access acc;
        struct lkl_external_mapping_page pages[FX_MAP_MAX_PAGES];
        struct lkl_external_mapping_transaction *tx = NULL;
        lkl_u64 len = rounded - pos < CHUNK_BYTES ? rounded - pos : CHUNK_BYTES, take, w;
        lkl_u32 n = 0, i;
        int r;

        zero(&acc, sizeof(acc));
        acc.mapping_id = g.map_id;
        acc.offset = pos;
        acc.length = len;
        acc.access = FX_MAP_READ;
        r = lkl_external_mapping_begin(&acc, 1, pages, &n, &tx);
        if (r != 0)
            return lx2bsd(-r);
        if (n != len / PAGE_BYTES) {
            (void)lkl_external_mapping_end(tx, 0);
            return E_IO;
        }
        for (i = 0; i < n; i++) {
            lkl_u64 po = pages[i].page_offset - pos, bo = pages[i].backing_offset;

            if (pages[i].mapping_id != g.map_id || pages[i].page_offset < pos || po >= len ||
                (po & (PAGE_BYTES - 1)) != 0 || (bo & (PAGE_BYTES - 1)) != 0 ||
                bo > ram_size - PAGE_BYTES || ram == 0) {
                (void)lkl_external_mapping_end(tx, 0);
                return E_IO;
            }
            cp(g.bounce + po, (const void *)(unsigned long)(ram + bo), PAGE_BYTES);
        }
        (void)lkl_external_mapping_end(tx, 0);
        take = bytes - pos < len ? bytes - pos : len;
        for (w = 0; w + 8 <= take; w += 8) {
            lkl_u64 v;

            cp(&v, g.bounce + w, 8);
            hash = (hash ^ v) * 0x100000001b3ull;
            hash ^= hash >> 29;
        }
        for (; w < take; w++)
            hash = (hash ^ g.bounce[w]) * 0x100000001b3ull;
        if (dst != NULL) {
            r = put_out(c->callflags, dst + pos, g.bounce, (unsigned long)take);
            if (r != 0)
                return r;
        }
    }
    *hash_out = hash;
    return 0;
}

static int
frame_bound(void *p)
{
    struct frame_call *c = p;
    struct lkl_ctl_frame_read_args *a = c->a;
    lkl_u64 bytes, hash = 0;
    int r;

    r = refresh();
    if (r != 0) {
        c->err = lx2bsd(-r);
        return 0;
    }
    bytes = (lkl_u64)g.stride * g.height;
    a->out_width = g.width;
    a->out_height = g.height;
    a->out_stride = g.stride;
    a->out_format = LKL_FRAME_FORMAT_XRGB8888;
    a->out_len = (lkl_u32)bytes;
    a->out_seq = g.seq;
    if (a->buf == NULL || a->buf_len == 0)
        return 0;                                           /* query only */
    if (a->buf_len < bytes) {
        c->err = E_NOSPC;
        return 0;
    }
    c->err = read_pixels(c, bytes, &hash);
    if (c->err != 0)
        return 0;
    if (!g.hash_valid) {
        g.hash = hash;
        g.hash_valid = 1;
    } else if (g.hash != hash) {
        g.hash = hash;
        g.seq++;
    }
    a->out_seq = g.seq;
    if (a->last_seq == g.seq) {
        a->out_len = 0;
    } else {
        g.st.frames++;
        g.st.bytes_copied += bytes;
    }
    return 0;
}

int
lkl_frame_read(lkl_u32 callflags, struct lkl_ctl_frame_read_args *a)
{
    struct frame_call c;
    int r;

    if (a == NULL || a->size < sizeof(*a) || callflags > LKL_CALL_KERNEL)
        return E_INVAL;
    if (lkl_host_is_dead() || !gate_enter())
        return E_NXIO;
    if (a->scanout != 0) {
        gate_leave();
        return E_INVAL;                                     /* one scanout (card0's first active CRTC) */
    }
    a->out_len = 0;
    a->out_seq = a->last_seq;
    c.callflags = callflags;
    c.a = a;
    c.err = 0;
    OPS->mutex_lock(g.lock);
    g.st.reads++;
    r = g.cfg.run_bound(frame_bound, &c);
    OPS->mutex_unlock(g.lock);
    if (r < 0)
        c.err = lx2bsd(-r);
    else if (r > 0 && c.err == 0)
        c.err = E_IO;
    if (c.err != 0 && c.err != E_AGAIN)
        g.st.errors++;
    gate_leave();
    return c.err;
}

int
lkl_frame_init(const struct lkl_frame_cfg *cfg)
{
    if (cfg == NULL || cfg->run_bound == NULL)
        return E_INVAL;
    if (__atomic_load_n(&g_ready, __ATOMIC_SEQ_CST))
        return 0;
    zero(&g, sizeof(g));
    g.cfg = *cfg;
    g.fd = -1;
    g.lock = OPS->mutex_alloc(0);
    g.bounce = OPS->mem_alloc(CHUNK_BYTES);
    if (g.lock == NULL || g.bounce == NULL) {
        if (g.lock != NULL)
            OPS->mutex_free(g.lock);
        if (g.bounce != NULL)
            OPS->mem_free(g.bounce);
        zero(&g, sizeof(g));
        return E_NOMEM;
    }
    __atomic_store_n(&g_ready, 1, __ATOMIC_SEQ_CST);
    return 0;
}

int
lkl_frame_fini(void)
{
    lkl_u32 u, left = 10000;

    if (!__atomic_load_n(&g_ready, __ATOMIC_SEQ_CST))
        return 0;
    /* Linux is halted or dead: the DRM fd, GEM handle and mapping id die with it; no calls. */
    __atomic_store_n(&g_ready, 0, __ATOMIC_SEQ_CST);
    while ((u = __atomic_load_n(&users, __ATOMIC_SEQ_CST)) != 0) {
        if (left == 0 || lkl_host_wait_ms_teardown(&users, u, left) == 2) {
            if (__atomic_load_n(&users, __ATOMIC_SEQ_CST) != 0) {
                __atomic_store_n(&g_ready, 1, __ATOMIC_SEQ_CST);        /* state intact: retryable */
                return 16;                                              /* EBUSY */
            }
        }
        left = left > 100 ? left - 100 : 0;
    }
    OPS->mem_free(g.bounce);
    OPS->mutex_free(g.lock);
    zero(&g, sizeof(g));
    return 0;
}

void
lkl_frame_stats(struct lkl_frame_stats *out)
{
    if (!gate_enter()) {
        zero(out, sizeof(*out));
        return;
    }
    *out = g.st;
    out->width = g.width;
    out->height = g.height;
    out->stride = g.stride;
    out->fb_id = g.fb_id;
    out->seq = g.seq;
    gate_leave();
}
