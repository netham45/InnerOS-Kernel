// SPDX-License-Identifier: GPL-2.0
/*
 * The host's USB devices in the guest: the devices usbipd exports on the host's 127.0.0.1:3240 are imported over USB/IP and attached to vhci_hcd.
 * usbipd may start, stop and restart at any time: every round asks it for its device list, attaches what is new and detaches what is gone; while it does
 * not answer, nothing stays attached.  Which devices it lists is its business (its rules); nothing here filters.
 */
#include <linux/err.h>
#include <linux/file.h>
#include <linux/in.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/net.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/usb/lkl_vhci.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include <asm/host_ops.h>

#define USBIPD_PORT		3240
#define USBIP_VERSION		0x0111
#define OP_REQ_IMPORT		0x8003
#define OP_REP_IMPORT		0x0003
#define OP_REQ_DEVLIST		0x8005
#define OP_REP_DEVLIST		0x0005
#define DEVICES_MAX		32		/* listed devices looked at */
#define ATTACH_MAX		16		/* the root-hub ports of one vhci controller */
#define WAITING_MS		2000
#define CONNECTED_MS		500

struct op_common {
	__be16 version;
	__be16 code;
	__be32 status;
} __packed;

/* The device record of OP_REP_DEVLIST and OP_REP_IMPORT. */
struct op_device {
	char path[256];
	char busid[32];
	__be32 busnum, devnum, speed;
	__be16 vendor, product, bcd;
	u8 class, subclass, protocol, configuration, configurations, interfaces;
} __packed;
static_assert(sizeof(struct op_device) == 312);

struct usbip_listed {
	char busid[32];
};

static struct usbip_attachment {
	char busid[32];
	struct socket *sock;		/* NULL: free.  Holds a file reference of its own until vhci has let the port go */
	u32 port;
	bool detaching;
} attachments[ATTACH_MAX];

static struct usbip_listed listed[DEVICES_MAX];
static struct op_device reply;		/* the thread is the only user */

static int io_all(struct socket *sock, void *data, size_t length, bool send)
{
	struct msghdr msg = { .msg_flags = send ? MSG_NOSIGNAL : MSG_WAITALL };
	struct kvec vec;
	size_t done = 0;

	while (done < length) {
		int got;

		vec.iov_base = data + done;
		vec.iov_len = length - done;
		got = send ? kernel_sendmsg(sock, &msg, &vec, 1, vec.iov_len) :
			     kernel_recvmsg(sock, &msg, &vec, 1, vec.iov_len, msg.msg_flags);
		if (got <= 0)
			return got ? got : -ECONNRESET;
		done += got;
	}
	return 0;
}

/* A connection to usbipd with an operation request sent on it and its reply header read. */
static struct socket *usbipd_request(u16 code, u16 answer, const void *body, size_t length)
{
	struct sockaddr_in address = {
		.sin_family = AF_INET,
		.sin_port = htons(USBIPD_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	struct op_common op = { .version = htons(USBIP_VERSION), .code = htons(code) };
	struct socket *sock;
	int err;

	/* Not a kernel socket: only those are the host's sockets. */
	err = __sock_create(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &sock, 0);
	if (err)
		return ERR_PTR(err);
	sock->sk->sk_rcvtimeo = sock->sk->sk_sndtimeo = HZ;
	err = kernel_connect(sock, (struct sockaddr *)&address, sizeof(address), 0);
	if (!err)
		err = io_all(sock, &op, sizeof(op), true);
	if (!err && length)
		err = io_all(sock, (void *)body, length, true);
	if (!err)
		err = io_all(sock, &op, sizeof(op), false);
	if (!err && (op.code != htons(answer) || op.status))
		err = -EPROTO;
	if (err) {
		sock_release(sock);
		return ERR_PTR(err);
	}
	return sock;
}

/* The exported devices into `listed`; their number, or a negative errno when usbipd does not answer. */
static int usbip_list(void)
{
	struct socket *sock = usbipd_request(OP_REQ_DEVLIST, OP_REP_DEVLIST, NULL, 0);
	__be32 count;
	u32 i;
	int err, n = 0;

	if (IS_ERR(sock))
		return PTR_ERR(sock);
	err = io_all(sock, &count, sizeof(count), false);
	for (i = 0; !err && i < be32_to_cpu(count) && n < DEVICES_MAX; i++) {
		u8 interfaces[4 * 255];

		err = io_all(sock, &reply, sizeof(reply), false);
		if (!err && reply.interfaces)
			err = io_all(sock, interfaces, 4 * reply.interfaces, false);
		if (!err)
			strscpy(listed[n++].busid, reply.busid, sizeof(listed[0].busid));
	}
	sock_release(sock);
	return err ? err : n;
}

static void usbip_import(struct usbip_attachment *slot, const char *busid)
{
	char request[32] = {};
	struct socket *sock;
	enum usb_device_speed speed;
	struct file *file;
	u32 devid;
	int port, err;

	strscpy(request, busid, sizeof(request));
	sock = usbipd_request(OP_REQ_IMPORT, OP_REP_IMPORT, request, sizeof(request));
	if (IS_ERR(sock))
		return;
	if (io_all(sock, &reply, sizeof(reply), false)) {
		sock_release(sock);
		return;
	}
	devid = be32_to_cpu(reply.busnum) << 16 | be32_to_cpu(reply.devnum);
	speed = be32_to_cpu(reply.speed);
	sock->sk->sk_rcvtimeo = sock->sk->sk_sndtimeo = MAX_SCHEDULE_TIMEOUT;
	file = sock_alloc_file(sock, 0, NULL);		/* releases the socket when it fails */
	if (IS_ERR(file))
		return;
	get_file(file);					/* vhci's reference */
	port = vhci_free_port(speed);
	err = port < 0 ? port : vhci_attach_sock(port, sock, devid, speed);
	if (err) {
		pr_warn("usbip: %s: not attached (%d)\n", request, err);
		fput(file);
		fput(file);
		return;
	}
	strscpy(slot->busid, request, sizeof(slot->busid));
	slot->sock = sock;
	slot->port = port;
	slot->detaching = false;
}

static void usbip_round(int count)
{
	int i, j;

	for (i = 0; i < ATTACH_MAX; i++) {
		struct usbip_attachment *a = &attachments[i];

		if (!a->sock)
			continue;
		if (!vhci_port_holds(a->port, a->sock)) {	/* vhci took the port down: a detach, or the connection ended */
			fput(a->sock->file);
			a->sock = NULL;
			continue;
		}
		for (j = 0; j < count && strcmp(listed[j].busid, a->busid); j++)
			;
		if (j >= count && !a->detaching)		/* no longer exported, or no usbipd (count < 0) */
			a->detaching = !vhci_detach_port(a->port);
	}
	for (j = 0; j < count; j++) {
		struct usbip_attachment *slot = NULL;

		for (i = 0; i < ATTACH_MAX; i++) {
			if (attachments[i].sock && !strcmp(attachments[i].busid, listed[j].busid))
				break;
			if (!attachments[i].sock && !slot)
				slot = &attachments[i];
		}
		if (i == ATTACH_MAX && slot)
			usbip_import(slot, listed[j].busid);
	}
}

static int usbip_thread(void *unused)
{
	while (!kthread_should_stop()) {
		int count = usbip_list();

		usbip_round(count);
		schedule_timeout_idle(msecs_to_jiffies(count < 0 ? WAITING_MS : CONNECTED_MS));
	}
	return 0;
}

static int __init usbip_host_init(void)
{
	if (!lkl_ops->host_socket)
		return 0;
	return PTR_ERR_OR_ZERO(kthread_run(usbip_thread, NULL, "lkl_usbip"));
}
late_initcall(usbip_host_init);
