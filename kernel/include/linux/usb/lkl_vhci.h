/* SPDX-License-Identifier: GPL-2.0 */
/*
 * In-kernel doors into vhci_hcd (drivers/usb/usbip/vhci_sysfs.c, LKL overlay), for the glue that attaches the host's USB/IP devices
 * (arch/lkl/kernel/usbip_host.c).  A port is the number the sysfs interface uses: controller * VHCI_PORTS + hub offset + root-hub port.
 */
#ifndef _LINUX_USB_LKL_VHCI_H
#define _LINUX_USB_LKL_VHCI_H

#include <linux/net.h>
#include <linux/usb/ch9.h>

/*
 * Attach an established USB/IP connection (after the IMPORT exchange) to @port.  vhci_hcd takes over one reference on @socket's file and drops it
 * with sockfd_put() when the port goes down; on error the caller keeps it.  -EBUSY: the port is in use.
 */
int vhci_attach_sock(__u32 port, struct socket *socket, __u32 devid, enum usb_device_speed speed);
/* Ask vhci_hcd to take @port down.  The teardown runs on the usbip event thread: vhci_port_holds() turns false when it is done. */
int vhci_detach_port(__u32 port);
/* A free port on the root hub that serves @speed, or -ENOSPC. */
int vhci_free_port(enum usb_device_speed speed);
/* True while @port still carries @socket. */
bool vhci_port_holds(__u32 port, const struct socket *socket);

#endif
