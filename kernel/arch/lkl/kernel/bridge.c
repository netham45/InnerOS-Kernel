// SPDX-License-Identifier: GPL-2.0
/*
 * Linux half of the socket bridge (see asm/host_bridge.h; the FreeBSD-side half is core/bridge/bridge.c).
 *
 * An endpoint is an AF_UNIX stream listener at a guest path.  For every accepted connection the core opens one native connection to the
 * FreeBSD-side server, and two kernel threads relay between the sockets: c2s (guest -> server) blocks in the guest socket and pushes
 * bytes through nonblocking host calls, s2c (server -> guest) retries a nonblocking host receive whenever the data irq announces readiness.
 * Nothing here parses the bytes.  The listener belongs to Linux: the core only ever sees conn handles.
 * An anonymous pipe end that rides in an SCM_RIGHTS message (the clipboard between a nested compositor and the outer one: wl_data_offer.receive, wl_data_source.send) becomes a byte
 * relay with one "lkl-relay" thread per pipe end (see the relay section); a regular file (stock Wine's wl_shm pools: an unlinked file the client mmaps and keeps writing) becomes a
 * pool: a shadow hostshm memfd the server gets instead, refreshed before every later message (see the pool section); sockets, FIFOs by name and everything else still reset the connection.
 *
 * Failure rules (the clients may die, the kernel must not): a FreeBSD-side server that is absent, closes or errors resets the Linux peer
 * with ECONNRESET after the bytes already queued have been read (never a plain EOF, which stock Mesa's vtest reader spins on); the
 * listener survives the server, and is recreated when its path disappears (a tmpfs mounted over /run hides it).
 */
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/errno.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/bitmap.h>
#include <linux/jiffies.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/magic.h>
#include <linux/mnt_idmapping.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/net.h>
#include <linux/path.h>
#include <linux/pid.h>
#include <linux/pipe_fs_i.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/un.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <net/af_unix.h>
#include <net/sock.h>
#include <asm/host_bridge.h>
#include <asm/hostshm.h>
#include <asm/virtgpu_export.h>
#include <asm/irq.h>

#define BR_BUF		(32U * 1024U)
#define BR_WAIT		(10 * HZ)	/* safety net only: readiness is event driven */
#define BR_RELAY_BUF	(16U * 1024U)	/* bytes per RELAY_READ / RELAY_WRITE: the core's chunk */
#define BR_RELAY_RETRY	msecs_to_jiffies(5)	/* a full server pipe announces no room: retry after this */

enum { BR_DYING, BR_GUEST_EOF };

struct br_endpoint {
	struct list_head link;
	struct kref ref;
	unsigned long id;
	char path[LKL_BRIDGE_PATH_MAX];
	unsigned int mode, gid, uid, max_conn, flags;
	atomic_t stop;
	struct socket *lsock;
	spinlock_t lock;			/* conns */
	struct list_head conns;
	atomic_t nconns;
};

struct br_conn {
	struct list_head link;
	struct br_endpoint *ep;
	struct socket *sock;
	unsigned long handle;
	unsigned long flags;
	atomic_t refs;				/* c2s, s2c and the relay threads */
};

static const struct lkl_bridge_ops *bops;
static int data_irq, cfg_irq, call_irq;
static atomic_t wake_seq = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(bridge_wq);
static LIST_HEAD(endpoints);
static DEFINE_MUTEX(endpoints_lock);

int lkl_bridge_register_ops(const struct lkl_bridge_ops *ops)
{
	WRITE_ONCE(bops, ops);
	return 0;
}

/*
 * A call the core runs on its bridge thread may take long (that thread can sleep for host memory).  This thread holds a CPU: the core answers
 * LKL_BRIDGE_PENDING instead of keeping it asleep in the host, and it waits here for the data irq.
 */
static int br_call(int op, struct lkl_bridge_request *r)
{
	const struct lkl_bridge_ops *o = READ_ONCE(bops);
	int ret;

	if (!o)
		return -ENODEV;
	r->async = 1;
	ret = o->call(op, r);
	if (ret != LKL_BRIDGE_PENDING)
		return ret;
	while (!wait_event_timeout(bridge_wq, (ret = o->call(LKL_BRIDGE_OP_CALL_POLL, r)) != LKL_BRIDGE_PENDING, HZ / 10))
		;
	return ret;
}

/* The hostshm files release/revoke their window slots through the same op table. */
int lkl_bridge_window_call(int op, struct lkl_bridge_request *r)
{
	return br_call(op, r);
}

/* ---- the guest's view of the file system -------------------------------------------------------------------------------------------------------------------- */

/* BOOT switched the root for PID 1 and the launcher (copy_fs_struct); kernel threads keep the boot ramfs.  Adopt PID 1's root. */
static int br_adopt_root(void)
{
	struct task_struct *init = find_get_task_by_vpid(1);
	struct path root;
	int err;

	if (!init)
		return -ESRCH;
	task_lock(init);
	if (init->fs) {
		get_fs_root(init->fs, &root);
		err = 0;
	} else {
		err = -ESRCH;
	}
	task_unlock(init);
	put_task_struct(init);
	if (err)
		return err;
	err = unshare_fs_struct();
	if (!err) {
		set_fs_root(current->fs, &root);
		set_fs_pwd(current->fs, &root);
	}
	path_put(&root);
	return err;
}

static int br_mkdir(const char *dir)
{
	struct path path;
	struct dentry *dentry = kern_path_create(AT_FDCWD, dir, &path, LOOKUP_DIRECTORY);
	int err;

	if (IS_ERR(dentry))
		return PTR_ERR(dentry) == -EEXIST ? 0 : PTR_ERR(dentry);
	err = vfs_mkdir(mnt_idmap(path.mnt), d_inode(path.dentry), dentry, 0755);
	done_path_create(&path, dentry);
	return err == -EEXIST ? 0 : err;
}

static int br_mkdir_parents(const char *file)
{
	char *copy = kstrdup(file, GFP_KERNEL);
	char *p;
	int err = 0;

	if (!copy)
		return -ENOMEM;
	for (p = copy + 1; *p && !err; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		err = br_mkdir(copy);
		*p = '/';
	}
	kfree(copy);
	return err;
}

/* A leftover socket file (unclean halt, an earlier listener) would fail bind with EADDRINUSE. */
static void br_unlink_stale(const char *file)
{
	struct path parent;
	struct dentry *dentry = kern_path_locked(file, &parent);

	if (IS_ERR(dentry))
		return;
	if (d_inode(dentry) && S_ISSOCK(d_inode(dentry)->i_mode) && !mnt_want_write(parent.mnt)) {
		(void)vfs_unlink(mnt_idmap(parent.mnt), d_inode(parent.dentry), dentry, NULL);
		mnt_drop_write(parent.mnt);
	}
	dput(dentry);
	inode_unlock(d_inode(parent.dentry));
	path_put(&parent);
}

static int br_listen(struct br_endpoint *ep)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct socket *sock;
	struct dentry *dentry;
	struct iattr attr = { .ia_valid = ATTR_MODE | ATTR_GID | ATTR_UID };
	int err, len;

	err = br_adopt_root();
	if (err)
		return err;
	err = br_mkdir_parents(ep->path);
	if (err)
		return err;
	br_unlink_stale(ep->path);
	err = sock_create_kern(&init_net, AF_UNIX, SOCK_STREAM, 0, &sock);
	if (err)
		return err;
	strscpy(addr.sun_path, ep->path, sizeof(addr.sun_path));
	len = offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1;
	err = kernel_bind(sock, (struct sockaddr *)&addr, len);
	if (err)
		goto release;
	dentry = unix_sk(sock->sk)->path.dentry;
	attr.ia_mode = S_IFSOCK | (ep->mode & 07777);
	attr.ia_gid = make_kgid(&init_user_ns, ep->gid);
	attr.ia_uid = make_kuid(&init_user_ns, ep->uid);
	inode_lock(d_inode(dentry));
	err = notify_change(&nop_mnt_idmap, dentry, &attr, NULL);
	inode_unlock(d_inode(dentry));
	if (err)
		goto release;
	err = kernel_listen(sock, max(ep->max_conn, 8U));
	if (err)
		goto release;
	WRITE_ONCE(sock->sk->sk_rcvtimeo, HZ);	/* accept() wakes every second: the path watchdog and the stop flag */
	ep->lsock = sock;
	return 0;
release:
	sock_release(sock);
	return err;
}

/* The listener must be what the path names: a tmpfs mounted over its directory, or someone deleting the file, orphans it. */
static bool br_path_ok(struct br_endpoint *ep)
{
	struct path path;
	bool ok;

	if (kern_path(ep->path, 0, &path))
		return false;
	ok = path.dentry == unix_sk(ep->lsock->sk)->path.dentry;
	path_put(&path);
	return ok;
}

/* ---- connections ----------------------------------------------------------------------------------------------------------------------------------------------- */

static void br_ep_release(struct kref *ref)
{
	kfree(container_of(ref, struct br_endpoint, ref));
}

static void br_wake(void)
{
	atomic_inc(&wake_seq);
	wake_up_all(&bridge_wq);
}

/* Tear a connection down.  reset: the FreeBSD-side server went away (or the bridge failed), so the Linux peer must see ECONNRESET, not EOF. */
static void br_conn_abort(struct br_conn *c, bool reset)
{
	if (test_and_set_bit(BR_DYING, &c->flags))
		return;
	if (reset) {
		struct sock *peer = unix_peer_get(c->sock->sk);

		if (peer) {
			WRITE_ONCE(peer->sk_err, ECONNRESET);
			sk_error_report(peer);
			sock_put(peer);
		}
	}
	kernel_sock_shutdown(c->sock, SHUT_RDWR);	/* wakes c2s blocked in recvmsg and s2c blocked in sendmsg */
	br_wake();
}

static void br_conn_put(struct br_conn *c)
{
	struct br_endpoint *ep = c->ep;
	struct lkl_bridge_request req = { .handle = c->handle };
	unsigned long flags;

	if (!atomic_dec_and_test(&c->refs))
		return;
	lkl_hostshm_revoke_owner((unsigned long)c);	/* the connection is over: shared memory it delivered stops being valid (SIGBUS), the files live on */
	(void)br_call(LKL_BRIDGE_OP_CLOSE, &req);
	sock_release(c->sock);
	spin_lock_irqsave(&ep->lock, flags);
	list_del(&c->link);
	spin_unlock_irqrestore(&ep->lock, flags);
	atomic_dec(&ep->nconns);
	kfree(c);
	kref_put(&ep->ref, br_ep_release);
}

static void br_wait(int seq, struct br_conn *c)
{
	wait_event_timeout(bridge_wq, atomic_read(&wake_seq) != seq || test_bit(BR_DYING, &c->flags), BR_WAIT);
}

/* ---- pipe relays ---------------------------------------------------------------------------------------------------------------------------------------------------------------
 *
 * A Linux pipe end that crosses the bridge is relayed as bytes by one kernel thread; the core owns the FreeBSD end (a socketpair end, or the pipe end the server sent).  TO_SERVER:
 * the thread reads the Linux pipe and RELAY_WRITEs.  TO_GUEST: it RELAY_READs and writes the Linux pipe.  Every wait is bounded by BR_DYING of the parent connection: pipe I/O never
 * blocks (RWF_NOWAIT; anonymous pipes honour it), activity on the pipe bumps wake_seq through a wake function on its wait queue (the core's data irq does the same for the FreeBSD
 * side), and the one thing nothing announces, room in a full server pipe, is retried every few milliseconds.  A relay thread holds a connection reference, so the connection and its
 * core handle outlive it.  It never aborts the connection: an error or EOF ends the relay (the core closes its end, our file is released, the other side sees EOF or EPIPE).
 */
struct br_relay {
	struct br_conn *c;		/* holds one reference */
	struct file *file;		/* the Linux pipe end this relay reads (TO_SERVER) or writes (TO_GUEST); the reference is ours */
	unsigned long handle;		/* the core's relay handle */
	unsigned int dir;		/* LKL_BRIDGE_RELAY_DIR_* */
	struct poll_table_struct pt;
	wait_queue_entry_t wqe;		/* on the pipe's wait queue: pipe activity bumps wake_seq */
	wait_queue_head_t *whead;
};

static int br_pipe_wake(struct wait_queue_entry *wqe, unsigned int mode, int sync, void *key)
{
	br_wake();
	return 0;
}

static void br_pipe_qproc(struct file *file, wait_queue_head_t *head, struct poll_table_struct *pt)
{
	struct br_relay *rl = container_of(pt, struct br_relay, pt);

	if (rl->whead)
		return;
	rl->whead = head;
	init_waitqueue_func_entry(&rl->wqe, br_pipe_wake);
	add_wait_queue(head, &rl->wqe);
}

/* A bounded nap where no event announces progress (a full server pipe). */
static void br_nap(struct br_conn *c)
{
	wait_event_timeout(bridge_wq, test_bit(BR_DYING, &c->flags), BR_RELAY_RETRY);
}

/* Write all of buf into the Linux pipe: 0, -EPIPE (every reader is gone), -ECONNRESET (the connection died), or another errno. */
static int br_relay_pipe_write(struct br_relay *rl, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		struct kvec iov = { .iov_base = (void *)(buf + off), .iov_len = len - off };
		struct iov_iter iter;
		int seq = atomic_read(&wake_seq);
		ssize_t n;

		if (test_bit(BR_DYING, &rl->c->flags))
			return -ECONNRESET;
		iov_iter_kvec(&iter, ITER_SOURCE, &iov, 1, len - off);
		n = vfs_iter_write(rl->file, &iter, NULL, RWF_NOWAIT);
		if (n > 0)
			off += n;
		else if (n == -EAGAIN)
			br_wait(seq, rl->c);		/* the pipe is full: its reader's progress wakes us */
		else
			return n ? n : -EIO;
	}
	return 0;
}

static void br_relay_to_guest(struct br_relay *rl, char *buf)
{
	struct br_conn *c = rl->c;

	while (!test_bit(BR_DYING, &c->flags)) {
		struct lkl_bridge_request req = { .handle = rl->handle, .buffer = buf, .length = BR_RELAY_BUF };
		int seq = atomic_read(&wake_seq), r;

		if (vfs_poll(rl->file, NULL) & EPOLLERR)
			break;			/* every reader of the pipe is gone: stop, the server's writer then sees EPIPE */
		r = br_call(LKL_BRIDGE_OP_RELAY_READ, &req);
		if (r == -EAGAIN)
			br_wait(seq, c);
		else if (r <= 0 || br_relay_pipe_write(rl, buf, r))
			break;			/* EOF (the server closed its end), an error, a dead connection or a reader that went away */
	}
}

static void br_relay_to_server(struct br_relay *rl, char *buf)
{
	struct br_conn *c = rl->c;

	while (!test_bit(BR_DYING, &c->flags)) {
		struct kvec iov = { .iov_base = buf, .iov_len = BR_RELAY_BUF };
		struct iov_iter iter;
		int seq = atomic_read(&wake_seq);
		size_t off = 0;
		ssize_t n;

		iov_iter_kvec(&iter, ITER_DEST, &iov, 1, BR_RELAY_BUF);
		n = vfs_iter_read(rl->file, &iter, NULL, RWF_NOWAIT);
		if (n == -EAGAIN) {
			br_wait(seq, c);	/* nothing in the pipe yet: a write or the last writer closing wakes us */
			continue;
		}
		if (n <= 0)
			return;			/* EOF: every writer closed */
		while (off < (size_t)n) {
			struct lkl_bridge_request req = { .handle = rl->handle, .buffer = buf + off, .length = n - off };
			int r = br_call(LKL_BRIDGE_OP_RELAY_WRITE, &req);

			if (r > 0)
				off += r;
			else if (r == -EAGAIN)
				br_nap(c);	/* the server's pipe is full; nothing announces room */
			else
				return;		/* EPIPE: its reader is gone (never retried); a dead connection or relay */
			if (test_bit(BR_DYING, &c->flags))
				return;
		}
	}
}

static int br_relay_thread(void *data)
{
	struct br_relay *rl = data;
	struct lkl_bridge_request req = { .handle = rl->handle };
	char *buf = kmalloc(BR_RELAY_BUF, GFP_KERNEL);

	init_poll_funcptr(&rl->pt, br_pipe_qproc);
	if (buf) {
		(void)vfs_poll(rl->file, &rl->pt);	/* puts rl->wqe on the pipe's wait queue */
		if (rl->dir == LKL_BRIDGE_RELAY_DIR_TO_GUEST)
			br_relay_to_guest(rl, buf);
		else
			br_relay_to_server(rl, buf);
	}
	(void)br_call(LKL_BRIDGE_OP_RELAY_CLOSE, &req);	/* the core closes its end (the server's peer sees EOF); nothing left when the connection took it */
	kfree(buf);
	if (rl->whead)
		remove_wait_queue(rl->whead, &rl->wqe);	/* before the file: the pipe goes with its last reference */
	fput(rl->file);
	br_conn_put(rl->c);
	kfree(rl);
	return 0;
}

/* Hand a pipe end and its core relay to a new thread, once the message that carries the other end is out.  Takes over `file` and the core's relay in every case. */
static void br_relay_start(struct br_conn *c, struct file *file, unsigned long handle, unsigned int dir)
{
	struct lkl_bridge_request req = { .handle = handle };
	struct br_relay *rl = kzalloc(sizeof(*rl), GFP_KERNEL);
	struct task_struct *t;

	if (rl) {
		rl->c = c;
		rl->file = file;
		rl->handle = handle;
		rl->dir = dir;
		atomic_inc(&c->refs);		/* the caller holds its own */
		t = kthread_run(br_relay_thread, rl, "inneros-relay");
		if (!IS_ERR(t))
			return;
		br_conn_put(c);
		kfree(rl);
	}
	(void)br_call(LKL_BRIDGE_OP_RELAY_CLOSE, &req);
	fput(file);
}

/* A Linux pipe the server's pipe write end stands for: the write end is the file the client receives, the read end goes to *rdp for the relay thread. */
static struct file *br_relay_pipe(struct file **rdp)
{
	struct file *pf[2];
	int err = create_pipe_files(pf, 0);

	if (err)
		return ERR_PTR(err);
	pf[0]->f_mode |= FMODE_NOWAIT;		/* what do_pipe2 does: the pipe honours IOCB_NOWAIT */
	pf[1]->f_mode |= FMODE_NOWAIT;
	*rdp = pf[0];
	return pf[1];
}

/* An anonymous pipe (not a FIFO by name, not a watch queue): its inode lives on pipefs. */
static bool br_file_is_pipe(struct file *f)
{
	return get_pipe_info(f, true) && file_inode(f)->i_sb->s_magic == PIPEFS_MAGIC;
}

/* The core relay for a pipe end the guest sends: write end -> TO_GUEST (the server writes, we feed the pipe), read end -> TO_SERVER.  A file with both modes is no pipe end. */
static int br_relay_open_right(struct br_conn *c, struct file *f, struct lkl_bridge_right *rt)
{
	struct lkl_bridge_request req = { .handle = c->handle };
	fmode_t mode = f->f_mode & (FMODE_READ | FMODE_WRITE);
	int err;

	if (mode == FMODE_WRITE)
		req.flags = LKL_BRIDGE_RELAY_DIR_TO_GUEST;
	else if (mode == FMODE_READ)
		req.flags = LKL_BRIDGE_RELAY_DIR_TO_SERVER;
	else
		return -EPERM;
	err = br_call(LKL_BRIDGE_OP_RELAY_OPEN, &req);
	if (err)
		return err;
	rt->kind = LKL_BRIDGE_RIGHT_RELAY;
	rt->flags = req.flags;
	rt->handle = req.result_handle;
	rt->address = 0;
	rt->length = 0;
	return 0;
}

/* ---- regular-file pools ---------------------------------------------------------------------------------------------------------------------------------------------
 *
 * A regular file in an SCM_RIGHTS message (stock Wine's wayland driver: wl_shm.create_pool over wineserver's unlinked tmpmap file, which the client mmaps MAP_SHARED and keeps writing
 * into) cannot be given to the FreeBSD server as it is: the server cannot see Linux page-cache pages.  The server gets a SHADOW instead: a hostshm memfd (a FreeBSD shared-memory object),
 * filled by reading the source through the guest page cache (kernel_read, so mmap writes are visible, the source is only ever read) and refreshed before EVERY later message of the
 * connection (the client writes pixels, then sends wl_surface.commit: the refresh is ordered before that message).  Everything here runs in the c2s thread, so there is no locking.
 *
 *  - One pool per struct file and connection (the same file sent again reuses it).  Limits: BR_POOL_MAX pools, BR_POOL_SIZE_MAX per file, BR_POOL_TOTAL_MAX per connection; a refusal
 *    resets the connection like every unbridgeable descriptor.  Only regular files on real file systems, opened for reading.  A Linux memfd (shmem: what Wine's wl_shm pools are made of
 *    when memfd_create is called with MFD_EXEC, or while memfd sharing is off) is a regular file like any other: its pool is a NON-executable shadow, the guest's own memfd stays
 *    exec-capable inside the guest.  hugetlbfs files (MFD_HUGETLB) are refused.
 *  - Refresh: on a file system that stamps stores through a shared mapping, skipped when no writable shared mapping exists now or existed at the last refresh (i_mmap_writable) and
 *    size, mtime and ctime are unchanged (a write(2) changes mtime; the stamp is "racy" when taken within the timestamp granularity of the change, and then never trusted, like git's
 *    index).  Shmem (tmpfs, memfds) does not stamp mmap stores: such a pool is never skipped.  Otherwise the whole file is read and only the 4 KiB pages that
 *    differ from the shadow are written.  A bitmap remembers which shadow pages were ever written: the others are zero without looking (a sparse source costs no shadow memory, and an
 *    all-zero source page is not written), so only pages with content are read back for the comparison.  The size is read at every refresh, so ftruncate growth (wl_shm_pool.resize)
 *    follows.  The shadow only grows: a shrunk source keeps the shadow's size and old tail (nothing is zeroed); a file that outgrows a cap stops being refreshed.  Known hole: a writable
 *    mapping made, written through and unmapped entirely between two refreshes, on a file system that stamps neither (not shmem), with the file still open, is not noticed.
 *  - A pool ends when our reference is the file's last (the client closed every descriptor and mapping; one last refresh runs first, because the server may still read what was written
 *    before the close), or with the connection.  The server keeps its own reference to the FreeBSD object, so it outlives the pool.
 *  - Counters go to the core in batches (LKL_BRIDGE_OP_POOL_STAT): opened, released and refused at once, the rest every BR_POOL_FLUSH events, at a release and at the end.
 */
#define BR_POOL_MAX		32
#define BR_POOL_SIZE_MAX	(256ULL << 20)
#define BR_POOL_TOTAL_MAX	(512ULL << 20)
#define BR_POOL_CHUNK		(64U * 1024U)	/* bounce buffer for the source; one more page next to it holds a page of the shadow */
#define BR_POOL_NZ_BITS		(BR_POOL_SIZE_MAX >> PAGE_SHIFT)
#define BR_POOL_FLUSH		64

struct br_pool {
	struct list_head link;
	struct file *src;		/* the guest's file; our reference is the one the descriptor handed over */
	struct file *shadow;		/* the hostshm memfd the server gets */
	loff_t synced;			/* the shadow's size: the most the source has been (never shrinks) */
	loff_t size_stamp;		/* the source's size, mtime and ctime when the last refresh began */
	struct timespec64 mtime, ctime;
	bool wmapped;			/* a writable shared mapping existed when the last refresh began */
	bool racy;			/* the stamps were taken within the timestamp granularity of the change: not to be trusted */
	bool capped;			/* outgrew a cap: no longer refreshed */
	bool fresh;			/* made by the message being collected: its refresh is the one that just ran */
	unsigned long *nz;		/* one bit per page of the source: the shadow page may hold nonzero bytes (never cleared) */
};

struct br_pools {
	struct list_head list;
	unsigned int n;
	u64 total;			/* sum of the shadows' sizes */
	char *buf;			/* BR_POOL_CHUNK + PAGE_SIZE, allocated with the first pool */
	u64 opened, released, refused, bytes, syncs, skipped;	/* not yet sent to the core */
	unsigned int pending;		/* refreshes (copied or skipped) since the last flush */
};

static void br_pools_init(struct br_pools *ps)
{
	memset(ps, 0, sizeof(*ps));
	INIT_LIST_HEAD(&ps->list);
}

static void br_pool_stat(unsigned int kind, u64 *v)
{
	struct lkl_bridge_request req = { .flags = kind, .length = *v };

	if (!*v)
		return;
	(void)br_call(LKL_BRIDGE_OP_POOL_STAT, &req);
	*v = 0;
}

static void br_pools_flush(struct br_pools *ps)
{
	br_pool_stat(LKL_BRIDGE_POOL_STAT_OPENED, &ps->opened);
	br_pool_stat(LKL_BRIDGE_POOL_STAT_RELEASED, &ps->released);
	br_pool_stat(LKL_BRIDGE_POOL_STAT_REFUSED, &ps->refused);
	br_pool_stat(LKL_BRIDGE_POOL_STAT_BYTES, &ps->bytes);
	br_pool_stat(LKL_BRIDGE_POOL_STAT_SYNCS, &ps->syncs);
	br_pool_stat(LKL_BRIDGE_POOL_STAT_SKIPPED, &ps->skipped);
	ps->pending = 0;
}

/* File systems whose "regular" files are views of kernel state, not data: their content moves without a stamp and their size lies. */
static bool br_fs_pseudo(const struct super_block *sb)
{
	switch (sb->s_magic) {
	case PROC_SUPER_MAGIC: case SYSFS_MAGIC: case DEVPTS_SUPER_MAGIC: case DEBUGFS_MAGIC: case TRACEFS_MAGIC:
	case SECURITYFS_MAGIC: case SELINUX_MAGIC: case CGROUP_SUPER_MAGIC: case CGROUP2_SUPER_MAGIC: case BPF_FS_MAGIC:
	case NSFS_MAGIC: case PIPEFS_MAGIC: case SOCKFS_MAGIC: case ANON_INODE_FS_MAGIC: case DMA_BUF_MAGIC: case EFIVARFS_MAGIC: case HUGETLBFS_MAGIC:
		return true;
	}
	return false;
}

/* Were the stamps taken so close to the change that a second change would not show in them? */
static bool br_stamp_racy(const struct super_block *sb, const struct timespec64 *now, const struct timespec64 *mtime, const struct timespec64 *ctime)
{
	s64 gran = max_t(s64, 2 * (s64)(NSEC_PER_SEC / HZ), 2 * (s64)sb->s_time_gran);

	return timespec64_to_ns(now) - max(timespec64_to_ns(mtime), timespec64_to_ns(ctime)) < gran;	/* a clock that went backwards is racy too */
}

static int br_pool_write(struct br_pool *p, const char *buf, size_t len, loff_t pos)
{
	while (len) {
		ssize_t n = kernel_write(p->shadow, buf, len, &pos);

		if (n <= 0)
			return n ? n : -EIO;
		buf += n;
		len -= n;
	}
	return 0;
}

/* Bring the shadow up to the source: -EFBIG when the source is over a cap (nothing was changed), another errno when the copy failed half way. */
static int br_pool_copy(struct br_pools *ps, struct br_pool *p)
{
	struct inode *inode = file_inode(p->src);
	char *sbuf = ps->buf, *hbuf = ps->buf + BR_POOL_CHUNK;
	struct timespec64 now;
	loff_t size = i_size_read(inode), old = p->synced, pos = 0;
	u64 copied = 0;
	int err;

	if ((u64)size > BR_POOL_SIZE_MAX || (size > old && ps->total + (u64)(size - old) > BR_POOL_TOTAL_MAX))
		return -EFBIG;
	ktime_get_coarse_real_ts64(&now);
	p->wmapped = mapping_writably_mapped(p->src->f_mapping);	/* the stamps come first: a change during the copy shows at the next refresh */
	p->mtime = inode_get_mtime(inode);
	p->ctime = inode_get_ctime(inode);
	p->size_stamp = size;
	p->racy = br_stamp_racy(inode->i_sb, &now, &p->mtime, &p->ctime);
	if (size > old) {
		err = do_truncate(&nop_mnt_idmap, p->shadow->f_path.dentry, size, 0, p->shadow);	/* grows the object; the new part reads as zeros */
		if (err)
			return err;
		ps->total += size - old;
		p->synced = size;
	}
	while (pos < size) {
		size_t want = min_t(loff_t, size - pos, BR_POOL_CHUNK), off = 0, run = 0, run_off = 0;
		loff_t rpos = pos;
		ssize_t n = kernel_read(p->src, sbuf, want, &rpos);

		if (n < 0)
			return n;
		if (!n)
			break;			/* the source shrank under us: the rest of the shadow keeps its old content */
		for (;;) {			/* segments end at page boundaries; a last pass with seg == 0 writes the final run */
			loff_t at = pos + off;
			size_t seg = off < (size_t)n ? min_t(size_t, PAGE_SIZE - (at & (PAGE_SIZE - 1)), n - off) : 0;
			bool diff = false;

			if (seg) {
				unsigned long pg = at >> PAGE_SHIFT;

				if (!test_bit(pg, p->nz)) {
					diff = memchr_inv(sbuf + off, 0, seg) != NULL;		/* the shadow page was never written: zeros */
				} else {
					loff_t hpos = at;
					ssize_t h = kernel_read(p->shadow, hbuf, seg, &hpos);

					diff = h != (ssize_t)seg || memcmp(sbuf + off, hbuf, seg);
				}
				if (diff)
					set_bit(pg, p->nz);
			}
			if (diff) {
				if (!run)
					run_off = off;
				run += seg;
			} else if (run) {
				err = br_pool_write(p, sbuf + run_off, run, pos + run_off);
				if (err)
					return err;
				copied += run;
				run = 0;
			}
			if (!seg)
				break;
			off += seg;
		}
		pos += n;
	}
	ps->bytes += copied;
	ps->syncs++;
	ps->pending++;
	return 0;
}

/* File systems that do not stamp stores through a shared mapping (shmem: tmpfs, memfds; ramfs): the stamps say nothing, so such a pool is compared before every message. */
static bool br_fs_unstamped(const struct super_block *sb)
{
	return sb->s_magic == TMPFS_MAGIC || sb->s_magic == RAMFS_MAGIC;
}

/* The refresh before a message: copy when the source may have changed, else count the skip.  Errors: the shadow is stale, the caller resets the connection. */
static int br_pool_sync(struct br_pools *ps, struct br_pool *p)
{
	struct inode *inode = file_inode(p->src);
	struct timespec64 mt = inode_get_mtime(inode), ct = inode_get_ctime(inode);
	int err;

	if (p->capped)
		return 0;
	if (!p->wmapped && !p->racy && !br_fs_unstamped(inode->i_sb) && !mapping_writably_mapped(p->src->f_mapping) && i_size_read(inode) == p->size_stamp &&
	    timespec64_equal(&mt, &p->mtime) && timespec64_equal(&ct, &p->ctime)) {
		ps->skipped++;
		ps->pending++;
		return 0;
	}
	err = br_pool_copy(ps, p);
	if (err == -EFBIG) {			/* outgrew a cap: stays as it is from here on */
		p->capped = true;
		ps->refused++;
		return 0;
	}
	return err;
}

static void br_pool_drop(struct br_pools *ps, struct br_pool *p)
{
	list_del(&p->link);
	ps->n--;
	ps->total -= p->synced;
	ps->released++;
	fput(p->src);
	fput(p->shadow);
	bitmap_free(p->nz);
	kfree(p);
}

/* Before every chunk the guest sent: refresh every pool, and end those nobody but us holds.  0, or the errno of a refresh that failed (the connection is reset). */
static int br_pools_sync(struct br_pools *ps)
{
	struct br_pool *p, *tmp;
	bool dropped = false;
	int err = 0;

	list_for_each_entry_safe(p, tmp, &ps->list, link) {
		if (p->fresh)
			p->fresh = false;	/* just filled by br_pool_right */
		else if (!err)
			err = br_pool_sync(ps, p);
		if (file_count(p->src) == 1) {	/* the guest closed every descriptor and mapping of it */
			br_pool_drop(ps, p);
			dropped = true;
		}
	}
	if (err)
		ps->refused++;
	if (err || dropped || ps->pending >= BR_POOL_FLUSH)
		br_pools_flush(ps);
	return err;
}

static void br_pools_release(struct br_pools *ps)
{
	struct br_pool *p, *tmp;

	list_for_each_entry_safe(p, tmp, &ps->list, link)
		br_pool_drop(ps, p);
	br_pools_flush(ps);
	kfree(ps->buf);
	ps->buf = NULL;
}

/*
 * The right for a regular file the guest sent: the pool's shadow (one reference in *held), made on first sight.  0 takes over the caller's reference to `f`; an errno leaves it with
 * the caller (the file is not poolable: not regular, a view of kernel state, not readable, over a limit, or the shadow could not be made, e.g. -ENOSYS without memfd sharing).
 */
static int br_pool_right(struct br_pools *ps, struct file *f, struct lkl_bridge_right *rt, struct file **held)
{
	struct inode *inode = file_inode(f);
	struct br_pool *p;
	struct file *shadow;
	loff_t size = i_size_read(inode);
	u64 handle;
	unsigned int kind;
	int err;

	if (!S_ISREG(inode->i_mode) || br_fs_pseudo(inode->i_sb) || !(f->f_mode & FMODE_READ) || !(f->f_mode & FMODE_CAN_READ))
		return -EPERM;
	list_for_each_entry(p, &ps->list, link) {
		if (p->src != f)
			continue;
		fput(f);			/* the same open file again: its pool, and the pool's own reference */
		shadow = p->shadow;
		goto right;
	}
	if (ps->n >= BR_POOL_MAX || (u64)size > BR_POOL_SIZE_MAX || ps->total + (u64)size > BR_POOL_TOTAL_MAX)
		return -EFBIG;
	if (!ps->buf) {
		ps->buf = kmalloc(BR_POOL_CHUNK + PAGE_SIZE, GFP_KERNEL);
		if (!ps->buf)
			return -ENOMEM;
	}
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (p)
		p->nz = bitmap_zalloc(BR_POOL_NZ_BITS, GFP_KERNEL);
	if (!p || !p->nz) {
		kfree(p);
		return -ENOMEM;
	}
	shadow = lkl_hostshm_memfd_create("inneros-pool");
	if (IS_ERR(shadow)) {
		bitmap_free(p->nz);
		kfree(p);
		return PTR_ERR(shadow);
	}
	p->src = f;
	p->shadow = shadow;
	p->fresh = true;
	err = br_pool_copy(ps, p);
	if (err) {
		ps->total -= p->synced;
		fput(shadow);
		bitmap_free(p->nz);
		kfree(p);
		return err;
	}
	list_add_tail(&p->link, &ps->list);
	ps->n++;
	ps->opened++;
	br_pools_flush(ps);
right:
	lkl_hostshm_file_right(shadow, &kind, &handle);
	rt->kind = kind;
	rt->flags = 0;
	rt->handle = handle;
	rt->address = 0;
	rt->length = 0;
	*held = get_file(shadow);
	return 0;
}

/*
 * Descriptors that arrive from the guest: files over shared-memory window slots (the objects a FreeBSD-side server sent, hostshm files), anonymous pipe ends (relayed as bytes) and
 * regular files (a pool: the server gets a shadow memfd) can be handed over; any other kind (a socket, a FIFO by name, a device, an eventfd, a DRM or dma-buf fd) cannot be bridged and
 * resets the connection.  Every descriptor was installed into this thread's table by sock_recvmsg: it is closed here, the file references move to `held`.
 */
struct br_rights {
	struct lkl_bridge_right rt[LKL_BRIDGE_MAX_RIGHTS];
	struct file *held[LKL_BRIDGE_MAX_RIGHTS];
	unsigned int n;
};

/* Abandon the rights: window files are released, each relay is closed in the core and its pipe end dropped. */
static void br_rights_put(struct br_rights *r)
{
	while (r->n) {
		r->n--;
		if (r->rt[r->n].kind == LKL_BRIDGE_RIGHT_RELAY) {
			struct lkl_bridge_request req = { .handle = r->rt[r->n].handle };

			(void)br_call(LKL_BRIDGE_OP_RELAY_CLOSE, &req);
		}
		fput(r->held[r->n]);
	}
}

/* The SEND that carries these rights succeeded: window files are done with, each relay's pipe end moves to its own thread. */
static void br_rights_sent(struct br_conn *c, struct br_rights *r)
{
	unsigned int i;

	for (i = 0; i < r->n; i++) {
		if (r->rt[i].kind == LKL_BRIDGE_RIGHT_RELAY)
			br_relay_start(c, r->held[i], r->rt[i].handle, r->rt[i].flags);
		else
			fput(r->held[i]);
	}
	r->n = 0;
}

/*
 * S2: is descriptor `fd` a dma-buf of a host-3D virtio-gpu blob?  Then *res is its virtio resource id: the core sends the FreeBSD shared-memory object behind that blob in its
 * place (LKL_BRIDGE_RIGHT_GPU).  Called with the descriptor still installed (dma_buf_get takes its own reference).
 */
static bool br_fd_gpu_resource(int fd, u32 *res)
{
#if IS_ENABLED(CONFIG_DMA_SHARED_BUFFER) && IS_ENABLED(CONFIG_DRM_VIRTIO_GPU)
	struct dma_buf *db = dma_buf_get(fd);
	bool ok;

	if (IS_ERR(db))
		return false;
	ok = lkl_virtgpu_dmabuf_resource(db, res);
	dma_buf_put(db);
	return ok;
#else
	return false;
#endif
}

/* 0, or -EPERM when any descriptor cannot be bridged (all of them are released either way). */
static int br_collect_rights(struct br_conn *c, struct br_pools *ps, const char *ctl, size_t len, struct br_rights *out)
{
	const struct cmsghdr *cm;
	size_t off = 0;
	int err = 0;

	out->n = 0;
	while (off + sizeof(*cm) <= len) {
		size_t clen;

		cm = (const struct cmsghdr *)(ctl + off);
		clen = cm->cmsg_len;
		if (clen < sizeof(*cm) || clen > len - off)
			break;
		if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
			const int *fds = (const int *)(ctl + off + sizeof(*cm));
			size_t i, n = (clen - sizeof(*cm)) / sizeof(int);

			for (i = 0; i < n; i++) {
				struct file *f = fget(fds[i]);
				u32 gpu_res = 0;
				bool gpu = f && !lkl_hostshm_file_is(f) && br_fd_gpu_resource(fds[i], &gpu_res);

				close_fd(fds[i]);
				if (f && !err && !gpu) {
					/* A shareable memfd crosses: its content moves into a FreeBSD object now (once).  When it cannot, the server gets a pool shadow. */
					int moved = lkl_hostshm_memfd_promote(f);

					if (moved && moved != -EINVAL && moved != -ENOSYS)
						pr_info_ratelimited("lkl-bridge: memfd not shared (%d), the server gets a copy\n", moved);
				}
				if (!f) {
					err = -EPERM;
				} else if (!err && gpu && out->n < LKL_BRIDGE_MAX_RIGHTS) {
					out->rt[out->n].kind = LKL_BRIDGE_RIGHT_GPU;
					out->rt[out->n].flags = 0;
					out->rt[out->n].handle = gpu_res;
					out->held[out->n++] = f;	/* the file keeps the blob alive until the core has exported its object */
				} else if (!err && lkl_hostshm_file_is(f) && out->n < LKL_BRIDGE_MAX_RIGHTS) {
					u64 handle;

					lkl_hostshm_file_right(f, &out->rt[out->n].kind, &handle);
					out->rt[out->n].handle = handle;
					out->held[out->n++] = f;
				} else if (!err && out->n < LKL_BRIDGE_MAX_RIGHTS && br_file_is_pipe(f) && !br_relay_open_right(c, f, &out->rt[out->n])) {
					out->held[out->n++] = f;	/* a relay: its thread starts once the SEND is out */
				} else if (!err && out->n < LKL_BRIDGE_MAX_RIGHTS && !br_file_is_pipe(f) && !br_pool_right(ps, f, &out->rt[out->n], &out->held[out->n])) {
					out->n++;			/* a pool: held is the shadow, the pool owns the file */
				} else {
					if (!err && !br_file_is_pipe(f))
						ps->refused++;		/* a pipe that failed was counted by the core as a relay refusal */
					err = -EPERM;
					fput(f);
				}
			}
		}
		off += CMSG_ALIGN(clen);
	}
	if (err)
		br_rights_put(out);
	return err;
}

static int br_c2s(void *data)
{
	struct br_conn *c = data;
	char *buf = kmalloc(BR_BUF, GFP_KERNEL);
	char ctl[CMSG_SPACE(sizeof(int) * LKL_BRIDGE_MAX_RIGHTS)];
	struct br_rights rights;
	struct br_pools pools;

	br_pools_init(&pools);
	rights.n = 0;
	if (!buf || unshare_files()) {
		br_conn_abort(c, true);
		goto out;
	}
	for (;;) {
		struct msghdr msg = {};
		struct kvec iov = { .iov_base = buf, .iov_len = BR_BUF };
		size_t off = 0, clen;
		int n;

		iov_iter_kvec(&msg.msg_iter, ITER_DEST, &iov, 1, BR_BUF);
		msg.msg_control_user = (void __user *)ctl;
		msg.msg_controllen = sizeof(ctl);
		msg.msg_control_is_user = true;
		n = sock_recvmsg(c->sock, &msg, 0);
		if (n < 0 || test_bit(BR_DYING, &c->flags))
			break;
		clen = sizeof(ctl) - msg.msg_controllen;
		if (clen || (msg.msg_flags & MSG_CTRUNC)) {
			/* Descriptors without data, or more than fit, are protocol violations; so is any descriptor that is not a window file. */
			bool bad = (msg.msg_flags & MSG_CTRUNC) || n == 0;

			if (br_collect_rights(c, &pools, ctl, clen, &rights) || bad) {
				br_pools_flush(&pools);
				br_rights_put(&rights);
				br_conn_abort(c, true);
				break;
			}
		}
		if (n == 0) {			/* the guest closed its write side */
			struct lkl_bridge_request req = { .handle = c->handle, .how = 1 };

			set_bit(BR_GUEST_EOF, &c->flags);
			(void)br_call(LKL_BRIDGE_OP_SHUTDOWN, &req);
			goto out;
		}
		if (br_pools_sync(&pools)) {	/* before the message: what the client wrote into its pools reaches the shadows first */
			br_rights_put(&rights);
			br_conn_abort(c, true);
			break;
		}
		while (off < (size_t)n) {
			struct lkl_bridge_request req = { .handle = c->handle, .buffer = buf + off, .length = n - off,
							  .rights = rights.rt, .nrights = rights.n };
			int seq = atomic_read(&wake_seq), r;

			r = br_call(LKL_BRIDGE_OP_SEND, &req);
			if (r > 0) {
				off += r;
				br_rights_sent(c, &rights);	/* delivered with the first byte of this chunk */
			} else if (r == -EAGAIN) {
				br_wait(seq, c);
				if (test_bit(BR_DYING, &c->flags)) {
					br_rights_put(&rights);
					goto out;
				}
			} else {
				br_rights_put(&rights);
				br_conn_abort(c, true);
				goto out;
			}
		}
	}
	br_conn_abort(c, false);
out:
	br_rights_put(&rights);
	br_pools_release(&pools);
	kfree(buf);
	br_conn_put(c);
	return 0;
}

/*
 * Send one chunk to the guest socket; `rt`/`nr` (rights returned by the server with its first byte) become hostshm files, /dev/null files or Linux pipes (a relay: the write end is
 * what the client receives, the read end stays here), installed as descriptors of this thread, delivered as SCM_RIGHTS with the first sendmsg and closed here (the in-flight message
 * holds the files).  The relay threads start only once the message is out.  Slots that could not become files are released, relays closed.  Returns bytes sent or a negative errno.
 */
static int br_deliver(struct br_conn *c, const char *buf, size_t len, struct lkl_bridge_right *rt, unsigned int nr)
{
	char cbuf[CMSG_SPACE(sizeof(int) * LKL_BRIDGE_MAX_RIGHTS)];
	struct msghdr msg = { .msg_flags = MSG_NOSIGNAL };
	struct kvec iov = { .iov_base = (void *)buf, .iov_len = len };
	int fds[LKL_BRIDGE_MAX_RIGHTS];
	struct file *rd[LKL_BRIDGE_MAX_RIGHTS] = { };		/* a relay's pipe read end until its thread starts */
	unsigned int i, made = 0;
	int err = 0, sent;

	for (i = 0; i < nr; i++) {
		struct file *f;
		int fd;

		if (rt[i].kind == LKL_BRIDGE_RIGHT_INERT) {
			f = filp_open("/dev/null", O_RDWR, 0);		/* the server's descriptor had nothing to share: an inert stand-in of our own */
		} else if (rt[i].kind == LKL_BRIDGE_RIGHT_RELAY) {
			f = br_relay_pipe(&rd[i]);			/* a server pipe write end: the client gets the write end of a Linux pipe */
		} else if (rt[i].kind != LKL_BRIDGE_RIGHT_SHM) {
			err = -EINVAL;
			break;
		} else {
			f = lkl_hostshm_file_create(rt[i].handle, rt[i].address, rt[i].length, rt[i].flags, (unsigned long)c);
		}
		if (IS_ERR(f)) {
			err = PTR_ERR(f);
			break;
		}
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			fput(f);		/* releases its slot */
			err = fd;
			break;
		}
		fd_install(fd, f);
		fds[made++] = fd;
	}
	if (err) {
		struct lkl_bridge_request rel;

		for (i = made; i < nr; i++) {	/* slots whose files were never made */
			if (rt[i].kind == LKL_BRIDGE_RIGHT_INERT || rt[i].kind == LKL_BRIDGE_RIGHT_RELAY)
				continue;
			memset(&rel, 0, sizeof(rel));
			rel.handle = rt[i].handle;
			(void)br_call(LKL_BRIDGE_OP_WIN_RELEASE, &rel);
		}
		for (i = 0; i < nr; i++) {	/* no relay of this message will run: the core closes its ends, the read ends go */
			if (rt[i].kind != LKL_BRIDGE_RIGHT_RELAY)
				continue;
			memset(&rel, 0, sizeof(rel));
			rel.handle = rt[i].handle;
			(void)br_call(LKL_BRIDGE_OP_RELAY_CLOSE, &rel);
			if (rd[i])
				fput(rd[i]);
		}
		for (i = 0; i < made; i++)
			close_fd(fds[i]);
		return err;
	}
	if (made) {
		struct cmsghdr *cm = (struct cmsghdr *)cbuf;

		memset(cbuf, 0, sizeof(cbuf));
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(made * sizeof(int));
		memcpy(CMSG_DATA(cm), fds, made * sizeof(int));
		msg.msg_control = cbuf;
		msg.msg_controllen = CMSG_SPACE(made * sizeof(int));
	}
	sent = kernel_sendmsg(c->sock, &msg, &iov, 1, len);
	for (i = 0; i < made; i++)
		close_fd(fds[i]);
	for (i = 0; i < nr; i++) {
		if (!rd[i])
			continue;
		if (sent > 0) {
			br_relay_start(c, rd[i], rt[i].handle, rt[i].flags);	/* the relay thread owns the read end from here */
		} else {
			struct lkl_bridge_request rel = { .handle = rt[i].handle };

			(void)br_call(LKL_BRIDGE_OP_RELAY_CLOSE, &rel);
			fput(rd[i]);
		}
	}
	return sent;
}

static int br_s2c(void *data)
{
	struct br_conn *c = data;
	char *buf = kmalloc(BR_BUF, GFP_KERNEL);
	struct lkl_bridge_right rights[LKL_BRIDGE_MAX_RIGHTS];

	if (!buf || unshare_files()) {
		br_conn_abort(c, true);
		goto out;
	}
	while (!test_bit(BR_DYING, &c->flags)) {
		struct lkl_bridge_request req = { .handle = c->handle, .buffer = buf, .length = BR_BUF, .rights = rights };
		int seq = atomic_read(&wake_seq), r;

		r = br_call(LKL_BRIDGE_OP_RECV, &req);
		if (r == -EAGAIN) {
			br_wait(seq, c);
		} else if (r > 0) {
			size_t off = 0;
			unsigned int nr = req.nrights;

			while (off < (size_t)r) {
				int s = br_deliver(c, buf + off, r - off, rights, nr);

				if (s <= 0) {
					br_conn_abort(c, false);	/* the guest side is gone: nobody to reset */
					goto out;
				}
				off += s;
				nr = 0;				/* the rights went with the first byte */
			}
		} else {
			/* EOF or error from the server: reset unless the guest already closed its write side by itself. */
			br_conn_abort(c, !test_bit(BR_GUEST_EOF, &c->flags));
			break;
		}
	}
out:
	kfree(buf);
	br_conn_put(c);
	return 0;
}

/* Called by the acceptor with a freshly accepted guest socket. */
static void br_conn_new(struct br_endpoint *ep, struct socket *sock)
{
	struct lkl_bridge_request req = { .handle = ep->id };
	struct task_struct *t;
	struct br_conn *c;
	unsigned long flags;
	int err;

	if (atomic_read(&ep->nconns) >= (int)ep->max_conn)
		goto reset;
	err = br_call(LKL_BRIDGE_OP_OPEN, &req);
	if (err)
		goto reset;			/* the server is absent or refused: the client sees ECONNRESET at once, a reconnect needs nothing */
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) {
		struct lkl_bridge_request close_req = { .handle = req.result_handle };

		(void)br_call(LKL_BRIDGE_OP_CLOSE, &close_req);
		goto reset;
	}
	c->ep = ep;
	c->sock = sock;
	c->handle = req.result_handle;
	atomic_set(&c->refs, 2);
	kref_get(&ep->ref);
	atomic_inc(&ep->nconns);
	spin_lock_irqsave(&ep->lock, flags);
	list_add_tail(&c->link, &ep->conns);
	spin_unlock_irqrestore(&ep->lock, flags);
	t = kthread_run(br_c2s, c, "inneros-c2s");
	if (IS_ERR(t)) {
		br_conn_abort(c, true);
		br_conn_put(c);		/* the s2c reference */
		br_conn_put(c);		/* the c2s reference: its thread never ran */
		return;
	}
	t = kthread_run(br_s2c, c, "inneros-s2c");
	if (IS_ERR(t)) {
		br_conn_abort(c, true);
		br_conn_put(c);		/* the s2c reference: its thread never ran */
	}
	return;
reset:
	{
		struct sock *peer = unix_peer_get(sock->sk);

		if (peer) {
			WRITE_ONCE(peer->sk_err, ECONNRESET);
			sk_error_report(peer);
			sock_put(peer);
		}
	}
	sock_release(sock);
}

/* ---- endpoints -------------------------------------------------------------------------------------------------------------------------------------------------- */

static int br_acceptor(void *data)
{
	struct br_endpoint *ep = data;

	while (!atomic_read(&ep->stop)) {
		struct socket *ns;
		int err;

		if (!ep->lsock) {
			if (br_listen(ep)) {
				schedule_timeout_uninterruptible(HZ);
				continue;
			}
		}
		err = kernel_accept(ep->lsock, &ns, 0);
		if (err == 0) {
			br_conn_new(ep, ns);
			continue;
		}
		if (atomic_read(&ep->stop))
			break;
		if (err == -EAGAIN || err == -ERESTARTSYS) {
			if (!br_path_ok(ep)) {	/* hidden or deleted: listen again at the path */
				sock_release(ep->lsock);
				ep->lsock = NULL;
			}
			continue;
		}
		sock_release(ep->lsock);	/* a broken listener: recreate it */
		ep->lsock = NULL;
		schedule_timeout_uninterruptible(HZ / 10);
	}
	if (ep->lsock) {
		if (br_path_ok(ep))		/* never remove a successor endpoint's socket */
			br_unlink_stale(ep->path);
		sock_release(ep->lsock);
		ep->lsock = NULL;
	}
	kref_put(&ep->ref, br_ep_release);
	return 0;
}

static void br_ep_stop(struct br_endpoint *ep)
{
	struct br_conn *c;
	unsigned long flags;

	atomic_set(&ep->stop, 1);		/* the acceptor notices within one accept timeout and owns its listener */
	spin_lock_irqsave(&ep->lock, flags);
	list_for_each_entry(c, &ep->conns, link)
		br_conn_abort(c, true);
	spin_unlock_irqrestore(&ep->lock, flags);
}

static void br_cfg_work(struct work_struct *work)
{
	unsigned long live[LKL_BRIDGE_MAX_EP];
	unsigned int n = 0, i;
	struct br_endpoint *ep, *tmp;
	struct lkl_bridge_request req;

	mutex_lock(&endpoints_lock);
	for (i = 0; i < LKL_BRIDGE_MAX_EP; i++) {
		memset(&req, 0, sizeof(req));
		req.handle = i;
		if (br_call(LKL_BRIDGE_OP_EP_GET, &req) == 0) {
			struct task_struct *t;
			bool known = false;

			live[n++] = req.result_handle;
			list_for_each_entry(ep, &endpoints, link)
				if (ep->id == req.result_handle)
					known = true;
			if (known)
				continue;
			ep = kzalloc(sizeof(*ep), GFP_KERNEL);
			if (!ep)
				continue;
			kref_init(&ep->ref);
			ep->id = req.result_handle;
			strscpy(ep->path, req.path, sizeof(ep->path));
			ep->mode = req.mode;
			ep->gid = req.gid;
			ep->uid = req.uid;
			ep->max_conn = req.max_conn;
			ep->flags = req.flags;
			spin_lock_init(&ep->lock);
			INIT_LIST_HEAD(&ep->conns);
			kref_get(&ep->ref);		/* the acceptor's reference */
			list_add_tail(&ep->link, &endpoints);
			t = kthread_run(br_acceptor, ep, "inneros-accept");
			if (IS_ERR(t)) {
				list_del(&ep->link);
				kref_put(&ep->ref, br_ep_release);
				kref_put(&ep->ref, br_ep_release);
			}
		}
	}
	list_for_each_entry_safe(ep, tmp, &endpoints, link) {
		bool still = false;

		for (i = 0; i < n; i++)
			if (live[i] == ep->id)
				still = true;
		if (still)
			continue;
		list_del(&ep->link);
		br_ep_stop(ep);
		kref_put(&ep->ref, br_ep_release);	/* the registry's reference */
	}
	{	/* memfd_create() shares memory with FreeBSD while any live endpoint has not opted out */
		bool memfd_on = false;

		list_for_each_entry(ep, &endpoints, link)
			if (!(ep->flags & LKL_BRIDGE_EP_F_NO_MEMFD))
				memfd_on = true;
		lkl_hostshm_memfd_enable(memfd_on);
	}
	mutex_unlock(&endpoints_lock);
}

static DECLARE_WORK(br_cfg, br_cfg_work);

static irqreturn_t br_data_interrupt(int irq, void *opaque)
{
	br_wake();
	return IRQ_HANDLED;
}

/* A call that answered PENDING has finished: wake br_call().  Not br_wake(): a receiver that found nothing must not take its own answer for new data. */
static irqreturn_t br_call_interrupt(int irq, void *opaque)
{
	wake_up_all(&bridge_wq);
	return IRQ_HANDLED;
}

static irqreturn_t br_cfg_interrupt(int irq, void *opaque)
{
	schedule_work(&br_cfg);
	return IRQ_HANDLED;
}

static int br_register_irq(const char *name, irq_handler_t handler, unsigned int kind, int *irq)
{
	struct lkl_bridge_request req = { .flags = kind };
	int err;

	*irq = lkl_get_free_irq(name);
	if (*irq < 0)
		return *irq;
	err = request_irq(*irq, handler, 0, name, &bridge_wq);
	if (err)
		goto put;
	req.irq = *irq;
	err = br_call(LKL_BRIDGE_OP_REGISTER_IRQ, &req);
	if (err)
		goto free;
	return 0;
free:
	free_irq(*irq, &bridge_wq);
put:
	lkl_put_irq(*irq, name);
	*irq = 0;
	return err;
}

static int bridge_initialize(void)
{
	int err;

	if (!READ_ONCE(bops))
		return 0;
	err = br_register_irq("inneros-bridge-call", br_call_interrupt, LKL_BRIDGE_IRQ_CALL, &call_irq);
	if (err)
		return err;
	err = br_register_irq("inneros-bridge", br_data_interrupt, LKL_BRIDGE_IRQ_DATA, &data_irq);
	if (err)
		return err;
	return br_register_irq("inneros-bridge-cfg", br_cfg_interrupt, LKL_BRIDGE_IRQ_CONFIG, &cfg_irq);
}
late_initcall(bridge_initialize);
