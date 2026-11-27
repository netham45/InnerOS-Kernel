#ifndef FREEBSD_LKL_PHYSICAL_BACKING_H
#define FREEBSD_LKL_PHYSICAL_BACKING_H

/* POSIX LKL host backend, CONFIG_MMU only.  The returned owned native FD is
 * CLOEXEC and >= 5; size is the physical heap capacity in bytes.  Failure is
 * -1 with native errno.  Never place this capability in a Linux descriptor
 * table or map an offset without a live canonical LKL page lease. */
int lkl_posix_shmem_dup(unsigned long *size);

#endif
