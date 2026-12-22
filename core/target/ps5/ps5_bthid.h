/* ps5_bthid.h - Bluetooth gamepads Sony's kernel drops, handed to the guest as raw HID devices (core/dev/lkl_rawhid.h).  See ps5_bthid.c. */
#ifndef PS5_BTHID_H
#define PS5_BTHID_H

#include "ps5_abi.h"

/* Sony's structure fields and values, all found in the image by the firmware recipes (ps5/fw/registry.d/bthid.json). */
struct ps5_bthid_layout {
    /* one record of the stack's device list */
    ps5_u32 rec_size, rec_flags, rec_vendor, rec_product, rec_version, rec_name, rec_name_len;
    ps5_u32 hid_flag;                   /* record flags: the device has HID service data */
    ps5_u32 ready_mask;                 /* bit n: connection state n carries reports */
    /* the HID layer's table of Bluetooth devices */
    ps5_u32 table_count, entry_transport_bt, entry_addr;
    /* a transfer record (its forward link is its first word) */
    ps5_u32 xfer_prev, xfer_type, xfer_buf, xfer_len, xfer_callback;
    ps5_u32 xfer_type_out;              /* type: send an output report (an input transfer has type zero) */
    ps5_u32 xfer_queued;                /* submit: this transfer is already on the queue */
    ps5_u32 find_by_address;            /* record lookup mode */
};

/* The Sony entries and data ps5_bthid.c uses.  Production binds them from the firmware table; the host test supplies a model. */
struct ps5_bthid_env {
    int (*device_list)(ps5_u64 addr, void *records, int max, int user);   /* count or a negative Sony error */
    int (*conn_state)(ps5_u64 addr);
    int (*descriptor)(ps5_u64 addr, void *buf, int cap);                   /* HID report descriptor: its length, or a negative error */
    int (*submit)(ps5_u64 addr, void *xfer);                               /* queue one HID transfer */
    int (*bt_lock)(void);                                                  /* the stack's own sleep lock: zero = held */
    int (*bt_unlock)(int rc);
    void *(*record_find)(void *controller, unsigned mode, ps5_u64 addr);   /* the stack's record of a connection, or NULL (lock held) */
    void (*hid_lock)(void);                                                /* the lock of Sony's HID layer around its Bluetooth device table */
    void (*hid_unlock)(void);
    void *const *hid_table;                                                /* table_count pointers */
    void *(*alloc)(unsigned long bytes);                                   /* kernel memory that outlives the core: never freed */
    struct ps5_bthid_layout l;
};

/* NULL = the feature is off.  An environment whose layout does not fit this file's buffers is refused and logged. */
void ps5_bthid_set_env(const struct ps5_bthid_env *env);
void ps5_bthid_bind(const struct ps5_bases *b);            /* ps5_tables_build: the environment from the firmware table */
/* One pass of the poller: `now_ms` is a monotonic millisecond clock.  Returns nonzero while a device is being streamed (the caller then
 * polls every millisecond, otherwise every PS5_BTHID_IDLE_MS). */
int ps5_bthid_tick(ps5_u64 now_ms);
#define PS5_BTHID_IDLE_MS 100u
/* DualShock 4 rumble (ps5_bthid.c): the frontend's levels for its player's DualShock 4 on Bluetooth, `addr` as the pad library's device
 * record gives it.  Any thread; the poller writes it to the controller.  0, LKL_EINVAL (player or address), LKL_ENXIO (no Bluetooth
 * environment, or halted) or LKL_ENODEV (nonzero levels for an address that is not a connected 054c:05c4 or 054c:09cc Sony's HID layer
 * holds). */
#define PS5_BTHID_DS4_PLAYERS 4u
int ps5_bthid_ds4_rumble(ps5_u32 player, ps5_u64 addr, ps5_u8 strong, ps5_u8 weak);
/* Boot / halt: the poller thread.  Start is a no-op without an environment.  Stop returns only after the thread can no longer call Sony
 * or the raw HID device, and stops a DualShock 4 it left running; transfers still queued at Sony stay valid (their memory is never
 * freed).  After it ps5_bthid_ds4_rumble refuses. */
void ps5_bthid_start(void);
int ps5_bthid_stop(void);

#endif
