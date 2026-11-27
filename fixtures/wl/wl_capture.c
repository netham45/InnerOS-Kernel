/* wl_capture: one wlr-screencopy frame of the first wl_output of the compositor named by WAYLAND_DISPLAY, written as a binary PPM (P6) to argv[1], plus a one-line summary
 * (size, distinct colors, the most common ones) on stdout.  Build: wayland-scanner client-header/private-code wlr-screencopy-unstable-v1.xml (wlroots/protocol), cc wl_capture.c
 * wlr-screencopy-unstable-v1-protocol.c -lwayland-client.  Exit 0 only if the compositor delivered the frame. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <wayland-client.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"

static struct wl_shm *shm;
static struct wl_output *output;
static struct zwlr_screencopy_manager_v1 *mgr;
static uint32_t fmt, width, height, stride;
static int got_buffer, ready, failed;
static void *data;
static struct wl_buffer *buffer;

static void reg(void *d, struct wl_registry *r, uint32_t id, const char *iface, uint32_t v)
{
    (void)d;
    if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(iface, "wl_output") && !output) output = wl_registry_bind(r, id, &wl_output_interface, 1);
    else if (!strcmp(iface, "zwlr_screencopy_manager_v1")) mgr = wl_registry_bind(r, id, &zwlr_screencopy_manager_v1_interface, 1);
    (void)v;
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener rl = { reg, reg_remove };

static void f_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format, uint32_t w, uint32_t h, uint32_t s)
{
    (void)d; (void)f;
    if (got_buffer) return;
    fmt = format; width = w; height = h; stride = s; got_buffer = 1;
}
static void f_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) { (void)d; (void)f; (void)flags; }
static void f_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) { (void)d; (void)f; (void)a; (void)b; (void)c; ready = 1; }
static void f_failed(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; failed = 1; }
static void f_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void f_linux_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format, uint32_t w, uint32_t h) { (void)d; (void)f; (void)format; (void)w; (void)h; }
static void f_buffer_done(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; }
static const struct zwlr_screencopy_frame_v1_listener fl = { f_buffer, f_flags, f_ready, f_failed, f_damage, f_linux_dmabuf, f_buffer_done };

int main(int argc, char **argv)
{
    struct wl_display *dpy = wl_display_connect(NULL);
    struct wl_registry *r;
    struct zwlr_screencopy_frame_v1 *frame;
    int fd;
    FILE *out;
    uint32_t y, x;
    uint32_t colors[8] = { 0 };
    unsigned counts[8] = { 0 }, distinct = 0, total = 0;

    if (!dpy || argc < 2) { fprintf(stderr, "wl_capture: no display or no output path\n"); return 2; }
    r = wl_display_get_registry(dpy);
    wl_registry_add_listener(r, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (!shm || !output || !mgr) { fprintf(stderr, "wl_capture: missing wl_shm/wl_output/zwlr_screencopy_manager_v1\n"); return 3; }
    frame = zwlr_screencopy_manager_v1_capture_output(mgr, 0, output);
    zwlr_screencopy_frame_v1_add_listener(frame, &fl, NULL);
    while (!got_buffer && !failed && wl_display_dispatch(dpy) >= 0) ;
    if (!got_buffer) { fprintf(stderr, "wl_capture: no buffer event\n"); return 4; }
    fd = memfd_create("cap", 0);
    if (fd < 0 || ftruncate(fd, (off_t)stride * height)) return 5;
    data = mmap(NULL, (size_t)stride * height, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    {
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, stride * height);
        buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, fmt);
        wl_shm_pool_destroy(pool);
    }
    zwlr_screencopy_frame_v1_copy(frame, buffer);
    while (!ready && !failed && wl_display_dispatch(dpy) >= 0) ;
    if (!ready) { fprintf(stderr, "wl_capture: the compositor failed the copy\n"); return 6; }
    out = fopen(argv[1], "wb");
    fprintf(out, "P6\n%u %u\n255\n", width, height);
    for (y = 0; y < height; y++) {
        const uint8_t *row = (const uint8_t *)data + (size_t)y * stride;
        for (x = 0; x < width; x++) {    /* XRGB8888/ARGB8888 little endian: B G R A */
            uint8_t px[3] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4] };
            uint32_t c = (px[0] << 16) | (px[1] << 8) | px[2];
            unsigned i;
            fwrite(px, 1, 3, out);
            if (((x | y) & 3) == 0) {
                total++;
                for (i = 0; i < distinct && i < 8; i++) if (colors[i] == c) break;
                if (i == distinct && distinct < 8) { colors[distinct] = c; counts[distinct++] = 0; }
                if (i < 8) counts[i]++;
            }
        }
    }
    fclose(out);
    printf("capture %ux%u format 0x%x sampled %u distinct(first 8) %u:", width, height, fmt, total, distinct);
    for (x = 0; x < distinct; x++) printf(" %06x=%u", colors[x], counts[x]);
    printf("\n");
    return 0;
}
