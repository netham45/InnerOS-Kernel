/*
 * kms_probe.c - guest-side probe of the virtio-gpu scanout (plan docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.20, gate G-K1), raw DRM ioctls (no libdrm), static.
 *
 *   kms_probe info                    connector status, preferred mode, planes: one JSON line
 *   kms_probe flip N [WxH]            modeset (legacy SETCRTC) onto a dumb buffer, then N page flips with PAGE_FLIP_EVENT alternating two buffers, each painted with a
 *                                     frame-numbered pattern; prints the interval of the flip events and the hash of the last frame (the core's sc_crc must be equal)
 *   kms_probe dirty N                 modeset, then N DIRTYFB calls each with a small clip (64x48 at moving positions) after painting only that clip: exercises partial damage;
 *                                     prints the clip area, the number of calls and the hash of the whole frame
 *   kms_probe cursor                  a 64x64 ARGB cursor image on the cursor plane, moved a few times
 *   kms_probe watch SECONDS           polls the connector and prints every status change (hot-plug)
 *   kms_probe paint R G B             one solid frame (modeset + one flip)
 * Exit status 0 = every step succeeded.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

static int fd = -1;

static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000ll + ts.tv_nsec / 1000;
}

static int xioctl(unsigned long req, void *arg)
{
    int r;

    do
        r = ioctl(fd, req, arg);
    while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

/* the core's frame hash (dev_gpu_scanout.c hash_frame) */
static uint64_t frame_hash(const uint8_t *p, uint64_t bytes)
{
    uint64_t h = 0xcbf29ce484222325ull, i;

    for (i = 0; i < bytes / 8; i++) {
        uint64_t w;

        memcpy(&w, p + 8 * i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

struct conn {
    uint32_t id, encoder, crtc;
    int connection;
    struct drm_mode_modeinfo mode;
    int nmodes;
};

static uint32_t crtc_ids[8], conn_ids[8], enc_ids[8], fb_ids[8];
static struct drm_mode_card_res res;

static int get_resources(void)
{
    memset(&res, 0, sizeof(res));
    if (xioctl(DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
        return -1;
    if (res.count_crtcs > 8 || res.count_connectors > 8 || res.count_encoders > 8 || res.count_fbs > 8)
        return -1;
    res.crtc_id_ptr = (uintptr_t)crtc_ids;
    res.connector_id_ptr = (uintptr_t)conn_ids;
    res.encoder_id_ptr = (uintptr_t)enc_ids;
    res.fb_id_ptr = (uintptr_t)fb_ids;
    return xioctl(DRM_IOCTL_MODE_GETRESOURCES, &res);
}

static int get_conn(uint32_t id, struct conn *c, struct drm_mode_modeinfo *modes, int maxmodes)
{
    struct drm_mode_get_connector g;
    uint32_t enc[4];

    memset(&g, 0, sizeof(g));
    g.connector_id = id;
    if (xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &g) < 0)
        return -1;
    if (g.count_modes > (uint32_t)maxmodes || g.count_encoders > 4)
        return -1;
    g.modes_ptr = (uintptr_t)modes;
    g.encoders_ptr = (uintptr_t)enc;
    g.count_props = 0;
    if (xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &g) < 0)
        return -1;
    memset(c, 0, sizeof(*c));
    c->id = id;
    c->encoder = g.encoder_id;
    c->connection = (int)g.connection;
    c->nmodes = (int)g.count_modes;
    if (g.count_modes)
        c->mode = modes[0];
    if (g.count_encoders)
        c->encoder = enc[0];
    return 0;
}

static int pick_conn(struct conn *c, struct drm_mode_modeinfo *modes, int maxmodes)
{
    uint32_t i;

    if (get_resources() < 0)
        return -1;
    for (i = 0; i < res.count_connectors; i++)
        if (get_conn(conn_ids[i], c, modes, maxmodes) == 0)
            return 0;
    return -1;
}

struct buf {
    uint32_t handle, fb, pitch;
    uint64_t size;
    uint8_t *map;
    uint32_t w, h;
};

static int make_buf(struct buf *b, uint32_t w, uint32_t h, uint32_t bpp)
{
    struct drm_mode_create_dumb c;
    struct drm_mode_map_dumb m;
    struct drm_mode_fb_cmd2 f;

    memset(&c, 0, sizeof(c));
    c.width = w;
    c.height = h;
    c.bpp = bpp;
    if (xioctl(DRM_IOCTL_MODE_CREATE_DUMB, &c) < 0)
        return -1;
    b->handle = c.handle;
    b->pitch = c.pitch;
    b->size = c.size;
    b->w = w;
    b->h = h;
    memset(&m, 0, sizeof(m));
    m.handle = c.handle;
    if (xioctl(DRM_IOCTL_MODE_MAP_DUMB, &m) < 0)
        return -1;
    b->map = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    if (b->map == MAP_FAILED)
        return -1;
    memset(&f, 0, sizeof(f));
    f.width = w;
    f.height = h;
    f.pixel_format = 0x34325258;            /* DRM_FORMAT_XRGB8888 */
    f.handles[0] = c.handle;
    f.pitches[0] = c.pitch;
    if (xioctl(DRM_IOCTL_MODE_ADDFB2, &f) < 0)
        return -1;
    b->fb = f.fb_id;
    return 0;
}

static void paint(struct buf *b, uint32_t seq)
{
    uint32_t x, y;

    for (y = 0; y < b->h; y++) {
        uint32_t *row = (uint32_t *)(b->map + (uint64_t)y * b->pitch);

        for (x = 0; x < b->w; x++)
            row[x] = 0xff000000u | ((x * 3 + seq * 17) & 0xff) << 16 | ((y * 5 + seq * 29) & 0xff) << 8 | ((x ^ y ^ seq) & 0xff);
    }
}

static int modeset(const struct conn *c, struct buf *b)
{
    struct drm_mode_crtc cr;
    uint32_t con = c->id;

    memset(&cr, 0, sizeof(cr));
    cr.crtc_id = crtc_ids[0];
    cr.fb_id = b->fb;
    cr.set_connectors_ptr = (uintptr_t)&con;
    cr.count_connectors = 1;
    cr.mode_valid = 1;
    cr.mode = c->mode;
    return xioctl(DRM_IOCTL_MODE_SETCRTC, &cr);
}

static int cmd_info(void)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    struct drm_mode_get_plane_res pr;
    uint32_t planes[8];
    struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };

    (void)xioctl(DRM_IOCTL_SET_CLIENT_CAP, &cap);
    if (pick_conn(&c, modes, 64) < 0) {
        printf("{\"error\":\"no connector\",\"errno\":%d}\n", errno);
        return 1;
    }
    memset(&pr, 0, sizeof(pr));
    pr.plane_id_ptr = (uintptr_t)planes;
    pr.count_planes = 8;
    if (xioctl(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) < 0)
        pr.count_planes = 0;
    printf("{\"crtcs\":%u,\"connectors\":%u,\"encoders\":%u,\"planes\":%u,\"connection\":%d,\"modes\":%d,\"width\":%u,\"height\":%u,\"vrefresh\":%u}\n",
           res.count_crtcs, res.count_connectors, res.count_encoders, pr.count_planes, c.connection, c.nmodes, c.mode.hdisplay, c.mode.vdisplay, c.mode.vrefresh);
    return c.connection == 1 ? 0 : 1;
}

static int wait_flip_event(int timeout_ms)
{
    struct pollfd p = { fd, POLLIN, 0 };
    char buf[1024];
    int n;

    if (poll(&p, 1, timeout_ms) <= 0)
        return -1;
    n = (int)read(fd, buf, sizeof(buf));
    if (n < (int)sizeof(struct drm_event))
        return -1;
    return ((struct drm_event *)buf)->type == DRM_EVENT_FLIP_COMPLETE ? 0 : -1;
}

static int cmd_flip(int n, int argc, char **argv)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    struct buf b[2];
    long long t0, last, mn = 1ll << 40, mx = 0, sum = 0, first;
    int i, cur = 0, k;
    unsigned w = 0, h = 0;

    if (argc > 0 && sscanf(argv[0], "%ux%u", &w, &h) != 2)
        return 2;
    if (pick_conn(&c, modes, 64) < 0 || c.nmodes == 0 || c.connection != 1) {
        printf("{\"error\":\"no connected connector\"}\n");
        return 1;
    }
    if (w) {
        for (k = 0; k < c.nmodes; k++)
            if (modes[k].hdisplay == w && modes[k].vdisplay == h) {
                c.mode = modes[k];
                break;
            }
        if (k == c.nmodes) {
            printf("{\"error\":\"mode %ux%u not offered\"}\n", w, h);
            return 1;
        }
    }
    if (make_buf(&b[0], c.mode.hdisplay, c.mode.vdisplay, 32) || make_buf(&b[1], c.mode.hdisplay, c.mode.vdisplay, 32)) {
        printf("{\"error\":\"dumb buffer\",\"errno\":%d}\n", errno);
        return 1;
    }
    paint(&b[0], 0);
    if (modeset(&c, &b[0]) < 0) {
        printf("{\"error\":\"setcrtc\",\"errno\":%d}\n", errno);
        return 1;
    }
    last = first = t0 = now_us();
    for (i = 1; i <= n; i++) {
        struct drm_mode_crtc_page_flip pf;
        long long t;

        cur ^= 1;
        paint(&b[cur], (uint32_t)i);
        memset(&pf, 0, sizeof(pf));
        pf.crtc_id = crtc_ids[0];
        pf.fb_id = b[cur].fb;
        pf.flags = DRM_MODE_PAGE_FLIP_EVENT;
        if (xioctl(DRM_IOCTL_MODE_PAGE_FLIP, &pf) < 0) {
            printf("{\"error\":\"pageflip\",\"errno\":%d,\"at\":%d}\n", errno, i);
            return 1;
        }
        if (wait_flip_event(5000) < 0) {
            printf("{\"error\":\"no flip event\",\"at\":%d}\n", i);
            return 1;
        }
        t = now_us();
        if (i > 1) {
            long long d = t - last;

            sum += d;
            if (d < mn) mn = d;
            if (d > mx) mx = d;
        }
        last = t;
    }
    printf("{\"flips\":%d,\"width\":%u,\"height\":%u,\"avg_us\":%lld,\"min_us\":%lld,\"max_us\":%lld,\"total_us\":%lld,\"hash\":\"%016llx\"}\n", n, b[0].w, b[0].h,
           n > 1 ? sum / (n - 1) : 0, n > 1 ? mn : 0, mx, last - first, (unsigned long long)frame_hash(b[cur].map, (uint64_t)b[cur].pitch * b[cur].h));
    return 0;
}

static int cmd_dirty(int n)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    struct buf b;
    uint32_t x, y;
    int i;

    if (pick_conn(&c, modes, 64) < 0 || c.nmodes == 0 || c.connection != 1 || make_buf(&b, c.mode.hdisplay, c.mode.vdisplay, 32))
        return 1;
    paint(&b, 0);
    if (modeset(&c, &b) < 0)
        return 1;
    for (i = 1; i <= n; i++) {
        struct drm_mode_fb_dirty_cmd d;
        struct drm_clip_rect clip;
        uint32_t cx = (uint32_t)(i * 37) % (b.w - 64), cy = (uint32_t)(i * 23) % (b.h - 48);

        for (y = cy; y < cy + 48; y++)
            for (x = cx; x < cx + 64; x++)
                ((uint32_t *)(b.map + (uint64_t)y * b.pitch))[x] = 0xff000000u | (uint32_t)(i * 0x010203) | (x ^ y);
        clip.x1 = (uint16_t)cx;
        clip.y1 = (uint16_t)cy;
        clip.x2 = (uint16_t)(cx + 64);
        clip.y2 = (uint16_t)(cy + 48);
        memset(&d, 0, sizeof(d));
        d.fb_id = b.fb;
        d.num_clips = 1;
        d.clips_ptr = (uintptr_t)&clip;
        if (xioctl(DRM_IOCTL_MODE_DIRTYFB, &d) < 0) {
            printf("{\"error\":\"dirtyfb\",\"errno\":%d,\"at\":%d}\n", errno, i);
            return 1;
        }
        usleep(25000);                      /* a frame or two between damages: the flushes are not merged */
    }
    printf("{\"dirty\":%d,\"clip_bytes\":%d,\"hash\":\"%016llx\"}\n", n, 64 * 48 * 4, (unsigned long long)frame_hash(b.map, (uint64_t)b.pitch * b.h));
    return 0;
}

static int cmd_paint(uint32_t r, uint32_t g, uint32_t bl)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    struct buf b;
    uint32_t x, y;

    if (pick_conn(&c, modes, 64) < 0 || c.nmodes == 0 || c.connection != 1 || make_buf(&b, c.mode.hdisplay, c.mode.vdisplay, 32))
        return 1;
    for (y = 0; y < b.h; y++)
        for (x = 0; x < b.w; x++)
            ((uint32_t *)(b.map + (uint64_t)y * b.pitch))[x] = 0xff000000u | r << 16 | g << 8 | bl;
    if (modeset(&c, &b) < 0)
        return 1;
    printf("{\"painted\":1,\"hash\":\"%016llx\"}\n", (unsigned long long)frame_hash(b.map, (uint64_t)b.pitch * b.h));
    return 0;
}

static int cmd_cursor(void)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    struct drm_mode_create_dumb cd;
    struct drm_mode_map_dumb md;
    struct drm_mode_cursor2 cu;
    uint32_t *img, i;
    int step;

    if (pick_conn(&c, modes, 64) < 0)
        return 1;
    memset(&cd, 0, sizeof(cd));
    cd.width = 64;
    cd.height = 64;
    cd.bpp = 32;
    if (xioctl(DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0)
        return 1;
    memset(&md, 0, sizeof(md));
    md.handle = cd.handle;
    if (xioctl(DRM_IOCTL_MODE_MAP_DUMB, &md) < 0)
        return 1;
    img = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.offset);
    if (img == MAP_FAILED)
        return 1;
    for (i = 0; i < 64 * 64; i++)
        img[i] = 0x80000000u | (i * 0x10203u & 0xffffffu);
    memset(&cu, 0, sizeof(cu));
    cu.flags = DRM_MODE_CURSOR_BO;
    cu.crtc_id = crtc_ids[0];
    cu.width = 64;
    cu.height = 64;
    cu.handle = cd.handle;
    cu.hot_x = 3;
    cu.hot_y = 5;
    if (xioctl(DRM_IOCTL_MODE_CURSOR2, &cu) < 0) {
        printf("{\"error\":\"cursor set\",\"errno\":%d}\n", errno);
        return 1;
    }
    for (step = 0; step < 5; step++) {
        struct drm_mode_cursor mv;

        memset(&mv, 0, sizeof(mv));
        mv.flags = DRM_MODE_CURSOR_MOVE;
        mv.crtc_id = crtc_ids[0];
        mv.x = 10 + step * 20;
        mv.y = 20 + step * 10;
        if (xioctl(DRM_IOCTL_MODE_CURSOR, &mv) < 0) {
            printf("{\"error\":\"cursor move\",\"errno\":%d}\n", errno);
            return 1;
        }
        usleep(20000);
    }
    memset(&cu, 0, sizeof(cu));
    cu.flags = DRM_MODE_CURSOR_BO;
    cu.crtc_id = crtc_ids[0];
    if (xioctl(DRM_IOCTL_MODE_CURSOR2, &cu) < 0) {
        printf("{\"error\":\"cursor hide\",\"errno\":%d}\n", errno);
        return 1;
    }
    printf("{\"cursor\":\"ok\"}\n");
    return 0;
}

static int cmd_watch(int seconds)
{
    struct conn c;
    struct drm_mode_modeinfo modes[64];
    int last = -1, changes = 0;
    long long end = now_us() + (long long)seconds * 1000000ll;

    while (now_us() < end) {
        if (pick_conn(&c, modes, 64) == 0 && c.connection != last) {
            printf("{\"t_ms\":%lld,\"connection\":%d,\"modes\":%d,\"width\":%u,\"height\":%u}\n", now_us() / 1000, c.connection, c.nmodes, c.mode.hdisplay, c.mode.vdisplay);
            fflush(stdout);
            last = c.connection;
            changes++;
        }
        usleep(50000);
    }
    return changes > 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int rc;

    if (argc < 2)
        return 2;
    fd = open(getenv("DRM_DEVICE") ? getenv("DRM_DEVICE") : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf("{\"error\":\"open\",\"errno\":%d}\n", errno);
        return 1;
    }
    if (!strcmp(argv[1], "info")) rc = cmd_info();
    else if (!strcmp(argv[1], "flip") && argc >= 3) rc = cmd_flip(atoi(argv[2]), argc - 3, argv + 3);
    else if (!strcmp(argv[1], "dirty") && argc >= 3) rc = cmd_dirty(atoi(argv[2]));
    else if (!strcmp(argv[1], "cursor")) rc = cmd_cursor();
    else if (!strcmp(argv[1], "watch") && argc >= 3) rc = cmd_watch(atoi(argv[2]));
    else if (!strcmp(argv[1], "paint") && argc >= 5) rc = cmd_paint((uint32_t)atoi(argv[2]), (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]));
    else rc = 2;
    fflush(stdout);
    if (getenv("KMS_HOLD"))                 /* keep the framebuffer on the CRTC while a controller reads the host's frame hash (closing the device restores the console) */
        sleep((unsigned)atoi(getenv("KMS_HOLD")));
    return rc;
}
