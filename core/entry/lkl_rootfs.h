/*
 * lkl_rootfs.h - BOOT's root filesystem step (plan K2; KERNEL_LKL_KPI.md "Root filesystem").
 */
#ifndef LKL_ROOTFS_H
#define LKL_ROOTFS_H

#include "lkl_core_abi.h"

struct lkl_rootfs_mount {
    lkl_u32 disk;                       /* index into the BOOT disks */
    lkl_u32 part;                       /* partition number of the disk, 0 = the whole disk (/dev/vdXN) */
    lkl_u32 flags;                      /* LKL_BOOT_MOUNT_F_* (RO is already merged from the disk; no partition bits) */
    char fstype[16];
    char path[128];                     /* absolute, inside the new root (root mounts: unused) */
    char options[LKL_BOOT_ROOT_OPTS_MAX]; /* mount data, "" = none */
};
struct lkl_rootfs_xmount {              /* LKL_BOOT_XMOUNT_*: a mount by source string */
    lkl_u32 disk, part, flags;          /* flags: LKL_BOOT_XMOUNT_F_* without the partition bits */
    char source[160];
    char fstype[16];
    char path[128];                     /* absolute in the pre-switch namespace */
    char options[LKL_BOOT_ROOT_OPTS_MAX];
};
struct lkl_rootfs_cfg {
    lkl_u32 mount_root;
    lkl_u32 grow_root;
    lkl_u32 swap_last_page[LKL_BOOT_MAX_DISKS]; /* zero for disks not designated as swap */
    struct lkl_rootfs_mount root;
    lkl_u32 nxmounts;
    struct lkl_rootfs_xmount xmounts[LKL_BOOT_MAX_XMOUNTS];
    char newroot[128];                  /* the directory moved onto / ("" = /root) */
    lkl_u32 early;                      /* LKL_BOOT_F_EARLY_MOUNTS */
    lkl_u32 nmounts;
    struct lkl_rootfs_mount mounts[LKL_BOOT_MAX_MOUNTS];
    long error_linux;                   /* out: the failing Linux errno (negative) */
    const char *error_step;             /* out: what failed */
};

#define LKL_SWAP_PAGE_BYTES 4096u
int lkl_core_swap_error(lkl_u32 disk, const char *step, unsigned error);

/* Runs on a guarded big stack (lkl_core_guarded body): makes disks[root] the Linux root and mounts the extras.
 * Returns 0 or a FreeBSD errno (LKL_EIO or the Linux errno <= 34 for a failed Linux call). */
int lkl_core_rootfs_body(void *cfg);

#endif
