/* ps5_ds4.h - let this app, and not other PS5 titles, use a DualShock 4.  See ps5_ds4.c. */
#ifndef PS5_DS4_H
#define PS5_DS4_H

#include "ps5_abi.h"

/* Sony's gamepad table and the fields of one entry, all found in the image by the firmware recipes (ps5/fw/registry.d/bthid.json). */
struct ps5_ds4_env {
    void (*hid_lock)(void);             /* the lock of Sony's HID layer: entries are added and freed under it */
    void (*hid_unlock)(void);
    void *const *slots;                 /* slot_count pointers to connected gamepads, NULL = free */
    ps5_u32 slot_count, entry_size;
    ps5_u32 off_vendor, off_product;
    ps5_u32 off_class;                  /* who may use the pad: PS5_DS4_CLASS_* */
    ps5_u32 off_class_gated;            /* the same field, from the store that writes PS5_DS4_CLASS_PERMITTED on this firmware */
    /* The kernel's own try variant of the HID lock (ps5_ds4_pass), both or neither: hid_lock is mtx_lock on hid_mtx_word. */
    int (*mtx_trylock)(void *word, int opts, const char *file, int line);   /* 1 = taken, 0 = busy */
    void *hid_mtx_word;
};

/* The values SceSysCore's mbus server acts on (any other value, 0 included: no restriction). */
#define PS5_DS4_CLASS_REFUSED   1u      /* no PS5 process may use the pad */
#define PS5_DS4_CLASS_PERMITTED 2u      /* only a PS5 process that called sceMbusSetHidPermittedUsableMode(1) */
/* The kernel itself never gives a DualShock 4 PS5_DS4_CLASS_PERMITTED, so a connected DualShock 4 that reads it was changed by an
 * InnerOS core (one that did not halt normally): a pass or tick counts it as changed, and the next normal halt gives its class back. */

/* NULL = the feature is off.  A layout that does not hold together is refused and logged. */
void ps5_ds4_set_env(const struct ps5_ds4_env *env);
void ps5_ds4_bind(const struct ps5_bases *b);      /* ps5_tables_build: the environment from the firmware table */
void ps5_ds4_tick(void);                           /* one pass over the gamepad table */
/* The loader step's pass (stage INIT, the loader's own thread, right before the title starts): one tick that never waits for the
 * HID lock.  It takes the lock with the kernel's try variant, a bounded number of times, and skips (logged) when it stays busy or
 * the firmware has no try variant.  Never with the watcher running. */
enum {
    PS5_DS4_PASS_DONE,
    PS5_DS4_PASS_OFF,                              /* off, no try variant, or the watcher owns the table */
    PS5_DS4_PASS_BUSY                              /* the HID lock stayed busy: nothing read or written */
};
int ps5_ds4_pass(void);
void ps5_ds4_restore(void);                        /* give every pad this core changed, and is still connected, its class back */
/* Boot / halt: the watcher thread.  Stop returns only after the classes are restored. */
void ps5_ds4_start(void);
int ps5_ds4_stop(void);

#endif
