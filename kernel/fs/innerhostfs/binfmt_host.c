// SPDX-License-Identifier: GPL-2.0
/*
 * binfmt_host - run the host's own programs (docs/HOST_FS.md "Host programs").
 *
 * A built-in handler registered ahead of the others, so userspace registers nothing.  It takes a file only when
 *   - the file is on innerhostfs (its host path is then known),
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
#include <linux/vmalloc.h>
#include <asm/hostfs.h>
#include "innerhostfs.h"

#define HOSTX_ARGS_MAX	(256 * 1024)
#define HOSTX_OUT_BUF	4096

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

static int hostx_load_binary(struct linux_binprm *bprm)
{
	struct lkl_host_exec_request r = { };
	struct hostx *hx;
	char *path, *buf = NULL;
	size_t args_len = 0, env_len = 0;
	int err;

	if (!hostx_on_innerhostfs(bprm->file) || memcmp(bprm->buf, ELFMAG, SELFMAG))
		return -ENOEXEC;
	r.buffer = bprm->buf;
	r.length = 64;
	err = lkl_host_exec_call(LKL_HOST_EXEC_PROBE, &r);
	if (err || !r.result)
		return -ENOEXEC;			/* not the host's kind: the next handler decides */

	path = __getname();
	if (!path)
		return -ENOMEM;
	if (!innerhostfs_host_path(bprm->file, path)) {
		__putname(path);
		return -ENOEXEC;
	}
	err = hostx_collect(bprm, &buf, &args_len, &env_len);
	if (err)
		goto out_path;
	hx = kzalloc(sizeof(*hx), GFP_KERNEL);
	if (!hx) {
		err = -ENOMEM;
		goto out_buf;
	}
	r = (struct lkl_host_exec_request){
		.path = path,
		.args = buf, .args_len = args_len, .argc = bprm->argc,
		.env = buf + args_len, .env_len = env_len, .envc = bprm->envc,
	};
	err = lkl_host_exec_call(LKL_HOST_EXEC_START, &r);	/* before the point of no return: a refusal leaves the caller's image intact */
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
	kvfree(buf);
	__putname(path);
	return 0;

out_hx:
	kfree(hx);
out_buf:
	kvfree(buf);
out_path:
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
