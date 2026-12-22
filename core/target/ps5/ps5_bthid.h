/* ps5_bthid.h - Bluetooth gamepads Sony's kernel drops, handed to the guest as raw HID devices (core/dev/lkl_rawhid.h).  See ps5_bthid.c. */
#ifndef PS5_BTHID_H
#define PS5_BTHID_H

#include "ps5_abi.h"

/* The Sony entries and data ps5_bthid.c uses.  Production binds them from the firmware table; the host test supplies a model. */
struct ps5_bthid_env {
    int (*device_list)(ps5_u64 addr, void *records, int max, int user);   /* bt list body: 0x100-byte records, count or a negative Sony error */
    int (*conn_state)(ps5_u64 addr);
    int (*descriptor)(ps5_u64 addr, void *buf, int cap);                   /* HID report descriptor: its length, or a negative error */
    int (*submit)(ps5_u64 addr, void *xfer);                               /* queue one HID transfer */
    void (*hid_lock)(void);                                                /* the lock of Sony's HID layer around its Bluetooth device table */
    void (*hid_unlock)(void);
    void *const *hid_table;                                                /* 32 pointers: u32 transport (2 = Bluetooth) at 0, BT address at 8 */
    void *(*alloc)(unsigned long bytes);                                   /* kernel memory that outlives the core: never freed */
};

void ps5_bthid_set_env(const struct ps5_bthid_env *env);   /* NULL = the feature is off */
void ps5_bthid_bind(const struct ps5_bases *b);            /* ps5_tables_build: the environment from the firmware table */
/* One pass of the poller: `now_ms` is a monotonic millisecond clock.  Returns nonzero while a device is being streamed (the caller then
 * polls every millisecond, otherwise every LKL_BTHID_IDLE_MS). */
int ps5_bthid_tick(ps5_u64 now_ms);
#define PS5_BTHID_IDLE_MS 100u
/* Boot / halt: the poller thread.  Start is a no-op without an environment.  Stop returns only after the thread can no longer call Sony
 * or the raw HID device; transfers still queued at Sony stay valid (their memory is never freed). */
void ps5_bthid_start(void);
int ps5_bthid_stop(void);

#endif
