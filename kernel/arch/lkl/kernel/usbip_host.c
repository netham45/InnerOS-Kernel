// SPDX-License-Identifier: GPL-2.0
/*
 * The host's USB devices in the guest, attached to vhci_hcd.  The core finds usbipd, imports what it exports and reports each connection here through
 * lkl_ops->host_usb (core/dev/dev_usbip.c); this thread attaches it to a free root-hub port, and detaches it when the core says the device is gone.  A
 * port vhci takes down itself (the connection ended, or a sysfs detach) is reported back as closed.
 *
 * vhci wants a connected stream socket.  It gets one that belongs to no protocol: sending and receiving are calls to the core, which holds the real
 * socket on the host's loopback.  The host never blocks; whoever has to wait sleeps on the connection's queue until the core's interrupt.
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
#include <linux/uio.h>
#include <linux/wait.h>
#include <net/sock.h>

#include <asm/host_ops.h>
#include <asm/irq.h>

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
static wait_queue_head_t traffic[LKL_HOST_USB_CONNECTIONS];

static int usbip_call(int operation, struct lkl_host_usb_request *request)
{
	return lkl_ops->host_usb(NULL, operation, request);
}

static irqreturn_t usbip_irq(int irq, void *data)
{
	struct lkl_host_usb_request ready = {};
	unsigned long bits;
	int i;

	if (usbip_call(LKL_HOST_USB_READY, &ready))
		return IRQ_HANDLED;
	bits = ready.traffic;
	for_each_set_bit(i, &bits, LKL_HOST_USB_CONNECTIONS)
		wake_up_all(&traffic[i]);
	if (ready.event) {
		atomic_set(&pending, 1);
		wake_up(&events);
	}
	return IRQ_HANDLED;
}

/* ---- a connection as a socket ---- */

struct usbip_sock {
	struct sock sk;
	unsigned long handle;
};

static struct proto usbip_proto = {
	.name = "USBIP-HOST",
	.owner = THIS_MODULE,
	.obj_size = sizeof(struct usbip_sock),
};

static unsigned long usbip_handle(struct socket *sock)
{
	return container_of(sock->sk, struct usbip_sock, sk)->handle;
}

/* All of the message, or until the connection ends. */
static int usbip_transfer(struct socket *sock, int operation, struct msghdr *msg)
{
	unsigned long handle = usbip_handle(sock);
	wait_queue_head_t *queue = &traffic[handle % LKL_HOST_USB_CONNECTIONS];
	size_t done = 0;
	int ret = 0;

	while (msg_data_left(msg)) {
		struct iov_iter *iter = &msg->msg_iter;
		struct lkl_host_iovec iov[16];
		struct lkl_host_usb_request request = { .handle = handle, .iov = iov };
		size_t skip = iter->iov_offset;
		unsigned long i;
		DEFINE_WAIT(wait);

		if (WARN_ON_ONCE(!iov_iter_is_kvec(iter)))
			return -EINVAL;
		for (i = 0; i < iter->nr_segs && request.iovcnt < ARRAY_SIZE(iov); i++, skip = 0) {
			size_t len = min(iter->kvec[i].iov_len - skip, iov_iter_count(iter) - request.length);

			if (!len)
				continue;
			iov[request.iovcnt].base = iter->kvec[i].iov_base + skip;
			iov[request.iovcnt++].len = len;
			request.length += len;
		}
		prepare_to_wait(queue, &wait, TASK_INTERRUPTIBLE);
		ret = usbip_call(operation, &request);
		if (ret == -EAGAIN)
			schedule();
		else if (ret == -ENOBUFS)
			schedule_timeout(1);
		finish_wait(queue, &wait);
		if (ret == -EAGAIN || ret == -ENOBUFS) {
			if (signal_pending(current))
				break;
			continue;
		}
		if (ret <= 0)
			break;
		iov_iter_advance(iter, ret);
		done += ret;
	}
	return done ?: ret;
}

static int usbip_sendmsg(struct socket *sock, struct msghdr *msg, size_t len)
{
	return usbip_transfer(sock, LKL_HOST_USB_SEND, msg);
}

static int usbip_recvmsg(struct socket *sock, struct msghdr *msg, size_t len, int flags)
{
	return usbip_transfer(sock, LKL_HOST_USB_RECV, msg);
}

static int usbip_shutdown(struct socket *sock, int how)
{
	struct lkl_host_usb_request request = { .handle = usbip_handle(sock) };
	int ret = usbip_call(LKL_HOST_USB_SHUTDOWN, &request);

	wake_up_all(&traffic[request.handle % LKL_HOST_USB_CONNECTIONS]);
	return ret;
}

static void usbip_closed(unsigned long handle)
{
	struct lkl_host_usb_request request = { .handle = handle };

	usbip_call(LKL_HOST_USB_CLOSED, &request);
}

static int usbip_release(struct socket *sock)
{
	struct sock *sk = sock->sk;

	usbip_closed(usbip_handle(sock));
	sock_orphan(sk);
	sock->sk = NULL;
	sock_put(sk);
	return 0;
}

static const struct proto_ops usbip_ops = {
	.family = PF_UNSPEC,
	.owner = THIS_MODULE,
	.release = usbip_release,
	.bind = sock_no_bind,
	.connect = sock_no_connect,
	.socketpair = sock_no_socketpair,
	.accept = sock_no_accept,
	.getname = sock_no_getname,
	.ioctl = sock_no_ioctl,
	.listen = sock_no_listen,
	.shutdown = usbip_shutdown,
	.sendmsg = usbip_sendmsg,
	.recvmsg = usbip_recvmsg,
	.mmap = sock_no_mmap,
};

/* The connection's socket, with a file.  It owns the handle; on failure the handle is closed. */
static struct socket *usbip_socket(unsigned long handle)
{
	struct socket *sock = sock_alloc();
	struct file *file;
	struct sock *sk;

	if (!sock)
		goto closed;
	sock->type = SOCK_STREAM;
	sk = sk_alloc(&init_net, PF_UNSPEC, GFP_KERNEL, &usbip_proto, 1);
	if (!sk) {
		sock_release(sock);
		goto closed;
	}
	sock_init_data(sock, sk);
	container_of(sk, struct usbip_sock, sk)->handle = handle;
	sock->ops = &usbip_ops;
	sock->state = SS_CONNECTED;
	file = sock_alloc_file(sock, 0, NULL);		/* releases the socket when it fails */
	return IS_ERR(file) ? ERR_CAST(file) : sock;
closed:
	usbip_closed(handle);
	return ERR_PTR(-ENOMEM);
}

/* ---- the root hub's ports ---- */

static void usbip_attach(const struct lkl_host_usb_request *event)
{
	struct usbip_attachment *slot = NULL;
	struct socket *sock;
	int i, port, err;

	for (i = 0; i < ATTACH_MAX && !slot; i++)
		if (!attachments[i].sock)
			slot = &attachments[i];
	sock = usbip_socket(event->handle);
	if (IS_ERR(sock)) {
		pr_warn("usbip: %.32s: no socket for it (%ld)\n", event->busid, PTR_ERR(sock));
		return;
	}
	get_file(sock->file);				/* vhci's reference */
	port = slot ? vhci_free_port(event->speed) : -ENOSPC;
	err = port < 0 ? port : vhci_attach_sock(port, sock, event->devid, event->speed);
	if (err) {
		pr_warn("usbip: %.32s: not attached (%d)\n", event->busid, err);
		fput(sock->file);
		fput(sock->file);
		return;
	}
	slot->handle = event->handle;
	slot->sock = sock;
	slot->port = port;
	slot->detaching = false;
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
			fput(a->sock->file);		/* the last reference: usbip_release() */
			a->sock = NULL;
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
	int irq, err, i;

	if (!lkl_ops->host_usb)
		return 0;
	for (i = 0; i < LKL_HOST_USB_CONNECTIONS; i++)
		init_waitqueue_head(&traffic[i]);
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
