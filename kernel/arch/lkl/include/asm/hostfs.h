/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The guest's door to the host file tree and host programs (kernel/arch/lkl/kernel/hostfs.c): the callers are fs/innerhostfs and fs/binfmt_host.c.
 * The calls return 0 or a negative Linux errno.  They sleep (the host call may), so only process context may call.
 */
#ifndef _ASM_LKL_HOSTFS_H
#define _ASM_LKL_HOSTFS_H

#include <uapi/asm/host_ops.h>

/* -ENODEV when the core has no host view at all. */
int lkl_host_fs_call(int operation, struct lkl_host_fs_request *request);
int lkl_host_exec_call(int operation, struct lkl_host_exec_request *request);

#endif
