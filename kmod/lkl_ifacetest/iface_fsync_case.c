/* Native kern_fsync case: kimports.kern_fsync and loader.kern_fsync.
 *
 * Both IDs execute the production lkl_tables.c entry, BIND(kern_fsync,
 * kern_fsync): the native kern_fsync(td, fd, fullsync), which takes the vnode
 * write-start/lock and runs VOP_FSYNC(MNT_WAIT) (VOP_FDATASYNC /
 * VOP_FSYNC(MNT_NOWAIT) for fullsync == false).  The positive case therefore
 * runs the real filesystem sync of the guest root filesystem on a dedicated,
 * disposable regular file, not a device or a mock.  Evidence collected:
 *
 *   - the fixture is a DTYPE_VNODE VREG vnode created exclusively by this
 *     case; its bytes (three 1 KiB chunks, one straddling a 4 KiB page
 *     boundary, separated by holes that must stay zero) are written through
 *     kern_pwritev and read back through kern_preadv before AND after the
 *     sync, byte for byte, including the zero-filled holes and the exact
 *     end of file;
 *   - kern_fsync(fd, true) returns 0 on the live descriptor, and afterwards
 *     the vnode's buffer object has no dirty and no in-flight buffers (on
 *     filesystems that use the buffer cache, such as UFS; trivially zero on
 *     others, which the detail text states with the filesystem name);
 *   - kern_fsync(fd, false) (fdatasync flavour) succeeds after an overwrite
 *     and the overwritten bytes read back;
 *   - errors: kern_fsync(-1), an out-of-range descriptor and the descriptor
 *     of the just-closed fixture all return exactly EBADF.
 *
 * Execution model.  VOP_FSYNC issues disk I/O that has no deadline and cannot
 * be interrupted by SIGKILL once started, so the whole case runs in an owned
 * native child (iface_isolation_run_retired).  The child cooperates with the
 * control plane at every stage through iface_case_checkpoint; a CLI SIGKILL,
 * explicit cancel or deadline stops the case at the next checkpoint, never
 * inside a VOP.  A kern_fsync that is already executing runs to completion;
 * the child then releases its resources, and the retire callback runs on the
 * supervisor only after the child has really been reaped.
 *
 * Ownership and cleanup, in reverse order of acquisition, all in the child:
 *   close(fd) <- unlink(name) <- name creation.
 * The name is unlinked immediately after creation, so the fixture is
 * anonymous and survives neither a dead CLI nor a killed child.  The retire
 * callback unlinks the pending name if the child never confirmed the unlink
 * and proves the name is absent, then clears the single static record.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/errno.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/bufobj.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/limits.h>
#include <sys/mount.h>
#include <sys/rwlock.h>
#include <sys/signalvar.h>
#include <sys/syscallsubr.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <machine/atomic.h>
#include "iface_internal.h"
#include "iface_isolation.h"
#include "iface_control.h"
#include "iface_fsync_case.h"

#define IFS_DIR		"/var/tmp"
#define IFS_PATH_MAX	96
#define IFS_CHUNK	1024
#define IFS_NCHUNKS	3
#define IFS_SIZE	(17 * IFS_CHUNK)	/* last chunk ends exactly here */
#define IFS_OVERLAY	32			/* bytes rewritten for fdatasync */
#define IFS_BAD_FD	0x7ffffff0

struct ifs_chunk {
	off_t		offset;
	unsigned int	seed;
};

/* Chunk 1 straddles the page boundary at 4096; holes between chunks stay 0. */
static const struct ifs_chunk ifs_chunks[IFS_NCHUNKS] = {
	{ 0, 0x35 }, { 3796, 0xa7 }, { 16 * IFS_CHUNK, 0x5c }
};

/* The only module state: the pending name, owned by the one running job.
 * state 0 = no name exists, 1 = name was created and its unlink is not yet
 * confirmed.  Written by the child, read by retire after the real reap.
 */
static struct {
	volatile u_int	state;
	char		path[IFS_PATH_MAX];
} ifs_fixture;

struct ifs_run {
	struct iface_context	*ctx;
	int			fd;		/* owned descriptor, -1 when closed */
	int			stop;		/* nonzero: cancelled by control plane */
	bool			broken;		/* a failed check: no further steps */
};

struct ifs_state {
	bool		valid;
	bool		regular;
	char		fstype[MFSNAMELEN];
	long		dirty;
	long		clean;
	long		output;
};

static const char *
ifs_tier(void)
{
#if __FreeBSD_version >= 1400000
	return ("14.4");
#elif __FreeBSD_version >= 1104000
	return ("11.4");
#else
	return ("11.0");
#endif
}

static bool
ifs_halted(const struct ifs_run *run)
{
	return (run->stop != 0 || run->broken);
}

static bool
ifs_checkpoint(struct ifs_run *run, unsigned int stage)
{
	int error;

	if (ifs_halted(run))
		return (true);
	error = iface_case_checkpoint(run->ctx, stage);
	if (error != 0) {
		run->stop = error;
		run->ctx->result->observed_errno = error;
		return (true);
	}
	return (false);
}

/* One check that an operation returned `expected`.  A signal-style failure
 * while the control plane has cancelled the case is a stop, not a defect.
 */
static bool
ifs_expect(struct ifs_run *run, int error, int expected, const char *message)
{
	struct iface_context *ctx = run->ctx;

	if (error == expected)
		return (iface_check(ctx, true, message));
	ctx->result->observed_errno = error;
	if ((error == EINTR || error == ERESTART || error == EWOULDBLOCK ||
	    error == ECANCELED) && iface_isolation_cancelled(ctx)) {
		run->stop = ECANCELED;
		return (false);
	}
	(void)iface_check(ctx, false, message);
	run->broken = true;
	return (false);
}

static bool
ifs_require(struct ifs_run *run, bool condition, const char *message)
{
	if (iface_check(run->ctx, condition, message))
		return (true);
	run->broken = true;
	return (false);
}

static int
ifs_unlink(struct thread *td, const char *path)
{
#if __FreeBSD_version >= 1400000
	return (kern_funlinkat(td, AT_FDCWD, path, FD_NONE, UIO_SYSSPACE, 0, 0));
#else
	return (kern_unlinkat(td, AT_FDCWD, __DECONST(char *, path),
	    UIO_SYSSPACE, 0));
#endif
}

/* Opens the name read-only; ENOENT is the proof that it is gone. */
static int
ifs_probe_name(struct iface_context *ctx, const char *path)
{
	int error;

	error = ctx->imports->kern_openat(ctx->td, AT_FDCWD, path, UIO_SYSSPACE,
	    O_RDONLY | O_NOFOLLOW, 0);
	if (error == 0)
		(void)ctx->imports->kern_close(ctx->td, (int)ctx->td->td_retval[0]);
	return (error);
}

/* ---- deterministic bytes ------------------------------------------------ */

static u_char
ifs_pattern(unsigned int seed, unsigned int index)
{
	return ((u_char)(((index * 167U + seed) ^ (index >> 3)) | 1U));
}

static void
ifs_fill(u_char *buffer, unsigned int chunk)
{
	unsigned int i;

	for (i = 0; i < IFS_CHUNK; i++)
		buffer[i] = ifs_pattern(ifs_chunks[chunk].seed, i);
}

/* Expected value of file byte `offset`: chunk pattern, zero in the holes. */
static u_char
ifs_byte(off_t offset, bool overlay)
{
	u_char value = 0;
	unsigned int i;

	for (i = 0; i < IFS_NCHUNKS; i++) {
		if (offset >= ifs_chunks[i].offset &&
		    offset < ifs_chunks[i].offset + IFS_CHUNK)
			value = ifs_pattern(ifs_chunks[i].seed,
			    (unsigned int)(offset - ifs_chunks[i].offset));
	}
	if (overlay && offset < IFS_OVERLAY)
		value ^= 0xa5;
	return (value);
}

/* ---- positional I/O through the native table ---------------------------- */

static int
ifs_io(struct iface_context *ctx, int fd, bool write, off_t offset,
    void *buffer, size_t length, size_t *moved)
{
	struct iovec iov;
	struct uio uio;
	int error;

	bzero(&iov, sizeof(iov));
	iov.iov_base = buffer;
	iov.iov_len = length;
	bzero(&uio, sizeof(uio));
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = offset;
	uio.uio_resid = length;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = write ? UIO_WRITE : UIO_READ;
	uio.uio_td = ctx->td;
	if (write)
		error = ctx->imports->kern_pwritev(ctx->td, fd, &uio, offset);
	else
		error = ctx->imports->kern_preadv(ctx->td, fd, &uio, offset);
	*moved = length - (size_t)uio.uio_resid;
	return (error);
}

static bool
ifs_write_chunk(struct ifs_run *run, off_t offset, u_char *buffer, size_t length,
    const char *message)
{
	size_t moved;
	int error;

	error = ifs_io(run->ctx, run->fd, true, offset, buffer, length, &moved);
	if (!ifs_expect(run, error, 0, message))
		return (false);
	return (ifs_require(run, moved == length,
	    "pwritev wrote the whole fixture chunk"));
}

/* Whole-file read-back: every byte, including zero holes, and exact EOF. */
static bool
ifs_verify(struct ifs_run *run, bool overlay, const char *message)
{
	u_char buffer[IFS_CHUNK];
	size_t moved;
	off_t offset;
	unsigned int j;
	bool same = true;
	int error;

	if (ifs_halted(run))
		return (false);
	for (offset = 0; offset < IFS_SIZE && same; offset += IFS_CHUNK) {
		memset(buffer, 0xee, sizeof(buffer));
		error = ifs_io(run->ctx, run->fd, false, offset, buffer,
		    sizeof(buffer), &moved);
		if (!ifs_expect(run, error, 0, "preadv fixture chunk"))
			return (false);
		same = moved == sizeof(buffer);
		for (j = 0; same && j < IFS_CHUNK; j++)
			same = buffer[j] == ifs_byte(offset + j, overlay);
	}
	if (!ifs_require(run, same, message))
		return (false);
	buffer[0] = 0xee;
	error = ifs_io(run->ctx, run->fd, false, IFS_SIZE, buffer, 1, &moved);
	if (!ifs_expect(run, error, 0, "preadv at end of fixture"))
		return (false);
	return (ifs_require(run, moved == 0 && buffer[0] == 0xee,
	    "fixture has no bytes beyond its written extent"));
}

/* ---- vnode evidence ----------------------------------------------------- */

static bool
ifs_state(struct ifs_run *run, struct ifs_state *state)
{
	struct iface_context *ctx = run->ctx;
	struct file *fp = NULL;
	struct vnode *vp;
	struct bufobj *bo;
	void *held = NULL;
	int error;

	bzero(state, sizeof(*state));
	error = ctx->imports->fget(ctx->td, run->fd, NULL, &held);
	if (!ifs_expect(run, error, 0, "fget holds the live fixture descriptor"))
		return (false);
	fp = held;
	vp = fp->f_type == DTYPE_VNODE ? fp->f_vnode : NULL;
	if (ifs_require(run, vp != NULL, "fixture descriptor is a vnode file") &&
	    ifs_require(run, vp->v_type == VREG, "fixture vnode is regular")) {
		state->regular = true;
		if (vp->v_mount != NULL)
			strlcpy(state->fstype, vp->v_mount->mnt_stat.f_fstypename,
			    sizeof(state->fstype));
		bo = &vp->v_bufobj;
		BO_LOCK(bo);
		state->dirty = (long)bo->bo_dirty.bv_cnt;
		state->clean = (long)bo->bo_clean.bv_cnt;
		state->output = (long)bo->bo_numoutput;
		BO_UNLOCK(bo);
		state->valid = true;
	}
	error = (ctx->imports->fdrop)(fp, ctx->td);
	ifs_expect(run, error, 0, "drop the fixture file hold");
	return (state->valid);
}

/* ---- cleanup ------------------------------------------------------------ */

/* Child-side reverse cleanup: descriptor first, then any unconfirmed name. */
static void
ifs_release(struct ifs_run *run)
{
	struct iface_context *ctx = run->ctx;
	int error;

	if (run->fd >= 0) {
		error = ctx->imports->kern_close(ctx->td, run->fd);
		run->fd = -1;
		if (!iface_check(ctx, error == 0, "close owned fixture descriptor"))
			ctx->result->observed_errno = error;
	}
	if (atomic_load_acq_int(&ifs_fixture.state) != 0) {
		error = ifs_unlink(ctx->td, ifs_fixture.path);
		if (error == 0 || error == ENOENT)
			atomic_store_rel_int(&ifs_fixture.state, 0);
		else if (!iface_check(ctx, false, "unlink owned fixture name"))
			ctx->result->observed_errno = error;
	}
}

static void
ifs_finish(struct ifs_run *run, const struct ifs_state *before,
    const struct ifs_state *after)
{
	struct iface_context *ctx = run->ctx;

	(void)iface_case_checkpoint(ctx, IFACE_CASE_FINISH);
	iface_check(ctx, run->stop == 0,
	    "case cancelled by the control plane before completion");
	if (ctx->result->detail[0] != '\0')
		return;
	snprintf(ctx->result->detail, sizeof(ctx->result->detail),
	    "%s %s native kern_fsync(full) fs=%s vnode=VREG size=%d dirty=%ld>%ld "
	    "output=%ld>%ld clean=%ld>%ld ebadf=3 fixture=anon-unlinked",
	    ifs_tier(), strncmp(ctx->result->id, "loader.", 7) == 0 ?
	    "loader" : "kimports", after->fstype, IFS_SIZE, before->dirty,
	    after->dirty, before->output, after->output, before->clean,
	    after->clean);
}

/* ---- the child ---------------------------------------------------------- */

static int
ifs_child(struct iface_context *ctx)
{
	struct ifs_state before, after;
	struct ifs_run run;
	u_char buffer[IFS_CHUNK];
	unsigned int i;
	int closed_fd, error;

	bzero(&run, sizeof(run));
	bzero(&before, sizeof(before));
	bzero(&after, sizeof(after));
	run.ctx = ctx;
	run.fd = -1;
	if (ifs_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;

	/* Acquire: exclusive creation of an unguessable name, then unlink it. */
	if (ifs_fixture.state != 0) {
		/* A previous job's retire did not run: never reuse its record. */
		(void)ifs_require(&run, false,
		    "previous fsync fixture record was not retired");
		goto out;
	}
	snprintf(ifs_fixture.path, sizeof(ifs_fixture.path),
	    IFS_DIR "/.lkl-ifacetest-fsync.%jx.%d.%08x",
	    (uintmax_t)ctx->result->token, (int)curproc->p_pid, arc4random());
	error = ctx->imports->kern_openat(ctx->td, AT_FDCWD, ifs_fixture.path,
	    UIO_SYSSPACE, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (!ifs_expect(&run, error, 0, "create exclusive disposable fixture file"))
		goto out;
	run.fd = (int)ctx->td->td_retval[0];
	atomic_store_rel_int(&ifs_fixture.state, 1);
	error = ifs_unlink(ctx->td, ifs_fixture.path);
	if (!ifs_expect(&run, error, 0, "unlink fixture name; file stays open"))
		goto out;
	atomic_store_rel_int(&ifs_fixture.state, 0);
	error = ifs_probe_name(ctx, ifs_fixture.path);
	if (!ifs_expect(&run, error, ENOENT, "unlinked fixture name is gone"))
		goto out;

	/* Nontrivial bytes: three chunks with holes between them. */
	for (i = 0; i < IFS_NCHUNKS; i++) {
		ifs_fill(buffer, i);
		if (!ifs_write_chunk(&run, ifs_chunks[i].offset, buffer,
		    IFS_CHUNK, "pwritev fixture chunk"))
			goto out;
	}
	if (!ifs_verify(&run, false, "fixture bytes and holes read back before fsync"))
		goto out;
	if (!ifs_state(&run, &before))
		goto out;

	/* Fixture and bytes acquired: gate, then the real operation. */
	if (ifs_checkpoint(&run, IFACE_CASE_FIXTURE))
		goto out;
	if (ifs_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Positive: native kern_fsync(fullsync = true) -> VOP_FSYNC(MNT_WAIT). */
	error = ctx->imports->kern_fsync(ctx->td, run.fd, true);
	if (!ifs_expect(&run, error, 0, "kern_fsync(full) on the live fixture"))
		goto out;
	if (!ifs_state(&run, &after))
		goto out;
	ifs_require(&run, after.dirty == 0 && after.output == 0,
	    "fixture vnode has no dirty or in-flight buffers after fsync");
	if (!ifs_verify(&run, false, "fixture bytes and holes intact after fsync"))
		goto out;

	/* Positive, fdatasync flavour, after a real overwrite. */
	for (i = 0; i < IFS_OVERLAY; i++)
		buffer[i] = ifs_byte(i, true);
	if (!ifs_write_chunk(&run, 0, buffer, IFS_OVERLAY,
	    "pwritev fixture overwrite"))
		goto out;
	error = ctx->imports->kern_fsync(ctx->td, run.fd, false);
	if (!ifs_expect(&run, error, 0, "kern_fsync(data) on the live fixture"))
		goto out;
	if (!ifs_verify(&run, true, "overwritten bytes intact after data sync"))
		goto out;

	/* Errors: invalid, out-of-range and just-closed descriptors. */
	error = ctx->imports->kern_fsync(ctx->td, -1, true);
	ifs_expect(&run, error, EBADF, "kern_fsync(-1) is EBADF");
	error = ctx->imports->kern_fsync(ctx->td, IFS_BAD_FD, true);
	ifs_expect(&run, error, EBADF, "kern_fsync(out-of-range fd) is EBADF");
	if (ifs_halted(&run))
		goto out;
	error = ctx->imports->kern_close(ctx->td, run.fd);
	if (!ifs_expect(&run, error, 0, "close the fixture descriptor"))
		goto out;
	closed_fd = run.fd;
	run.fd = -1;
	error = ctx->imports->kern_fsync(ctx->td, closed_fd, true);
	ifs_expect(&run, error, EBADF, "kern_fsync(closed fixture fd) is EBADF");
out:
	ifs_release(&run);
	ifs_finish(&run, &before, &after);
	return (0);
}

/* Supervisor side, after the child has been reaped.  The name must already be
 * gone; if the child never confirmed that, remove it now and say so.
 */
static int
ifs_retire(struct iface_context *ctx)
{
	char path[IFS_PATH_MAX];
	int error;

	if (atomic_load_acq_int(&ifs_fixture.state) == 0)
		return (0);
	strlcpy(path, ifs_fixture.path, sizeof(path));
	iface_check(ctx, false,
	    "fsync fixture name was still pending when its child was reaped");
	error = ifs_unlink(ctx->td, path);
	if (error != 0 && error != ENOENT) {
		/* Keep the record: it names what still owns the filesystem. */
		ctx->result->observed_errno = error;
		return (error);
	}
	error = ifs_probe_name(ctx, path);
	iface_check(ctx, error == ENOENT,
	    "fsync fixture name absent after supervisor cleanup");
	atomic_store_rel_int(&ifs_fixture.state, 0);
	return (0);
}

int
iface_fsync_case_run(const char *id, struct iface_context *ctx)
{
	if (strcmp(id, "kimports.kern_fsync") != 0 &&
	    strcmp(id, "loader.kern_fsync") != 0)
		return (ENOENT);
	return (iface_isolation_run_retired(ctx, ifs_child, ifs_retire));
}
