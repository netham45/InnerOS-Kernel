/* A DualShock 4 and a PS5 app.
 *
 * Sony's HID layer gives every connected gamepad a "class".  The mbus server (SceSysCore) reads it to decide who may use the pad: a
 * DualShock 4 is PS5_DS4_CLASS_REFUSED, which disables its port for every PS5 process and raises "Can't use DS4 controller to play PS5
 * games", whatever the process asks for.  PS5_DS4_CLASS_PERMITTED, which the kernel itself gives to some gamepads, disables it only for
 * a process that has not called sceMbusSetHidPermittedUsableMode(1).  The frontend makes that call, so changing a connected DualShock 4
 * from the first class to the second unlocks it for this app.  This is a data write to one field of one table entry; no Sony code is
 * patched.
 *
 * The write is made under the HID layer's own lock, which is held whenever an entry is added to or freed from the table, and only on an
 * entry that reads as a DualShock 4 with the refused class.  The kernel assigns the class again when a pad reconnects, so the table is
 * watched for as long as the core runs; on a normal halt the pads changed here get their class back.
 *
 * SceSysCore reads the class when a title starts, before this core boots, so the resident loader's step (the staged 504 call,
 * stage INIT, in the loader's own thread right before the launcher starts the title) makes one pass first: ps5_ds4_pass, the
 * same scan under the same lock, taken with the kernel's try variant so the launch never waits for it. */
#include "ps5_ds4.h"
#include "ps5_fw.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...);            /* the core log ring */

#define SLOTS_MAX       32u
#define PERIOD_MS       100u
#define PASS_TRIES      64u             /* ps5_ds4_pass: attempts at the HID lock, PASS_SPIN pauses apart (about 1M pauses: ms, at most ~20 ms), then it skips */
#define PASS_SPIN       16384u
#define SONY_VENDOR     0x054cu
#define DS4_PRODUCT     0x05c4u         /* DualShock 4 */
#define DS4_V2_PRODUCT  0x09ccu         /* DualShock 4, second revision */
#define DS4_USB_PRODUCT 0x0ba0u         /* DualShock 4 USB wireless adaptor */

struct change { unsigned slot, product, cls; int wrote; };

static const struct ps5_ds4_env *g_env;
static struct ps5_ds4_env g_fw_env;
/* What each slot of the table held when last logged, whoever's pad it is: one line per change, so a log shows whether a controller
 * reached Sony's table at all, under which ids and with which class. */
static struct { lkl_u64 ids; lkl_u32 cls; } g_census[SLOTS_MAX];
static int g_census_said;
static const void *g_seen[SLOTS_MAX];           /* the DualShock 4 entry last reported per slot */
static const void *g_changed[SLOTS_MAX];        /* the entry whose class this core changed */
static lkl_thread_t g_thread;
static lkl_u32 g_stop;

static int field_fits(const struct ps5_ds4_env *e, lkl_u32 off, lkl_u32 bytes)
{
    return off % bytes == 0 && off < e->entry_size && bytes <= e->entry_size - off;
}

void ps5_ds4_set_env(const struct ps5_ds4_env *env)
{
    unsigned i;

    if (env != 0 && !(env->slot_count != 0 && env->slot_count <= SLOTS_MAX && field_fits(env, env->off_vendor, sizeof(lkl_u16)) &&
                      field_fits(env, env->off_product, sizeof(lkl_u16)) && field_fits(env, env->off_class, sizeof(lkl_u32)) &&
                      env->off_class == env->off_class_gated)) {
        lkl_printf("ds4: off: this firmware's gamepad layout does not fit\n");
        env = 0;
    }
    g_env = env;
    for (i = 0; i < SLOTS_MAX; i++) {
        g_seen[i] = g_changed[i] = 0;
        g_census[i].ids = 0;
        g_census[i].cls = 0;
    }
    g_census_said = 0;
}

void ps5_ds4_bind(const struct ps5_bases *b)
{
    static const enum ps5_fw_id ids[] = {
        PS5_FW_PS5_FUNC_HID_BT_LOCK, PS5_FW_PS5_FUNC_HID_BT_UNLOCK, PS5_FW_PS5_DATA_HID_PAD_SLOTS, PS5_FW_PS5_CONST_HID_PAD_SLOT_COUNT,
        PS5_FW_PS5_SIZE_HID_PAD_ENTRY, PS5_FW_PS5_OFF_HID_PAD_ENTRY_VENDOR, PS5_FW_PS5_OFF_HID_PAD_ENTRY_PRODUCT,
        PS5_FW_PS5_OFF_HID_PAD_ENTRY_CLASS, PS5_FW_PS5_OFF_HID_PAD_ENTRY_CLASS_GATED,
    };

    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        if (!ps5_fw_has(ids[i])) {
            lkl_printf("ds4: off: firmware ID %s did not resolve\n", ps5_fw_name(ids[i]));
            ps5_ds4_set_env(0);
            return;
        }
    g_fw_env.hid_lock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_LOCK, b);
    g_fw_env.hid_unlock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_UNLOCK, b);
    g_fw_env.slots = (void *const *)ps5_fw_text(PS5_FW_PS5_DATA_HID_PAD_SLOTS, b);
    g_fw_env.slot_count = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_HID_PAD_SLOT_COUNT);
    g_fw_env.entry_size = (ps5_u32)ps5_fw(PS5_FW_PS5_SIZE_HID_PAD_ENTRY);
    g_fw_env.off_vendor = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_HID_PAD_ENTRY_VENDOR);
    g_fw_env.off_product = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_HID_PAD_ENTRY_PRODUCT);
    g_fw_env.off_class = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_HID_PAD_ENTRY_CLASS);
    g_fw_env.off_class_gated = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_HID_PAD_ENTRY_CLASS_GATED);
    /* Only a caller that must not wait (the loader's pass before the title starts) needs these; without them it skips its pass. */
    if (ps5_fw_has(PS5_FW_PS5_FUNC_MTX_TRYLOCK_FLAGS) && ps5_fw_has(PS5_FW_PS5_DATA_HID_BT_MTX_WORD)) {
        g_fw_env.mtx_trylock = (int (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_PS5_FUNC_MTX_TRYLOCK_FLAGS, b);
        g_fw_env.hid_mtx_word = (void *)ps5_fw_text(PS5_FW_PS5_DATA_HID_BT_MTX_WORD, b);
    } else {
        g_fw_env.mtx_trylock = 0;
        g_fw_env.hid_mtx_word = 0;
    }
    ps5_ds4_set_env(&g_fw_env);
}

/* A table pointer this file may read through: in the kernel's half of the address space, and aligned for the 32-bit class field.  Sony's
 * allocator puts these entries at addresses that are 4 mod 8 (live 10.60 captures), so nothing stronger may be asked.  (Host test: any
 * address.) */
static int plausible(const lkl_u8 *entry)
{
#ifdef PS5_DS4_HOST
    return ((lkl_u64)entry & 3u) == 0;
#else
    return ((lkl_u64)entry & 3u) == 0 && (lkl_u64)entry >> 47 == ~0ull >> 47;
#endif
}

static int is_ds4(const lkl_u8 *entry, unsigned *product)
{
    *product = *(const volatile lkl_u16 *)(entry + g_env->off_product);
    return *(const volatile lkl_u16 *)(entry + g_env->off_vendor) == SONY_VENDOR &&
           (*product == DS4_PRODUCT || *product == DS4_V2_PRODUCT || *product == DS4_USB_PRODUCT);
}

/* One pass over the gamepad table; the caller holds the HID lock.  Fills c with what to report and returns how many. */
static unsigned scan(struct change *c)
{
    unsigned i, n = 0;

    for (i = 0; i < g_env->slot_count; i++) {
        lkl_u8 *entry = g_env->slots[i];
        volatile lkl_u32 *cls;
        unsigned product;
        lkl_u32 v;
        int wrote = 0;

        if (entry == 0 || !plausible(entry) || !is_ds4(entry, &product)) {
            g_seen[i] = g_changed[i] = 0;
            continue;
        }
        cls = (volatile lkl_u32 *)(entry + g_env->off_class);
        v = *cls;
        if (v == PS5_DS4_CLASS_REFUSED) {
            *cls = PS5_DS4_CLASS_PERMITTED;
            g_changed[i] = entry;
            wrote = 1;
        } else if (v == PS5_DS4_CLASS_PERMITTED) {
            g_changed[i] = entry;       /* the kernel never gives a DualShock 4 this class: an earlier InnerOS run did; the halt gives it back */
        }
        if (wrote || g_seen[i] != entry)
            c[n++] = (struct change){ .slot = i, .product = product, .cls = v, .wrote = wrote };
        g_seen[i] = entry;
    }
    return n;
}

/* Log the table's changes.  Takes the HID lock itself. */
static void census(void)
{
    struct { unsigned slot, vendor, product, cls; int used; lkl_u64 rejected; } c[SLOTS_MAX];
    unsigned i, n = 0;

    g_env->hid_lock();
    for (i = 0; i < g_env->slot_count; i++) {
        const lkl_u8 *entry = g_env->slots[i];
        lkl_u64 ids = 0;
        lkl_u32 cls = 0;
        unsigned vendor = 0, product = 0;
        lkl_u64 rejected = 0;

        if (entry != 0 && plausible(entry)) {
            vendor = *(const volatile lkl_u16 *)(entry + g_env->off_vendor);
            product = *(const volatile lkl_u16 *)(entry + g_env->off_product);
            cls = *(const volatile lkl_u32 *)(entry + g_env->off_class);
            ids = 1ull << 32 | (lkl_u32)vendor << 16 | product;
        } else if (entry != 0) {
            rejected = (lkl_u64)entry;          /* never skipped in silence: said once per address */
            ids = rejected;
        }
        if (ids != g_census[i].ids || cls != g_census[i].cls) {
            g_census[i].ids = ids;
            g_census[i].cls = cls;
            c[n].slot = i;
            c[n].vendor = vendor;
            c[n].product = product;
            c[n].cls = cls;
            c[n].rejected = rejected;
            c[n++].used = ids != 0;
        }
    }
    g_env->hid_unlock();
    if (!g_census_said) {
        g_census_said = 1;
        lkl_printf("padtab: watching %u slots\n", g_env->slot_count);
    }
    for (i = 0; i < n; i++) {
        if (c[i].rejected)
            lkl_printf("padtab: slot %u entry %llx skipped: not an aligned kernel address\n", c[i].slot, (unsigned long long)c[i].rejected);
        else if (c[i].used)
            lkl_printf("padtab: slot %u %04x:%04x class %u\n", c[i].slot, c[i].vendor, c[i].product, c[i].cls);
        else
            lkl_printf("padtab: slot %u free\n", c[i].slot);
    }
}

static void report(const struct change *c, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (c[i].wrote)
            lkl_printf("ds4: slot %u 054c:%04x class %u -> %u\n", c[i].slot, c[i].product, c[i].cls, PS5_DS4_CLASS_PERMITTED);
        else
            lkl_printf("ds4: slot %u 054c:%04x class %u, not changed\n", c[i].slot, c[i].product, c[i].cls);
    }
}

void ps5_ds4_tick(void)
{
    struct change c[SLOTS_MAX];
    unsigned n;

    if (g_env == 0)
        return;
    census();                           /* what the kernel put there, before this file changes anything */
    g_env->hid_lock();
    n = scan(c);
    g_env->hid_unlock();
    report(c, n);
}

int ps5_ds4_pass(void)
{
    struct change c[SLOTS_MAX];
    unsigned i, tries, spin, n;

    if (!g_env || !g_env->mtx_trylock || !g_env->hid_mtx_word) {
        lkl_printf("ds4: pass skipped: %s\n", !g_env ? "off" : "no try variant of the HID lock on this firmware");
        return PS5_DS4_PASS_OFF;
    }
    if (g_thread)
        return PS5_DS4_PASS_OFF;        /* the watcher owns the table */
    /* Sony's lock function is mtx_lock(word, 0, 0, 0); its try variant takes the same arguments.  It never waits: busy = 0. */
    for (tries = PASS_TRIES; !g_env->mtx_trylock(g_env->hid_mtx_word, 0, 0, 0);) {
        if (!--tries) {
            lkl_printf("ds4: pass skipped: the HID lock stayed busy\n");
            return PS5_DS4_PASS_BUSY;
        }
        for (spin = PASS_SPIN; spin; spin--)
            __builtin_ia32_pause();
    }
    /* Report every DualShock 4 the pass finds; one at class 2 is counted as changed again by scan. */
    for (i = 0; i < SLOTS_MAX; i++)
        g_seen[i] = g_changed[i] = 0;
    n = scan(c);
    g_env->hid_unlock();
    report(c, n);
    if (!n)
        lkl_printf("ds4: pass: no DualShock 4 connected\n");
    return PS5_DS4_PASS_DONE;
}

void ps5_ds4_restore(void)
{
    unsigned i, product, restored = 0;

    if (g_env == 0)
        return;
    g_env->hid_lock();
    for (i = 0; i < g_env->slot_count; i++) {
        lkl_u8 *entry = g_env->slots[i];

        if (entry != 0 && entry == g_changed[i] && is_ds4(entry, &product) &&
            *(volatile lkl_u32 *)(entry + g_env->off_class) == PS5_DS4_CLASS_PERMITTED) {
            *(volatile lkl_u32 *)(entry + g_env->off_class) = PS5_DS4_CLASS_REFUSED;
            restored++;
        }
        g_changed[i] = 0;
    }
    g_env->hid_unlock();
    if (restored != 0)
        lkl_printf("ds4: %u pad(s) given their class back\n", restored);
}

static void watcher(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) == 0) {
        ps5_ds4_tick();
        (void)lkl_host_wait_ms_teardown(&g_stop, 0, PERIOD_MS);
    }
}

void ps5_ds4_start(void)
{
    if (g_env == 0 || g_thread != 0)
        return;
    g_stop = 0;
    g_thread = lkl_host_thread_create_bounded(watcher, 0, 2000);
    if (g_thread == 0)
        lkl_printf("ds4: off (no thread)\n");
}

int ps5_ds4_stop(void)
{
    int rc;

    if (g_thread == 0)
        return 0;
    __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);
    rc = lkl_host_thread_join_bounded(g_thread, 3000);
    if (rc == 0) {
        g_thread = 0;
        ps5_ds4_restore();
    }
    return rc;
}
