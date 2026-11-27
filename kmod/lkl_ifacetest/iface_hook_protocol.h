#ifndef LKL_IFACETEST_HOOK_PROTOCOL_H
#define LKL_IFACETEST_HOOK_PROTOCOL_H

#include "iface_protocol.h"

#define IFACE_HOOK_VERSION 1U

/* Only the ARM owner in its private vector may use these commands. PARK is
 * issued by exactly one additional pthread, RETIRE by the original ARM thread.
 * Neither creates a new RUN/control record. The token is the kernel-issued ARM
 * token, not evidence supplied by the CLI. RETIRE executes native SINGLE_EXIT;
 * normal COLLECT then checks observed callbacks and restores the vector.
 * PARK unwinds its ioctl on interruption: native syscall/userret performs the
 * forced thread retirement after cdev/ioctl references have been released.
 */
struct iface_hook_request {
    uint32_t version;
    uint32_t reserved;
    uint64_t token;
};

#define IFACE_IOCTL_HOOK_PARK _IOW('I', 0x65, struct iface_hook_request)
#define IFACE_IOCTL_HOOK_RETIRE _IOW('I', 0x66, struct iface_hook_request)

#ifdef _KERNEL
struct thread;
/* Route before RUN admission; ENOTTY means this command is not a hook ioctl.
 * The module owner's admission/unload guard must cover this invocation too.
 */
int iface_hook_ioctl(unsigned long, void *, struct thread *);
#endif

#endif
