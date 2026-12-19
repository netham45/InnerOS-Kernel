/* ps5_hostfs.h - the PS5 backend of the host file tree and of host programs (ps5_hostfs.c). */
#ifndef PS5_HOSTFS_H
#define PS5_HOSTFS_H

#include "ps5_abi.h"
#include "lkl_host_fs.h"
#include "lkl_host_exec.h"

/* Read the Sony entries (ps5.func.hostfs_*, loader.NDINIT, ...) out of the bound firmware table; called by ps5_tables_build before INIT. */
void ps5_hostfs_bind(const struct ps5_bases *b);

extern const struct lkl_host_fs_ops lkl_ps5_host_fs_ops;
extern const struct lkl_host_exec_ops lkl_ps5_host_exec_ops;

#endif
