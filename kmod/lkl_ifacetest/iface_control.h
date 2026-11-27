#ifndef LKL_IFACETEST_CONTROL_H
#define LKL_IFACETEST_CONTROL_H

#include <sys/types.h>
#include "iface_control_protocol.h"

struct iface_context;
struct thread;

/* The module owner serializes init/quiesce/fini outside all other locks.
 * begin/checkpoint require sleeping context and no native process lock.
 * Hold/drop/cancelled also acquire the control mutex; do not use them from
 * callbacks that already hold PROC_LOCK. Callback cookies retain their hold
 * until a process-exit release point where the native process lock is absent.
 */
int iface_control_init(void);
/* Seal new begins only when no references remain; STATUS/CANCEL stay usable
 * until the caller drains/destroys the cdev and then invokes fini.
 */
int iface_control_quiesce(void);
int iface_control_fini(void);
int iface_control_begin(struct iface_context *);
void iface_control_end(struct iface_context *);
/* Hold before publishing a context copy. Drop only after actual completion,
 * including process_exit/vector callback and timer drain. Each context owns
 * exactly one reference; drop/end clears that context's opaque pointer.
 * Async copies must own their result storage as well as this control hold.
 * end snapshots the submitting ioctl result unless completed async evidence
 * was published, and releases its initial hold. drop releases async ownership
 * without reading possibly expired result data.
 */
void iface_control_hold(struct iface_context *);
void iface_control_drop(struct iface_context *);
/* Publish completed async result storage before drop, outside all native
 * locks. Retains ownership and prevents stale ioctl-end snapshots replacing
 * the completed evidence. Never pass transient caller result storage.
 */
void iface_control_publish(struct iface_context *);
int iface_control_ioctl(unsigned long, void *, struct thread *);
int iface_case_checkpoint(struct iface_context *, unsigned int);
bool iface_case_cancelled(const struct iface_context *);

#endif
