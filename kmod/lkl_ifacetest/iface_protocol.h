#ifndef LKL_IFACETEST_PROTOCOL_H
#define LKL_IFACETEST_PROTOCOL_H

#ifdef _KERNEL
#include <sys/stdint.h>
#else
#include <stdint.h>
#endif
#ifdef __FreeBSD__
#include <sys/ioccom.h>
#else
#include <sys/ioctl.h>
#endif

#define IFACE_PROTOCOL_VERSION 2U
#define IFACE_ID_MAX 128U
#define IFACE_SHORT_MAX 64U
#define IFACE_DETAIL_MAX 192U
#define IFACE_INPUT_MAX 4096U
#define IFACE_DEADLINE_MS 5000U

enum iface_category {
    IFACE_KIMPORTS = 1,
    IFACE_KABI_OFFSET,
    IFACE_KABI_SIZE,
    IFACE_KABI_CONSTANT,
    IFACE_INLINE,
    IFACE_HOOK,
    IFACE_SYMBOL,
    IFACE_LOADER
};

enum iface_status {
    IFACE_PASS = 0,
    IFACE_FAIL = 1,
    IFACE_NOT_IMPLEMENTED = 2
};

enum iface_phase {
    IFACE_PHASE_RUN = 0,
    IFACE_PHASE_ARM = 1,
    IFACE_PHASE_COLLECT = 2
};

struct iface_hook_input {
    uint64_t fault_address;
    uint64_t recovery_rip;
    int64_t syscall_return;
    int32_t syscall_errno;
    uint32_t signal_count;
};

struct iface_result {
    uint32_t version;
    uint32_t category;
    uint32_t timeout_ms;
    uint32_t status;
    uint64_t user_pointer;
    uint32_t user_length;
    uint32_t checks;
    uint32_t failed_checks;
    int32_t observed_errno;
    uint32_t phase;
    uint64_t elapsed_ns;
    uint64_t token;
    int32_t controller_pid;
    uint32_t gate_stage;
    char id[IFACE_ID_MAX];
    char short_name[IFACE_SHORT_MAX];
    char detail[IFACE_DETAIL_MAX];
};

#define IFACE_IOCTL_RUN _IOWR('I', 0x60, struct iface_result)
#include "iface_control_protocol.h"

#endif
