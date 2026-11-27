#ifndef LKL_IFACETEST_CONTROL_PROTOCOL_H
#define LKL_IFACETEST_CONTROL_PROTOCOL_H

#include "iface_protocol.h"

#define IFACE_CONTROL_VERSION 1U
#define IFACE_CONTROL_RECORDS 128U

/* gate_stage in iface_result: zero disables all diagnostic pauses. */
#define IFACE_CASE_SETUP 1U
#define IFACE_CASE_FIXTURE 2U
#define IFACE_CASE_RUNNING 3U
#define IFACE_CASE_FINISH 4U

#define IFACE_CONTROL_ENTERED 0x01U
#define IFACE_CONTROL_ENDED 0x02U
#define IFACE_CONTROL_DRAINED 0x04U
#define IFACE_CONTROL_CANCELLED 0x08U
#define IFACE_CONTROL_GATED 0x10U

#define IFACE_CANCEL_EXPLICIT 1U
#define IFACE_CANCEL_OWNER_EXIT 2U
#define IFACE_CANCEL_CONTROLLER_EXIT 3U
#define IFACE_CANCEL_DEADLINE 4U
#define IFACE_CANCEL_SIGNAL 5U

/* CANCEL requires a nonzero token. STATUS accepts a token or returns the
 * oldest authorized token > after_token, optionally filtered by controller_pid.
 * ENOENT means no matching retained record, never successful cancellation.
 * PID numbers are filters, not authority: kernel-validated proc identities
 * authorize the owner, its controller, and the controller's original parent.
 * Only zero-reference records may be evicted, oldest token first.
 */
struct iface_control_request {
    uint32_t version;
    uint32_t reserved;
    uint64_t token;
    uint64_t after_token;
    int32_t controller_pid;
    int32_t owner_pid;
    uint32_t flags;
    uint32_t references;
    uint32_t stage;
    uint32_t gate_stage;
    uint32_t cancel_reason;
    uint32_t reserved_output;
    uint64_t started_ns;
    uint64_t deadline_ns;
    uint64_t ended_ns;
    uint64_t drained_ns;
    struct iface_result result;
};

#define IFACE_IOCTL_CANCEL _IOWR('I', 0x61, struct iface_control_request)
#define IFACE_IOCTL_STATUS _IOWR('I', 0x62, struct iface_control_request)

#endif
