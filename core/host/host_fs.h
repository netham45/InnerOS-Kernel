/* host_fs.h - core-internal entry points of host_fs.c (docs/HOST_FS.md). */
#ifndef LKL_HOST_FS_INTERNAL_H
#define LKL_HOST_FS_INTERNAL_H

#include "lkl_host_backend.h"
#include "uapi/asm/host_ops.h"

/* The guest's doors (lkl_host_operations.host_fs / host_exec): KERNEL pointers; 0 or a negative LINUX errno. */
int lkl_host_fs_op(void *opaque, int operation, struct lkl_host_fs_request *request);
int lkl_host_exec_op(void *opaque, int operation, struct lkl_host_exec_request *request);

/* Control ops 0x180-0x1ff (route() in core/entry/ctl.c).  Returns 0 or a positive FreeBSD errno. */
int lkl_hostfs_ctl(unsigned op, void *arg, unsigned cf, lkl_host_copy_fn copy_in, lkl_host_copy_fn copy_out);

/* BOOT: install host_fs / host_exec into lkl_core_host_ops. */
void lkl_hostfs_install(void);

#endif
