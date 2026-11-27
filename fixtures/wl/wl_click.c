/*
 * wl_click.c - inject a pointer click into a wlroots compositor through zwlr_virtual_pointer_v1 (what a console's input path does for a window):
 *     wl_click X Y [EXTENT_W EXTENT_H]      absolute position in the output's logical space (extent default 1920 1080), press + release of BTN_LEFT
 * Test tool of the VM gates (the Windows benchmarks have no command line to start a run); built in the guest against wlr-virtual-pointer-unstable-v1.xml of the wlroots source.
 */
#define _GNU_SOURCE
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

static struct wl_seat *seat;
static struct zwlr_virtual_pointer_manager_v1 *manager;

static void global(void *d, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version)
{
    (void)d;
    if (!strcmp(interface, "wl_seat") && !seat)
        seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(interface, "zwlr_virtual_pointer_manager_v1"))
        manager = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, version < 2 ? version : 2);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener listener = { global, global_remove };

static uint32_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int main(int argc, char **argv)
{
    struct wl_display *display = wl_display_connect(NULL);
    uint32_t x, y, w = 1920, h = 1080;

    if (argc < 3 || !display) {
        fprintf(stderr, "usage: wl_click X Y [W H] (WAYLAND_DISPLAY / XDG_RUNTIME_DIR)\n");
        return 2;
    }
    x = (uint32_t)atoi(argv[1]);
    y = (uint32_t)atoi(argv[2]);
    if (argc >= 5) {
        w = (uint32_t)atoi(argv[3]);
        h = (uint32_t)atoi(argv[4]);
    }
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &listener, NULL);
    wl_display_roundtrip(display);
    if (!manager) {
        fprintf(stderr, "wl_click: no zwlr_virtual_pointer_manager_v1\n");
        return 3;
    }
    struct zwlr_virtual_pointer_v1 *p = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(manager, seat);
    zwlr_virtual_pointer_v1_motion_absolute(p, now_ms(), x, y, w, h);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(display);
    usleep(150000);
    zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(display);
    usleep(80000);
    zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(display);
    printf("clicked %u,%u of %ux%u\n", x, y, w, h);
    return 0;
}
