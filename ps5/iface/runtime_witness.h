#ifndef PS5_IFACE_RUNTIME_WITNESS_H
#define PS5_IFACE_RUNTIME_WITNESS_H
#include <stdint.h>

#define IFACE_WITNESS_MAGIC 0x49574631u /* IWF1 */
#define IFACE_WITNESS_VERSION 1u
#define IFACE_WITNESS_SIGMASK 1u
#define IFACE_WITNESS_TID 2u
#define IFACE_WITNESS_CLONE 4u
#define IFACE_WITNESS_FAULT_SIBLING 8u
#define IFACE_WITNESS_REENTER 16u
#define IFACE_WITNESS_SELECTORS 32u
#define IFACE_WITNESS_VECTOR 64u
#define IFACE_WITNESS_FSBASE 128u
#define IFACE_WITNESS_GSBASE 256u
#define IFACE_CALLBACK_MAGIC 0x49434331u /* ICC1 */
#define IFACE_CALLBACK_VERSION 2u
#define IFACE_CALLBACK_STAGE_ARM 1u
#define IFACE_CALLBACK_STAGE_TRIGGER 2u
#define IFACE_CALLBACK_STAGE_FINISH 3u
#define IFACE_STATUS_CALLBACK_ARMED 5u
#define IFACE_CALLBACK_TRIGGER_JOINED 1u
#define IFACE_WITNESS_THR_SELF_SYSCALL 432u /* typed helpers.runtime_thr_self_tid */
#define IFACE_WITNESS_SYSARCH_SYSCALL 165u /* typed helpers.runtime_{fs,gs}base_get */
#define IFACE_WITNESS_SYSARCH_GET_FSBASE 0x80u
#define IFACE_WITNESS_SYSARCH_GET_GSBASE 0x82u

/* User-owned input. The module uses the target's typed copyin entry to read
 * this whole record into kernel-local storage; no direct user dereference. */
struct iface_runtime_witness_v1 {
    uint32_t magic, version, size, index;
    uint64_t token, user_tid;
    uint32_t mask_before[4], mask_installed[4];
    uint32_t flags, setup_error;
    uint64_t reserved; /* user pointer to iface_runtime_callback_v2 iff CLONE */
};
_Static_assert(sizeof(struct iface_runtime_witness_v1) == 80,
               "versioned PS5 user witness ABI");

/* The base 80-byte record keeps its ABI. Non-callback selectors/vector cases
 * put a user pointer to this independently measured addendum in `reserved`.
 * Callback cases instead use the versioned callback exchange; never both. */
#define IFACE_EXTRA_MAGIC 0x49574531u /* IWE1 */
#define IFACE_EXTRA_VERSION 1u
struct iface_runtime_extra_v1 {
    uint32_t magic, version, size, index;
    uint64_t clone_vector;
    uint16_t ds, es, fs, gs;
    uint64_t user_fsbase, user_gsbase;
};
_Static_assert(sizeof(struct iface_runtime_extra_v1) == 48,
               "selector/vector/PCB base witness addendum ABI");

/* User-owned exchange for real private-vector callback experiments. Kernel
 * cases read/write it only through typed copyin/copyout, never directly.
 * `armed` releases a sibling user fault; `caught` carries real sigaction
 * delivery. `kernel_state` is a pinned kernel allocation exchanged across
 * ARM/TRIGGER/FINISH and is never followed without identity validation. */
struct iface_runtime_callback_v2 {
    uint32_t magic, version, size, index;
    uint64_t clone_vector, clone_table, vector_bytes, table_bytes;
    uint64_t kernel_state;
    uint32_t stage, armed, caught, signal_number;
    int32_t si_code, trapno, err;
    uint32_t reserved;
    uint64_t fault_address;
    uint64_t user_r11;
};
_Static_assert(sizeof(struct iface_runtime_callback_v2) == 104,
               "versioned private-clone callback witness ABI");
#endif
