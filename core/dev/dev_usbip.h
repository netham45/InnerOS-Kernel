/*
 * dev_usbip.h - the core's side of the host's USB devices (USB/IP): the lkl-usb thread finds usbipd on the host's 127.0.0.1:3240, imports the devices
 * it exports and hands each connected socket to the guest (arch/lkl/kernel/usbip_host.c) through the host_usb host op.  Built with LKL_TARGET_USBIP.
 */
#ifndef LKL_DEV_USBIP_H
#define LKL_DEV_USBIP_H

#include "lkl_core_abi.h"
#include "uapi/asm/host_ops.h"

/* BOOT, after lkl_net_init() (the imported sockets live in its table): install host_usb and start the thread.  0 or a FreeBSD errno. */
int lkl_usbip_init(void);

/* HALT, before the net layer goes down: stop and join the thread.  Sockets the guest never received are closed here; the ones it holds belong to the
 * net layer (guest close, or its own teardown).  0, or LKL_EBUSY: call again. */
int lkl_usbip_fini(void);

/* lkl_host_operations.host_usb: any guest thread, never sleeps. */
int lkl_usbip_host_op(void *opaque, int operation, struct lkl_host_usb_request *request);

/* LKL_SNAP_USBIP: counters, readable in any state. */
void lkl_usbip_snapshot(struct lkl_snap_usbip *out);

#endif
