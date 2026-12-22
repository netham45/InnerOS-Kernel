/*
 * lkl_rawhid.h - raw HID devices of the guest: a controller the host can reach only at report level (a pad paired to the PS5 that
 * Sony's kernel has no driver for).  The guest gets an ordinary HID device with the real bus, ids, name and report descriptor, so the
 * stock drivers (hid-nintendo, hid-playstation, hid-generic) and hidraw do the protocol.
 *
 * core/dev/dev_rawhid.c is the virtio device; kernel/drivers/virtio/virtio_rawhid.c is the guest's HID transport.
 * Every function may be called from any thread that does NOT hold the LKL CPU lease and never sleeps for long.  Returns 0 or a
 * FreeBSD errno.
 */
#ifndef LKL_RAWHID_H
#define LKL_RAWHID_H

#include "lkl_core_abi.h"

#define LKL_RAWHID_SLOTS       4u       /* devices at once */
#define LKL_RAWHID_RDESC_MAX   1024u
#define LKL_RAWHID_REPORT_MAX  640u     /* including the report id byte */
#define LKL_RAWHID_NAME_MAX    128u     /* including the NUL */

struct lkl_rawhid_info {
    lkl_u16 bus, vendor, product, version;  /* Linux BUS_* (BUS_BLUETOOTH = 5) */
    char name[LKL_RAWHID_NAME_MAX];
    lkl_u32 rdesc_len;                      /* 1 .. LKL_RAWHID_RDESC_MAX */
    lkl_u8 rdesc[LKL_RAWHID_RDESC_MAX];
};

/* HID report types of an output request (the Linux HID_*_REPORT values). */
#define LKL_RAWHID_OUTPUT  1u
#define LKL_RAWHID_FEATURE 2u

int lkl_dev_rawhid_add(void);                                                   /* BOOT only; EBUSY if it exists */
int lkl_dev_rawhid_plug(lkl_u32 slot, const struct lkl_rawhid_info *info);      /* EINVAL bad slot / info, EBUSY plugged, ENXIO no device */
int lkl_dev_rawhid_unplug(lkl_u32 slot);                                        /* drops everything queued for the slot */
int lkl_dev_rawhid_input(lkl_u32 slot, const lkl_u8 *report, lkl_u32 len);      /* one input report; a full queue drops it (returns ENOSPC) */
/* The guest's next report for a device (oldest first over all slots): 0 and the outputs filled, or EAGAIN when none waits.
 * `data` has room for LKL_RAWHID_REPORT_MAX bytes and starts with the report id. */
int lkl_dev_rawhid_next_output(lkl_u32 *slot, lkl_u8 *rtype, lkl_u8 *data, lkl_u32 *len);

#endif
