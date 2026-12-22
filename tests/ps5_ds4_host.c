/* core/target/ps5/ps5_ds4.c against a model of Sony's gamepad table: which entries it writes, when, and what it gives back. */
#include <assert.h>
#include <limits.h>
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
static int missing_id = -1;                     /* the one ID this "firmware" did not resolve */
int ps5_fw_has(enum ps5_fw_id id) { return (int)id != missing_id; }
const char *ps5_fw_name(enum ps5_fw_id id) { (void)id; return "test-id"; }
ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *b) { (void)id; (void)b; return 0; }
lkl_thread_t lkl_host_thread_create_bounded(void (*fn)(void *), void *arg, lkl_u32 ms) { (void)fn; (void)arg; (void)ms; return 0; }
int lkl_host_thread_join_bounded(lkl_thread_t t, lkl_u32 ms) { (void)t; (void)ms; return 0; }
int lkl_host_wait_ms_teardown(lkl_u32 *addr, lkl_u32 val, lkl_u32 ms) { (void)addr; (void)val; (void)ms; return 0; }

#define ENTRY 0x1a8
struct entry { _Alignas(4) unsigned char b[ENTRY]; };

static void *slots[16];
static int held;
static void lock(void) { assert(!held); held = 1; }
static void unlock(void) { assert(held); held = 0; }

static const struct ps5_ds4_env model = {
    .hid_lock = lock, .hid_unlock = unlock, .slots = slots, .slot_count = 16, .entry_size = ENTRY,
    .off_vendor = 0x28, .off_product = 0x2a, .off_class = 0xa4, .off_class_gated = 0xa4,
};

/* The kernel's try variant on the HID lock's word: busy for the first `busy` attempts (UINT_MAX = for ever). */
static uint64_t mtx_word;
static unsigned busy, attempts;
static int trylock(void *word, int opts, const char *file, int line)
{
    assert(word == &mtx_word && opts == 0 && file == NULL && line == 0);
    attempts++;
    if (busy != 0) {
        if (busy != UINT_MAX)
            busy--;
        return 0;
    }
    assert(!held);
    held = 1;
    return 1;
}

static const struct ps5_ds4_env loader = {
    .hid_lock = lock, .hid_unlock = unlock, .slots = slots, .slot_count = 16, .entry_size = ENTRY,
    .off_vendor = 0x28, .off_product = 0x2a, .off_class = 0xa4, .off_class_gated = 0xa4,
    .mtx_trylock = trylock, .hid_mtx_word = &mtx_word,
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
    /* Sony's entries are 4 mod 8, as in the live 10.60 captures (0xffff8dd85191581c). */
    static struct { _Alignas(8) unsigned char skew[4]; struct entry e; } at[5];
#define ds4 at[0].e
#define ds4v2 at[1].e
#define dualsense at[2].e
#define other at[3].e
#define allowed at[4].e
    struct entry before;

    assert(((uintptr_t)&ds4 & 7u) == 4);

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

    static _Alignas(8) unsigned char odd[ENTRY + 2];           /* not a 4-aligned address: left alone, the census says why */
    pad(&ds4, 0x054c, 0x05c4, 1);
    memcpy(odd + 2, ds4.b, ENTRY);
    slots[5] = odd + 2;
    ps5_ds4_tick();
    assert(odd[2 + 0xa4] == 1);
    slots[5] = NULL;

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
    pad(&ds4, 0x054c, 0x05c4, 1);
    missing_id = PS5_FW_PS5_OFF_HID_PAD_ENTRY_CLASS;            /* a firmware without one of the IDs: bound off, nothing written */
    struct ps5_bases bases = {0};
    ps5_ds4_set_env(&model);
    ps5_ds4_bind(&bases);
    ps5_ds4_tick();
    assert(cls(&ds4) == 1);

    /* The loader step's pass (ps5_ds4_pass): a fresh bind each step, the HID lock only through the try variant. */
    memset(slots, 0, sizeof(slots));
    ps5_ds4_set_env(&loader);
    attempts = 0;
    assert(ps5_ds4_pass() == PS5_DS4_PASS_DONE && attempts == 1 && !held);         /* no DualShock 4 */

    pad(&dualsense, 0x054c, 0x0ce6, 1);                         /* DualSense only: not a byte changes */
    before = dualsense;
    slots[2] = &dualsense;
    assert(ps5_ds4_pass() == PS5_DS4_PASS_DONE && !held);
    assert(!memcmp(&dualsense, &before, sizeof(before)));

    pad(&ds4, 0x054c, 0x05c4, 1);                               /* a DualShock 4 connected before the launch: class 1 -> 2 */
    pad(&ds4v2, 0x054c, 0x09cc, 2);                             /* one a killed core left at class 2: kept, and counted as ours */
    slots[5] = &ds4;
    slots[11] = &ds4v2;
    ps5_ds4_set_env(&loader);
    assert(ps5_ds4_pass() == PS5_DS4_PASS_DONE && !held);
    assert(cls(&ds4) == 2 && cls(&ds4v2) == 2 && !memcmp(&dualsense, &before, sizeof(before)));
    assert(ps5_ds4_pass() == PS5_DS4_PASS_DONE && cls(&ds4) == 2);                 /* already class 2: nothing to do */
    ps5_ds4_restore();                                          /* the core's normal halt: both get class 1 back */
    assert(cls(&ds4) == 1 && cls(&ds4v2) == 1 && !held);

    attempts = 0;                                               /* the lock held for a moment: taken on a later attempt */
    busy = 3;
    assert(ps5_ds4_pass() == PS5_DS4_PASS_DONE && attempts == 4 && cls(&ds4) == 2 && !held);

    pad(&ds4, 0x054c, 0x05c4, 1);                               /* the lock stays busy: bounded, skipped, nothing read or written */
    attempts = 0;
    busy = UINT_MAX;
    assert(ps5_ds4_pass() == PS5_DS4_PASS_BUSY && attempts == 64 && cls(&ds4) == 1 && !held);
    busy = 0;

    struct ps5_ds4_env no_try = loader;                         /* a firmware without the try variant: the pass is skipped */
    no_try.mtx_trylock = NULL;
    no_try.hid_mtx_word = NULL;
    ps5_ds4_set_env(&no_try);
    assert(ps5_ds4_pass() == PS5_DS4_PASS_OFF && cls(&ds4) == 1 && !held);
    ps5_ds4_set_env(NULL);                                      /* the feature off (a firmware ID missing) */
    assert(ps5_ds4_pass() == PS5_DS4_PASS_OFF && cls(&ds4) == 1);
    puts("ps5_ds4_host: ok");
    return 0;
}
