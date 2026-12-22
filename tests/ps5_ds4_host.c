/* core/target/ps5/ps5_ds4.c against a model of Sony's gamepad table: which entries it writes, when, and what it gives back. */
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../core/target/ps5/ps5_ds4.h"
#include "../core/target/ps5/ps5_fw.h"
#include "lkl_host.h"

int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    return 0;
}

/* The firmware table and the thread calls are not exercised here. */
ps5_u64 ps5_fw(enum ps5_fw_id id) { (void)id; return 0; }
ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *b) { (void)id; (void)b; return 0; }
lkl_thread_t lkl_host_thread_create_bounded(void (*fn)(void *), void *arg, lkl_u32 ms) { (void)fn; (void)arg; (void)ms; return 0; }
int lkl_host_thread_join_bounded(lkl_thread_t t, lkl_u32 ms) { (void)t; (void)ms; return 0; }
int lkl_host_wait_ms_teardown(lkl_u32 *addr, lkl_u32 val, lkl_u32 ms) { (void)addr; (void)val; (void)ms; return 0; }

#define ENTRY 0x1a8
struct entry { _Alignas(8) unsigned char b[ENTRY]; };

static void *slots[16];
static int held;
static void lock(void) { assert(!held); held = 1; }
static void unlock(void) { assert(held); held = 0; }

static const struct ps5_ds4_env model = {
    .hid_lock = lock, .hid_unlock = unlock, .slots = slots, .slot_count = 16, .entry_size = ENTRY,
    .off_vendor = 0x28, .off_product = 0x2a, .off_class = 0xa4, .off_class_gated = 0xa4,
};

static void pad(struct entry *e, unsigned vendor, unsigned product, unsigned cls)
{
    memset(e, 0, sizeof(*e));
    uint16_t v = (uint16_t)vendor, p = (uint16_t)product;
    memcpy(e->b + 0x28, &v, 2);
    memcpy(e->b + 0x2a, &p, 2);
    memcpy(e->b + 0xa4, &cls, 4);
}

static unsigned cls(const struct entry *e)
{
    unsigned v;
    memcpy(&v, e->b + 0xa4, 4);
    return v;
}

int main(void)
{
    struct entry ds4, ds4v2, dualsense, other, allowed, before;

    pad(&ds4, 0x054c, 0x05c4, 1);
    pad(&ds4v2, 0x054c, 0x09cc, 1);
    pad(&dualsense, 0x054c, 0x0ce6, 1);
    pad(&other, 0x057e, 0x05c4, 1);
    pad(&allowed, 0x054c, 0x09cc, 0);
    slots[0] = &dualsense; slots[1] = &ds4; slots[2] = &other; slots[3] = &allowed;
    before = dualsense;

    ps5_ds4_set_env(&model);
    ps5_ds4_tick();
    assert(cls(&ds4) == 2);                                     /* connected before the app started */
    assert(!memcmp(&dualsense, &before, sizeof(before)));       /* never a DualSense, */
    assert(cls(&other) == 1 && cls(&allowed) == 0);             /* another vendor's pad, or a class that is not "refused" */

    slots[9] = &ds4v2;                                          /* connects during the session */
    ps5_ds4_tick();
    assert(cls(&ds4v2) == 2);

    pad(&ds4, 0x054c, 0x05c4, 1);                               /* reconnects: the kernel assigns the class again */
    ps5_ds4_tick();
    assert(cls(&ds4) == 2);

    slots[9] = &allowed;                                        /* gone, its slot taken by another pad */
    ps5_ds4_restore();
    assert(cls(&ds4) == 1 && cls(&ds4v2) == 2 && cls(&allowed) == 0);    /* only what is still there and was changed */
    assert(!held);

    struct ps5_ds4_env bad = model;                             /* the two class stores disagree: off */
    bad.off_class_gated = 0xa8;
    pad(&ds4, 0x054c, 0x05c4, 1);
    ps5_ds4_set_env(&bad);
    ps5_ds4_tick();
    assert(cls(&ds4) == 1);
    bad = model;
    bad.entry_size = 0x80;                                      /* a field outside the entry: off */
    ps5_ds4_set_env(&bad);
    ps5_ds4_tick();
    assert(cls(&ds4) == 1);
    puts("ps5_ds4_host: ok");
    return 0;
}
