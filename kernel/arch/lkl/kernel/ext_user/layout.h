/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_EXT_USER_LAYOUT_H
#define _LKL_EXT_USER_LAYOUT_H

#include <linux/build_bug.h>
#include <linux/eventpoll.h>
#include <linux/signal_types.h>
#include <asm/stat.h>
#include <asm/msgbuf.h>
#include <asm/shmbuf.h>
#include <asm/sembuf.h>

/*
 * Pinned v6.12 ABI audit (source revision d0f76a77e8c2):
 *
 * - stat differs.  x86-64 orders st_nlink before mode/uid/gid and is 144
 *   bytes (arch/x86/include/uapi/asm/stat.h:83-104); asm-generic is 128
 *   bytes and puts mode/nlink before uid/gid
 *   (include/uapi/asm-generic/stat.h:24-45).  asm/lkl UAPI supplies x86.
 * - epoll_event differs only in packing: x86-64 is 12 bytes while the
 *   asm-generic/native-aligned form is 16
 *   (include/uapi/linux/eventpoll.h:75-86).  CONFIG_LKL_EXT_USER selects
 *   x86 packing in that definition.
 * - sigaction requires sa_restorer between flags and mask
 *   (arch/x86/include/uapi/asm/signal.h:93-98).  asm-generic includes that
 *   member exactly when SA_RESTORER is defined
 *   (include/uapi/asm-generic/signal.h:70-82); asm/lkl signal.h defines it.
 * - ipc64_perm is asm-generic on x86-64 and identical (x86 has no override;
 *   include/uapi/asm-generic/ipcbuf.h:22-35).
 * - msqid64_ds and shmid64_ds use asm-generic unchanged on x86-64; the x86
 *   overrides are x32-only (arch/x86/include/uapi/asm/{msgbuf,shmbuf}.h:
 *   5-17).  Their 64-bit asm-generic layouts are therefore identical.
 * - semid64_ds differs: x86-64 retains an unused word after each time field
 *   and is 104 bytes (arch/x86/include/uapi/asm/sembuf.h:18-34), versus the
 *   88-byte asm-generic form
 *   (include/uapi/asm-generic/sembuf.h:29-43).  asm/lkl UAPI supplies x86.
 * - x86 rt_sigframe/ucontext/sigcontext/XSAVE have no asm-generic equivalent
 *   layout usable by LKL.  ext_user/signal.c defines and checks the complete
 *   x86-64 frame from arch/x86/include/uapi/asm/{ucontext,sigcontext}.h and
 *   arch/x86/kernel/signal_64.c plus arch/x86/kernel/fpu/signal.c.
 *
 * No other structure named by a common/64 syscall-table entry differs after
 * this audit: fixed-width Linux UAPI objects (timespec/timeval/rusage/statx,
 * socket, poll, io_uring, BPF and mount APIs) are shared linux/uapi layouts;
 * ioctl payloads remain command-specific and are not syscall argument
 * structures.
 */
static inline void lkl_ext_user_check_uapi_layouts(void)
{
	BUILD_BUG_ON(sizeof(struct stat) != 144);
	BUILD_BUG_ON(sizeof(struct epoll_event) != 12);
	BUILD_BUG_ON(sizeof(struct sigaction) != 32);
	BUILD_BUG_ON(sizeof(struct ipc64_perm) != 48);
	BUILD_BUG_ON(sizeof(struct msqid64_ds) != 120);
	BUILD_BUG_ON(sizeof(struct semid64_ds) != 104);
	BUILD_BUG_ON(sizeof(struct shmid64_ds) != 112);
}

#endif /* _LKL_EXT_USER_LAYOUT_H */
