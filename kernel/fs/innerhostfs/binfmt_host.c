// SPDX-License-Identifier: GPL-2.0
/*
 * binfmt_host - run the host's own programs (docs/HOST_FS.md "Host programs").
 *
 * A built-in handler registered ahead of the others, so userspace registers nothing.  It takes a file only when
 *   - the caller's effective uid is 0 in the initial user namespace (the host program runs with the host's privileges),
 *   - the file is on innerhostfs (its host path is known) or the backend takes the program's bytes,
 *   - it starts with an ELF header, and
 *   - the host backend recognises that header as one of the host's own programs (the PS5: ET_SCE_* / Sony's OS/ABI; FreeBSD: native FreeBSD ELFs).
 * Anything else is -ENOEXEC and the next handler (binfmt_elf) takes it: a Linux program that happens to live on the host's tree still runs as a Linux program.
 *
 * Instead of mapping the file the handler sends its host path, argv and envp to the core (host op `host_exec`), which has the backend start it.  The task that called
 * execve then commits the exec (new mm, comm, credentials: it is a new image in every way a Linux process can observe) and becomes the stand-in: when it returns to
 * user mode a task work runs instead, which relays the program's output to the task's stdout / stderr, waits for it to end and exits with its status.  No user
 * instruction of the new image ever runs.  Killing the stand-in kills the host program.  A failed start fails execve with the error (EBUSY when another loader family
 * is already active this boot).  Input is not relayed: the host program reads nothing.
 */
#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/elf.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/task_work.h>
#include <linux/user_namespace.h>
#include <linux/vmalloc.h>
#include <asm/hostfs.h>
#include "innerhostfs.h"
#include "hostx_elfscan.h"

#define HOSTX_ARGS_MAX	(256 * 1024)
#define HOSTX_OUT_BUF	4096
#define HOSTX_IMAGE_MAX	(32UL << 20)	/* the largest guest-held program handed to the host */
#define HOSTX_START_STALL_MS	30000	/* a host loader that takes nothing for this long is not going to */

struct hostx {
	struct callback_head work;
	u64 handle;
};

static bool hostx_on_innerhostfs(struct file *file)
{
	return file->f_path.dentry->d_sb->s_magic == INNERHOSTFS_SUPER_MAGIC;
}

/* Relay @len bytes to the stand-in's own descriptor @fd (1 stdout, 2 stderr).  Errors are dropped: a closed descriptor is the program's problem, not ours. */
static void hostx_relay(unsigned int fd, const char *buf, size_t len)
{
	struct fd f = fdget_pos(fd);

	if (!fd_file(f))
		return;
	while (len && !fatal_signal_pending(current)) {
		struct file *file = fd_file(f);
		loff_t pos = file->f_pos;
		ssize_t n = kernel_write(file, buf, len, (file->f_mode & FMODE_STREAM) ? NULL : &pos);

		if (n <= 0)
			break;
		if (!(file->f_mode & FMODE_STREAM))
			file->f_pos = pos;
		buf += n;
		len -= n;
	}
	fdput_pos(f);
}

/* The stand-in's life: relay, wait, exit with the program's status. */
static void hostx_work(struct callback_head *cb)
{
	struct hostx *hx = container_of(cb, struct hostx, work);
	char *buf = kmalloc(HOSTX_OUT_BUF, GFP_KERNEL);
	unsigned int idle_ms = 1;
	int status = 127 << 8;

	if (!buf)
		goto out;
	for (;;) {
		struct lkl_host_exec_request r = { .handle = hx->handle, .buffer = buf, .length = HOSTX_OUT_BUF };
		int err;

		if (fatal_signal_pending(current)) {
			status = -1;
			break;
		}
		err = lkl_host_exec_call(LKL_HOST_EXEC_POLL, &r);
		if (err) {
			pr_warn("binfmt_host: poll failed: %d\n", err);
			break;
		}
		if (r.length) {
			hostx_relay(r.stream == 2 ? 2 : 1, buf, r.length);
			idle_ms = 1;
			continue;
		}
		if (r.state == LKL_HOST_EXEC_ST_EXITED) {
			status = r.status;
			break;
		}
		/* Nothing yet: sleep without the host (a blocking host wait would hold a guest CPU) and killable, so SIGKILL / SIGINT end both of us. */
		schedule_timeout_killable(msecs_to_jiffies(idle_ms));
		if (idle_ms < 20)
			idle_ms *= 2;
	}
out:
	kfree(buf);
	{
		struct lkl_host_exec_request c = { .handle = hx->handle };

		(void)lkl_host_exec_call(LKL_HOST_EXEC_CLOSE, &c);	/* kills the program when we were killed first, frees the handle either way */
	}
	kfree(hx);
	if (status >= 0)
		do_group_exit(status);
	/* killed: the pending fatal signal ends the task as the work returns */
}

/* argv and envp as the exec path left them on the new image's stack: argc strings, envc strings, then the filename.  One buffer, NUL separated. */
static int hostx_collect(struct linux_binprm *bprm, char **bufp, size_t *args_len, size_t *env_len)
{
	unsigned long top = bprm->vma->vm_end - sizeof(void *);
	size_t total, off = 0;
	char *buf;
	int i;

	if (bprm->p >= top || top - bprm->p > HOSTX_ARGS_MAX)
		return -E2BIG;
	total = top - bprm->p;
	buf = kvmalloc(total + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (access_remote_vm(bprm->mm, bprm->p, buf, total, FOLL_FORCE) != total) {
		kvfree(buf);
		return -EFAULT;
	}
	buf[total] = 0;
	for (i = 0; i < bprm->argc + bprm->envc; i++) {
		size_t n = strnlen(buf + off, total - off);

		if (off + n >= total) {
			kvfree(buf);
			return -EFAULT;
		}
		off += n + 1;
		if (i == bprm->argc - 1)
			*args_len = off;
	}
	*env_len = off - *args_len;
	*bufp = buf;
	return 0;
}

/* The host's capabilities, asked once per boot (they do not change). */
static int hostx_caps(void)
{
	static int caps = -1;
	int c = READ_ONCE(caps);

	if (c < 0) {
		struct lkl_host_exec_request q = { };

		c = lkl_host_exec_call(LKL_HOST_EXEC_QUERY, &q) ? 0 : q.result;
		WRITE_ONCE(caps, c);
	}
	return c;
}

static int hostx_read_at(void *ctx, u64 off, void *buf, u32 len)
{
	loff_t pos = off;

	return kernel_read(ctx, buf, len, &pos) == (ssize_t)len ? 0 : -EIO;
}

/* The backend's judgements, asked through the host op. */
static int hostx_judge_probe(void *ctx, const u8 *hdr, u32 len)
{
	struct lkl_host_exec_request r = { .buffer = (void *)hdr, .length = len };

	return !lkl_host_exec_call(LKL_HOST_EXEC_PROBE, &r) && r.result;
}

static int hostx_judge_probe_dyn(void *ctx, const u8 *hdr, u32 len, const char *needed, u32 needed_len)
{
	struct lkl_host_exec_request r = { .buffer = (void *)hdr, .length = len, .needed = needed, .needed_len = needed_len };

	return !lkl_host_exec_call(LKL_HOST_EXEC_PROBE_DYN, &r) && r.result;
}

/*
 * Is this ELF one of the host's own programs?  1 yes, 0 no (the next handler runs it), < 0 error; the rules are hostx_decide's (hostx_elfscan.h): the header judgement
 * (FreeBSD OSABI, Sony's ET_SCE_* types) and, for a backend that takes program bytes (LKL_HOST_EXEC_CAP_IMAGE: the PS5), the dynamic-section judgement that recognises a
 * ps5-payload-sdk payload (System V ET_DYN, no PT_INTERP, Sony `*.sprx` DT_NEEDED modules) and never a Linux program.
 */
static int hostx_recognise(struct linux_binprm *bprm)
{
	static const struct hostx_judge judge = { .probe = hostx_judge_probe, .probe_dyn = hostx_judge_probe_dyn };
	struct file *file = bprm->file;
	struct hostx_elfinfo *info = NULL;
	loff_t size = i_size_read(file_inode(file));
	int ret;

	if ((hostx_caps() & LKL_HOST_EXEC_CAP_IMAGE) && S_ISREG(file_inode(file)->i_mode) && size >= HOSTX_EHDR_SIZE) {
		info = kmalloc(sizeof(*info), GFP_KERNEL);
		if (!info)
			return -ENOMEM;
	}
	ret = hostx_decide(hostx_read_at, file, size, (const u8 *)bprm->buf, &judge, info);
	kfree(info);
	return ret;
}

/* The whole file, for a host that cannot see it (it is on the guest's own disk).  *@imagep is vmalloc'ed. */
static int hostx_read_image(struct file *file, void **imagep, size_t *lenp)
{
	loff_t size = i_size_read(file_inode(file));
	size_t done = 0;
	void *image;

	if (size > HOSTX_IMAGE_MAX)
		return -E2BIG;
	image = vmalloc(size);
	if (!image)
		return -ENOMEM;
	while (done < size) {
		loff_t pos = done;
		ssize_t n = kernel_read(file, image + done, min_t(size_t, size - done, 1UL << 20), &pos);

		if (n <= 0) {
			vfree(image);
			return n < 0 ? n : -EIO;
		}
		done += n;
	}
	*imagep = image;
	*lenp = size;
	return 0;
}

/*
 * START, which the host may answer with -EINPROGRESS while its loader is not taking the program: wait here rather than in the host, so kill -9 works, and give up
 * when nothing moves.  A start that is given up is closed.
 */
static int hostx_start(struct lkl_host_exec_request *r)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(HOSTX_START_STALL_MS);
	unsigned int sent = 0, ms = 1;
	int err;

	while ((err = lkl_host_exec_call(LKL_HOST_EXEC_START, r)) == -EINPROGRESS) {
		if (r->result != sent) {
			sent = r->result;
			deadline = jiffies + msecs_to_jiffies(HOSTX_START_STALL_MS);
			ms = 1;
		}
		if (fatal_signal_pending(current) || time_after(jiffies, deadline)) {
			struct lkl_host_exec_request c = { .handle = r->handle };

			err = fatal_signal_pending(current) ? -EINTR : -ETIMEDOUT;
			(void)lkl_host_exec_call(LKL_HOST_EXEC_CLOSE, &c);
			break;
		}
		schedule_timeout_killable(msecs_to_jiffies(ms));
		if (ms < 20)
			ms *= 2;
	}
	return err;
}

static int hostx_load_binary(struct linux_binprm *bprm)
{
	struct lkl_host_exec_request r = { };
	struct hostx *hx;
	char *path = NULL, *buf = NULL;
	void *image = NULL;
	size_t args_len = 0, env_len = 0, image_len = 0;
	int err;

	if (memcmp(bprm->buf, ELFMAG, SELFMAG))
		return -ENOEXEC;
	/* The caller, not bprm->cred: a set-uid bit on the file grants nothing on the host. */
	if (current_user_ns() != &init_user_ns || !uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -ENOEXEC;
	err = hostx_recognise(bprm);
	if (err <= 0)
		return err ? err : -ENOEXEC;		/* not the host's kind: the next handler decides */
	if (hostx_on_innerhostfs(bprm->file)) {
		path = __getname();
		if (!path)
			return -ENOMEM;
		if (!innerhostfs_host_path(bprm->file, path)) {
			__putname(path);
			return -ENOEXEC;
		}
	} else {
		/* Not on the host's tree: only a backend that can take the program's bytes can run it. */
		if (!(hostx_caps() & LKL_HOST_EXEC_CAP_IMAGE))
			return -ENOEXEC;
		err = hostx_read_image(bprm->file, &image, &image_len);
		if (err)
			return err;
	}
	err = hostx_collect(bprm, &buf, &args_len, &env_len);
	if (err)
		goto out;
	hx = kzalloc(sizeof(*hx), GFP_KERNEL);
	if (!hx) {
		err = -ENOMEM;
		goto out;
	}
	r = (struct lkl_host_exec_request){
		.path = path,
		.image = image, .image_len = image_len,
		.args = buf, .args_len = args_len, .argc = bprm->argc,
		.env = buf + args_len, .env_len = env_len, .envc = bprm->envc,
	};
	err = hostx_start(&r);				/* before the point of no return: a refusal leaves the caller's image intact */
	vfree(image);					/* the backend has sent or copied what it needs */
	image = NULL;
	if (err)
		goto out_hx;
	hx->handle = r.handle;

	err = begin_new_exec(bprm);
	if (err) {
		struct lkl_host_exec_request c = { .handle = hx->handle };

		(void)lkl_host_exec_call(LKL_HOST_EXEC_CLOSE, &c);
		goto out_hx;
	}
	setup_new_exec(bprm);
	finalize_exec(bprm);
	/* The image has nothing to run: the first thing this task does on its way back to user mode is the stand-in's work. */
	init_task_work(&hx->work, hostx_work);
	if (task_work_add(current, &hx->work, TWA_RESUME)) {
		struct lkl_host_exec_request c = { .handle = hx->handle };

		(void)lkl_host_exec_call(LKL_HOST_EXEC_CLOSE, &c);
		kfree(hx);
		force_sig(SIGKILL);
	}
	err = 0;
	goto out;

out_hx:
	kfree(hx);
out:
	vfree(image);
	kvfree(buf);
	if (path)
		__putname(path);
	return err;
}

static struct linux_binfmt hostx_format = {
	.module		= THIS_MODULE,
	.load_binary	= hostx_load_binary,
};

static int __init hostx_init(void)
{
	__register_binfmt(&hostx_format, 1);		/* ahead of binfmt_elf and binfmt_misc */
	return 0;
}
device_initcall(hostx_init);
