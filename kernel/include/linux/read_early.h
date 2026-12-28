/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_READ_EARLY_H
#define _LINUX_READ_EARLY_H

#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/sizes.h>

struct inode;
struct iov_iter;
struct kiocb;
struct vm_fault;

/* InnerOS: big reads of a file return before the disk has answered (mm/read_early.c). */
#define READ_EARLY_MIN SZ_64K

#ifdef CONFIG_MIGRATION
ssize_t read_early(struct kiocb *iocb, struct iov_iter *iter);
bool read_early_fault_wait(struct vm_fault *vmf);
void read_early_drain(struct inode *inode);

static inline void read_early_done(void)
{
	current->big_read_end = ktime_get_ns();
}
#else
static inline ssize_t read_early(struct kiocb *iocb, struct iov_iter *iter)
{
	return 0;
}

static inline bool read_early_fault_wait(struct vm_fault *vmf)
{
	return false;
}

static inline void read_early_drain(struct inode *inode)
{
}

static inline void read_early_done(void)
{
}
#endif

#endif
