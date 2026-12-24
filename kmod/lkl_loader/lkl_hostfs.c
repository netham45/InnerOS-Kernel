/*
 * lkl_hostfs.c - the native FreeBSD backend of the host file tree and of host programs (core/include/lkl_host_fs.h, lkl_host_exec.h; docs/HOST_FS.md).
 * Native kernel code with the running kernel's own headers, so struct stat / struct dirent / struct uio of 11.4 and 14.x are native here; the core sees only the two
 * tables below (reached through lkl_native_host_backend, lkl_hostbe.c).
 *
 * File tree: path based and stateless, at syscall level (kern_statat, kern_openat + kern_preadv/kern_pwritev + kern_close, kern_getdirentries, kern_mkdirat,
 * kern_rmdirat, kern_unlinkat, kern_renameat, kern_symlinkat, kern_readlinkat, kern_truncate) on the CALLING thread: every call opens what it needs and closes it
 * again, so no descriptor outlives a call and any guest thread may call.  The file system's own permissions and the calling process's credentials apply.
 *
 * Host programs: a plain spawn, done by the helper tools/lklctl/hostexecd.c (a userland process the operator runs: a kernel thread cannot give a child its own
 * stdio).  The backend connects to the helper's UNIX socket (lkl_hostexec_proto.h), sends the request and reads frames: the program's output and its end.  A program
 * handle is a slot of a small table; its socket is a kernel socket not tied to any process, so any thread may poll it.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/mbuf.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/stat.h>
#include <sys/syscallsubr.h>
#include <sys/un.h>
#include <sys/uio.h>
#include "lkl_loader.h"
#include "lkl_host_fs.h"
#include "lkl_host_exec.h"
#include "lkl_hexec_probe.h"
#include "lkl_hostexec_proto.h"

static MALLOC_DEFINE(M_LKLHF, "lklhostfs", "LKL host file tree and host programs");

/* ---- file tree ------------------------------------------------------------------------------------------------------------------------------------------ */

#define HF_PATH(p) __DECONST(char *, (p))

static int
hf_stat(void *td, const char *path, struct lkl_hfs_stat *o)
{
	struct stat sb;
	int error;

#if __FreeBSD_version >= 1400000
	error = kern_statat(td, AT_SYMLINK_NOFOLLOW, AT_FDCWD, path, UIO_SYSSPACE, &sb);
#else
	error = kern_statat(td, AT_SYMLINK_NOFOLLOW, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE, &sb, NULL);
#endif
	if (error != 0)
		return (error);
	bzero(o, sizeof(*o));
	o->ino = sb.st_ino;
	o->size = sb.st_size;
	o->blocks = sb.st_blocks;
	o->rdev = (lkl_u64)(u_int)sb.st_rdev;
	o->dev = (lkl_u64)(u_int)sb.st_dev;
	o->mode = sb.st_mode;
	o->nlink = sb.st_nlink;
	o->uid = sb.st_uid;
	o->gid = sb.st_gid;
	o->blksize = sb.st_blksize;
	o->atime_sec = sb.st_atim.tv_sec;
	o->atime_nsec = sb.st_atim.tv_nsec;
	o->mtime_sec = sb.st_mtim.tv_sec;
	o->mtime_nsec = sb.st_mtim.tv_nsec;
	o->ctime_sec = sb.st_ctim.tv_sec;
	o->ctime_nsec = sb.st_ctim.tv_nsec;
	return (0);
}

static int
hf_oflags(lkl_u32 f)
{
	int fl;

	switch (f & LKL_HFS_O_ACCMODE) {
	case LKL_HFS_O_WRONLY: fl = O_WRONLY; break;
	case LKL_HFS_O_RDWR: fl = O_RDWR; break;
	default: fl = O_RDONLY; break;
	}
	if (f & LKL_HFS_O_CREAT)
		fl |= O_CREAT;
	if (f & LKL_HFS_O_EXCL)
		fl |= O_EXCL;
	if (f & LKL_HFS_O_TRUNC)
		fl |= O_TRUNC;
	if (f & LKL_HFS_O_APPEND)
		fl |= O_APPEND;
	return (fl);
}

/* Open @path in the calling thread's process; the descriptor is in td_retval[0]. */
static int
hf_open_fd(struct thread *td, const char *path, int fl, int mode, int *fdp)
{
	int error = kern_openat(td, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE, fl, mode);

	if (error == 0)
		*fdp = td->td_retval[0];
	return (error);
}

static int
hf_open(void *td, const char *path, lkl_u32 flags, lkl_u32 mode)
{
	int fd, error = hf_open_fd(td, path, hf_oflags(flags), mode & 07777, &fd);

	if (error == 0)
		(void)kern_close(td, fd);
	return (error);
}

static int
hf_xfer(void *tdp, const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done, int write)
{
	struct thread *td = tdp;
	struct iovec v[32];
	struct uio auio;
	lkl_u64 want = 0;
	lkl_u32 i;
	int fd, error;

	*done = 0;
	if (cnt == 0 || cnt > nitems(v))
		return (EINVAL);
	for (i = 0; i < cnt; i++) {
		v[i].iov_base = iov[i].base;
		v[i].iov_len = iov[i].len;
		want += iov[i].len;
	}
	error = hf_open_fd(td, path, write ? O_WRONLY : O_RDONLY, 0, &fd);
	if (error != 0)
		return (error);
	bzero(&auio, sizeof(auio));
	auio.uio_iov = v;
	auio.uio_iovcnt = cnt;
	auio.uio_offset = off;
	auio.uio_resid = want;
	auio.uio_segflg = UIO_SYSSPACE;
	auio.uio_rw = write ? UIO_WRITE : UIO_READ;
	auio.uio_td = td;
	error = write ? kern_pwritev(td, fd, &auio, off) : kern_preadv(td, fd, &auio, off);
	*done = want - auio.uio_resid;
	(void)kern_close(td, fd);
	return (error);
}

static int
hf_read(void *td, const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done)
{
	return (hf_xfer(td, path, off, iov, cnt, done, 0));
}

static int
hf_write(void *td, const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done)
{
	return (hf_xfer(td, path, off, iov, cnt, done, 1));
}

static int
hf_truncate(void *td, const char *path, lkl_u64 len)
{
	return (kern_truncate(td, HF_PATH(path), UIO_SYSSPACE, (off_t)len));
}

static int
hf_mkdir(void *td, const char *path, lkl_u32 mode)
{
	return (kern_mkdirat(td, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE, mode & 07777));
}

static int
hf_rmdir(void *td, const char *path)
{
#if __FreeBSD_version >= 1400000
	return (kern_frmdirat(td, AT_FDCWD, HF_PATH(path), FD_NONE, UIO_SYSSPACE, 0));
#else
	return (kern_rmdirat(td, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE));
#endif
}

static int
hf_unlink(void *td, const char *path)
{
#if __FreeBSD_version >= 1400000
	return (kern_funlinkat(td, AT_FDCWD, HF_PATH(path), FD_NONE, UIO_SYSSPACE, 0, 0));
#else
	return (kern_unlinkat(td, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE, 0));
#endif
}

static int
hf_rename(void *td, const char *from, const char *to)
{
	return (kern_renameat(td, AT_FDCWD, HF_PATH(from), AT_FDCWD, HF_PATH(to), UIO_SYSSPACE));
}

static int
hf_symlink(void *td, const char *target, const char *path)
{
	return (kern_symlinkat(td, HF_PATH(target), AT_FDCWD, HF_PATH(path), UIO_SYSSPACE));
}

static int
hf_readlink(void *tdp, const char *path, char *buf, lkl_u32 len, lkl_u32 *outlen)
{
	struct thread *td = tdp;
	int error = kern_readlinkat(td, AT_FDCWD, HF_PATH(path), UIO_SYSSPACE, buf, UIO_SYSSPACE, len);

	if (error == 0)
		*outlen = td->td_retval[0];
	return (error);
}

#define HF_DIRBUF 16384

static int
hf_readdir(void *tdp, const char *path, lkl_u64 first, void *out, lkl_u32 len, lkl_u32 *count, lkl_u32 *used, lkl_u32 *eof)
{
	struct thread *td = tdp;
	char *buf;
	lkl_u64 index = 0;
	lkl_u32 n = 0, off = 0;
	int fd, error, full = 0;
#if __FreeBSD_version >= 1400000
	off_t base;
#else
	long base;
#endif

	*count = *used = *eof = 0;
	error = hf_open_fd(td, path, O_RDONLY | O_DIRECTORY, 0, &fd);
	if (error != 0)
		return (error);
	buf = malloc(HF_DIRBUF, M_LKLHF, M_WAITOK);
	for (;;) {
		int got, pos = 0;

		base = 0;
#if __FreeBSD_version >= 1400000
		error = kern_getdirentries(td, fd, buf, HF_DIRBUF, &base, NULL, UIO_SYSSPACE);
#else
		error = kern_getdirentries(td, fd, buf, HF_DIRBUF, &base, NULL, UIO_SYSSPACE);
#endif
		if (error != 0)
			break;
		got = td->td_retval[0];
		if (got <= 0) {
			*eof = 1;
			break;
		}
		while (pos < got) {
			struct dirent *d = (struct dirent *)(buf + pos);
			struct lkl_hfs_dirent *o;
			lkl_u32 rec, nl;

			if (d->d_reclen == 0)
				break;
			pos += d->d_reclen;
			if (d->d_fileno == 0 || d->d_type == DT_WHT)
				continue;
			nl = d->d_namlen;
			if ((nl == 1 && d->d_name[0] == '.') || (nl == 2 && d->d_name[0] == '.' && d->d_name[1] == '.'))
				continue;
			if (index++ < first)
				continue;
			rec = roundup2(sizeof(*o) + nl + 1, 8);
			if (off + rec > len) {
				index--;	/* not stored: the next call starts with it */
				full = 1;
				break;
			}
			o = (struct lkl_hfs_dirent *)((char *)out + off);
			o->ino = d->d_fileno;
			o->reclen = rec;
			o->type = d->d_type;
			o->namlen = nl;
			o->pad = 0;
			bcopy(d->d_name, o->name, nl);
			bzero(o->name + nl, rec - sizeof(*o) - nl);
			off += rec;
			n++;
		}
		if (full)
			break;
	}
	free(buf, M_LKLHF);
	(void)kern_close(td, fd);
	if (error == 0 && n == 0 && full)
		return (EINVAL);
	*count = n;
	*used = off;
	return (error);
}

static int
hf_fsync(void *td, const char *path)
{
	int fd, error = hf_open_fd(td, path, O_RDONLY, 0, &fd);

	if (error != 0)
		return (error);
	error = kern_fsync(td, fd, true);
	(void)kern_close(td, fd);
	return (error);
}

const struct lkl_host_fs_ops lkl_freebsd_host_fs_ops = {
	.caps = LKL_HFS_CAP_WRITE,
	.stat = hf_stat,
	.readdir = hf_readdir,
	.open = hf_open,
	.read = hf_read,
	.write = hf_write,
	.truncate = hf_truncate,
	.mkdir = hf_mkdir,
	.rmdir = hf_rmdir,
	.unlink = hf_unlink,
	.rename = hf_rename,
	.symlink = hf_symlink,
	.readlink = hf_readlink,
	.fsync = hf_fsync,
};

/* ---- host programs -------------------------------------------------------------------------------------------------------------------------------------- */

#define HX_SLOTS 64

struct hx {
	struct socket *so;
	lkl_u64 handle;			/* slot + 1 | generation << 8; 0 = free */
	struct lkl_hx_frame fh;		/* the frame being read */
	lkl_u32 fh_have;		/* header bytes read */
	lkl_u32 body_have;		/* payload bytes of the current frame consumed */
	char tail[4];			/* an exit / fail payload */
	int ended;			/* the exit or fail frame was read */
	lkl_s32 status;
	int failed;			/* LKL_HX_F_FAIL: errno */
	int busy;			/* a poll is running on it */
};

static struct mtx hx_mtx;
static struct hx hx_tab[HX_SLOTS];
static lkl_u32 hx_gen;

static void
hx_init(void *arg __unused)
{
	mtx_init(&hx_mtx, "lklhostx", NULL, MTX_DEF);
}
SYSINIT(lklhostx, SI_SUB_LOCK, SI_ORDER_ANY, hx_init, NULL);

static int
hx_probe(const lkl_u8 *hdr, lkl_u32 len)
{
	return (lkl_hexec_probe_freebsd(hdr, len));
}

static int
hx_send_all(struct socket *so, struct thread *td, const void *p, size_t n)
{
	struct iovec iov;
	struct uio uio;

	iov.iov_base = __DECONST(void *, p);
	iov.iov_len = n;
	bzero(&uio, sizeof(uio));
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_resid = n;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = UIO_WRITE;
	uio.uio_td = td;
	return (sosend(so, NULL, &uio, NULL, NULL, 0, td));
}

static int
hx_start(void *tdp, const struct lkl_hexec_start *s, lkl_u64 *handle, lkl_u64 *progress __unused)
{
	struct thread *td = tdp;
	struct sockaddr_un sun;
	struct socket *so = NULL;
	struct lkl_hx_req rq;
	struct hx *h = NULL;
	lkl_u32 plen = strlen(s->path) + 1, i;
	int error;

	if ((lkl_u64)plen + s->args_len + s->env_len > LKL_HX_MAX_BODY)
		return (E2BIG);
	error = socreate(AF_UNIX, &so, SOCK_STREAM, 0, td->td_ucred, td);
	if (error != 0)
		return (error);
	SOCK_LOCK(so);
	so->so_options |= SO_NOSIGPIPE;
	SOCK_UNLOCK(so);
	bzero(&sun, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, LKL_HX_SOCK_PATH, sizeof(sun.sun_path));
	sun.sun_len = offsetof(struct sockaddr_un, sun_path) + strlen(sun.sun_path) + 1;
	error = soconnect(so, (struct sockaddr *)&sun, td);
	if (error != 0) {
		soclose(so);
		return (error == ENOENT || error == ECONNREFUSED ? ENXIO : error);	/* no helper running */
	}
	bzero(&rq, sizeof(rq));
	rq.magic = LKL_HX_MAGIC;
	rq.version = LKL_HX_VERSION;
	rq.path_len = plen;
	rq.argc = s->argc;
	rq.args_len = s->args_len;
	rq.envc = s->envc;
	rq.env_len = s->env_len;
	error = hx_send_all(so, td, &rq, sizeof(rq));
	if (error == 0)
		error = hx_send_all(so, td, s->path, plen);
	if (error == 0 && s->args_len)
		error = hx_send_all(so, td, s->args, s->args_len);
	if (error == 0 && s->env_len)
		error = hx_send_all(so, td, s->env, s->env_len);
	if (error != 0) {
		soclose(so);
		return (error);
	}
	mtx_lock(&hx_mtx);
	for (i = 0; i < HX_SLOTS; i++)
		if (hx_tab[i].handle == 0) {
			h = &hx_tab[i];
			bzero(h, sizeof(*h));
			h->so = so;
			h->handle = (lkl_u64)(i + 1) | ((lkl_u64)(++hx_gen) << 8);
			break;
		}
	mtx_unlock(&hx_mtx);
	if (h == NULL) {
		soclose(so);
		return (EMFILE);
	}
	*handle = h->handle;
	return (0);
}

static struct hx *
hx_find(lkl_u64 handle)
{
	lkl_u32 slot = (handle & 0xff);
	struct hx *h;

	if (slot == 0 || slot > HX_SLOTS)
		return (NULL);
	h = &hx_tab[slot - 1];
	return (h->handle == handle ? h : NULL);
}

/* Read up to @n bytes into @p without blocking: bytes read, 0 = nothing now (or EOF: *eofp), < 0 = errno. */
static int
hx_recv(struct hx *h, struct thread *td, void *p, size_t n, int *eofp)
{
	struct iovec iov;
	struct uio uio;
	int flags = MSG_DONTWAIT, error;

	iov.iov_base = p;
	iov.iov_len = n;
	bzero(&uio, sizeof(uio));
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_resid = n;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = UIO_READ;
	uio.uio_td = td;
	error = soreceive(h->so, NULL, &uio, NULL, NULL, &flags);
	if (error == EWOULDBLOCK || error == EAGAIN)
		return (0);
	if (error != 0)
		return (-error);
	if (uio.uio_resid == (ssize_t)n)
		*eofp = 1;
	return (n - uio.uio_resid);
}

/* hx_step results (an errno is returned negated). */
#define HXS_NONE  0		/* nothing to read now */
#define HXS_OUT   1		/* output stored in the poll record */
#define HXS_AGAIN 2		/* progress (a frame boundary, the end): look again */

static int
hx_gone(struct hx *h)
{
	h->ended = 1;		/* the helper went away without an end frame */
	h->status = 127 << 8;
	return (HXS_AGAIN);
}

/* One non-blocking step of the frame reader. */
static int
hx_step(struct hx *h, struct thread *td, struct lkl_hexec_poll *p)
{
	int eof = 0, r;

	if (h->fh_have < sizeof(h->fh)) {
		r = hx_recv(h, td, (char *)&h->fh + h->fh_have, sizeof(h->fh) - h->fh_have, &eof);
		if (r < 0)
			return (r);
		h->fh_have += r;
		if (h->fh_have < sizeof(h->fh))
			return (eof ? hx_gone(h) : HXS_NONE);
		if (h->fh.len > 1u << 20 || h->fh.type < LKL_HX_F_OUT || h->fh.type > LKL_HX_F_FAIL)
			return (-EPROTO);
		h->body_have = 0;
	}
	if (h->fh.type == LKL_HX_F_OUT || h->fh.type == LKL_HX_F_ERR) {
		lkl_u32 want;

		if (h->fh.len == h->body_have) {
			h->fh_have = 0;
			return (HXS_AGAIN);	/* next frame */
		}
		want = MIN(h->fh.len - h->body_have, p->cap);
		if (want == 0)
			return (HXS_NONE);
		r = hx_recv(h, td, p->out, want, &eof);
		if (r < 0)
			return (r);
		if (r == 0)
			return (eof ? hx_gone(h) : HXS_NONE);
		h->body_have += r;
		p->out_len = r;
		p->stream = h->fh.type == LKL_HX_F_OUT ? LKL_HEXEC_STREAM_OUT : LKL_HEXEC_STREAM_ERR;
		if (h->body_have == h->fh.len)
			h->fh_have = 0;
		return (HXS_OUT);
	}
	/* EXIT / FAIL: a 4-byte payload. */
	if (h->fh.len != 4)
		return (-EPROTO);
	r = hx_recv(h, td, h->tail + h->body_have, 4 - h->body_have, &eof);
	if (r < 0)
		return (r);
	h->body_have += r;
	if (h->body_have < 4)
		return (eof ? hx_gone(h) : HXS_NONE);
	{
		lkl_s32 v;

		bcopy(h->tail, &v, 4);
		if (h->fh.type == LKL_HX_F_EXIT)
			h->status = v;
		else {
			h->failed = v;
			h->status = 127 << 8;
		}
	}
	h->ended = 1;
	return (HXS_AGAIN);
}

static int
hx_poll(void *tdp, lkl_u64 handle, struct lkl_hexec_poll *p)
{
	struct thread *td = tdp;
	struct hx *h;
	int waited = 0, r;

	mtx_lock(&hx_mtx);
	h = hx_find(handle);
	if (h == NULL || h->busy) {
		mtx_unlock(&hx_mtx);
		return (h == NULL ? EBADF : EBUSY);
	}
	h->busy = 1;
	mtx_unlock(&hx_mtx);
	p->out_len = 0;
	p->state = LKL_HEXEC_ST_RUNNING;
	for (;;) {
		if (h->ended) {
			p->state = LKL_HEXEC_ST_EXITED;
			p->status = h->status;
			r = 0;
			break;
		}
		r = hx_step(h, td, p);
		if (r == HXS_AGAIN)
			continue;
		if (r == HXS_OUT) {
			r = 0;
			break;
		}
		if (r < 0) {
			r = -r;
			break;
		}
		if (waited >= (int)p->timeout_ms)
			break;
		pause("lklhxp", MAX(1, hz / 1000));
		waited++;
	}
	h->busy = 0;
	return (r);
}

static int
hx_close(void *tdp, lkl_u64 handle)
{
	struct hx *h;
	struct socket *so;

	mtx_lock(&hx_mtx);
	h = hx_find(handle);
	if (h == NULL || h->busy) {
		mtx_unlock(&hx_mtx);
		return (h == NULL ? EBADF : EBUSY);
	}
	so = h->so;
	h->so = NULL;
	h->handle = 0;
	mtx_unlock(&hx_mtx);
	soclose(so);		/* the helper sees EOF and kills a program that still runs */
	return (0);
}

const struct lkl_host_exec_ops lkl_freebsd_host_exec_ops = {
	.caps = LKL_HEXEC_CAP_OUTPUT | LKL_HEXEC_CAP_STATUS,
	.family = LKL_HEXEC_FAMILY_SPAWN,
	.probe = hx_probe,
	.start = hx_start,
	.poll = hx_poll,
	.close = hx_close,
};
