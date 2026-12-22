// SPDX-License-Identifier: GPL-2.0
/*
 * The host's USB devices in the guest, attached to vhci_hcd.  The core finds usbipd, imports what it exports and hands each connected socket here
 * through lkl_ops->host_usb (core/dev/dev_usbip.c); this thread adopts the socket, attaches it to a free root-hub port, and detaches it when the core
 * says the device is gone.  A port vhci takes down itself (the connection ended, or a sysfs detach) is reported back as closed.
 */
#include <linux/err.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/net.h>
#include <linux/sched.h>
#include <linux/usb/lkl_vhci.h>
#include <linux/wait.h>

#include <asm/host_ops.h>
#include <asm/irq.h>

#include "host_socket.h"

#define ATTACH_MAX		16		/* the root-hub ports of one vhci controller */
#define WATCH_MS		500		/* how often a held port is checked */
#define RELEASE_MS		20		/* ... while one we detached is still going down */

static struct usbip_attachment {
	unsigned long handle;
	struct socket *sock;		/* NULL: free.  Holds a file reference of its own until vhci has let the port go */
	u32 port;
	bool detaching;
} attachments[ATTACH_MAX];

static DECLARE_WAIT_QUEUE_HEAD(events);
static atomic_t pending = ATOMIC_INIT(0);

static irqreturn_t usbip_irq(int irq, void *data)
{
	atomic_set(&pending, 1);
	wake_up(&events);
	return IRQ_HANDLED;
}

static int usbip_call(int operation, struct lkl_host_usb_request *request)
{
	return lkl_ops->host_usb(NULL, operation, request);
}

static void usbip_closed(unsigned long handle)
{
	struct lkl_host_usb_request request = { .handle = handle };

	usbip_call(LKL_HOST_USB_CLOSED, &request);
}

static void usbip_attach(const struct lkl_host_usb_request *event)
{
	struct usbip_attachment *slot = NULL;
	struct socket *sock;
	int i, port, err;

	for (i = 0; i < ATTACH_MAX && !slot; i++)
		if (!attachments[i].sock)
			slot = &attachments[i];
	sock = lkl_host_socket_adopt(event->handle);	/* closes the handle when it fails */
	if (IS_ERR(sock)) {
		pr_warn("usbip: %.32s: socket not adopted (%ld)\n", event->busid, PTR_ERR(sock));
		goto closed;
	}
	get_file(sock->file);				/* vhci's reference */
	port = slot ? vhci_free_port(event->speed) : -ENOSPC;
	err = port < 0 ? port : vhci_attach_sock(port, sock, event->devid, event->speed);
	if (err) {
		pr_warn("usbip: %.32s: not attached (%d)\n", event->busid, err);
		fput(sock->file);
		fput(sock->file);
		goto closed;
	}
	slot->handle = event->handle;
	slot->sock = sock;
	slot->port = port;
	slot->detaching = false;
	return;
closed:
	usbip_closed(event->handle);
}

static void usbip_poll(void)
{
	struct lkl_host_usb_request event = {};
	int i;

	while (!usbip_call(LKL_HOST_USB_POLL, &event) && event.event != LKL_HOST_USB_EVENT_NONE) {
		if (event.event == LKL_HOST_USB_EVENT_ATTACH) {
			usbip_attach(&event);
			continue;
		}
		for (i = 0; i < ATTACH_MAX; i++) {
			struct usbip_attachment *a = &attachments[i];

			if (a->sock && a->handle == event.handle && !a->detaching)
				a->detaching = !vhci_detach_port(a->port);
		}
	}
}

/* Give up the ports vhci has taken down; the time until the next look. */
static long usbip_reap(void)
{
	long wait = MAX_SCHEDULE_TIMEOUT;
	int i;

	for (i = 0; i < ATTACH_MAX; i++) {
		struct usbip_attachment *a = &attachments[i];

		if (!a->sock)
			continue;
		if (!vhci_port_holds(a->port, a->sock)) {
			fput(a->sock->file);		/* the last reference: the host socket closes */
			a->sock = NULL;
			usbip_closed(a->handle);
			continue;
		}
		wait = min_t(long, wait, msecs_to_jiffies(a->detaching ? RELEASE_MS : WATCH_MS));
	}
	return wait;
}

static int usbip_thread(void *unused)
{
	long wait = MAX_SCHEDULE_TIMEOUT;

	while (!kthread_should_stop()) {
		wait_event_idle_timeout(events, atomic_read(&pending), wait);
		if (atomic_xchg(&pending, 0))
			usbip_poll();
		wait = usbip_reap();
	}
	return 0;
}

static int __init usbip_host_init(void)
{
	struct lkl_host_usb_request request = {};
	struct task_struct *thread;
	int irq, err;

	if (!lkl_ops->host_usb)
		return 0;
	irq = lkl_get_free_irq("usbip");
	if (irq < 0)
		return irq;
	err = request_irq(irq, usbip_irq, 0, "usbip", NULL);
	if (err)
		goto put_irq;
	thread = kthread_run(usbip_thread, NULL, "inneros-usbip");
	if (IS_ERR(thread)) {
		err = PTR_ERR(thread);
		goto free_irq_line;
	}
	request.irq = irq;
	return usbip_call(LKL_HOST_USB_START, &request);	/* reports what was imported before the glue started */

free_irq_line:
	free_irq(irq, NULL);
put_irq:
	lkl_put_irq(irq, "usbip");
	return err;
}
late_initcall(usbip_host_init);
