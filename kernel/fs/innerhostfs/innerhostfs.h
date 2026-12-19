/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _INNERHOSTFS_H
#define _INNERHOSTFS_H

#include <linux/fs.h>
#include <linux/types.h>

#define INNERHOSTFS_SUPER_MAGIC 0x494e4846	/* "INHF" */

/* The host path of a file of an innerhostfs mount (binfmt_host).  @buf is PATH_MAX (a __getname() buffer); returns @buf, or NULL when the file is not on innerhostfs. */
char *innerhostfs_host_path(struct file *file, char *buf);

#endif
