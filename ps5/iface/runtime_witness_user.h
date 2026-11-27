#ifndef PS5_IFACE_RUNTIME_WITNESS_USER_H
#define PS5_IFACE_RUNTIME_WITNESS_USER_H
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "runtime_witness.h"

/* The target stores four 32-bit blocked-mask words at td+0x3b0. Preserve the
 * actual caller's entire sigset_t for restoration, not just its first 16 B. */
static inline int iface_prepare_sigmask_witness(struct iface_runtime_witness_v1 *out,
                                         sigset_t *original)
{
    sigset_t block, observed;
    _Static_assert(sizeof(sigset_t) >= 16, "128-bit target blocked signal mask");
    if (sigemptyset(&block) || sigaddset(&block, SIGUSR1) ||
        sigprocmask(SIG_BLOCK, &block, original))
        return -1;
    if (sigprocmask(SIG_SETMASK, NULL, &observed)) {
        sigprocmask(SIG_SETMASK, original, NULL);
        return -1;
    }
    memcpy(out->mask_before, original, sizeof(out->mask_before));
    memcpy(out->mask_installed, &observed, sizeof(out->mask_installed));
    out->flags |= IFACE_WITNESS_SIGMASK;
    return 0;
}

static inline int iface_restore_sigmask_witness(const sigset_t *original)
{
    return sigprocmask(SIG_SETMASK, original, NULL);
}

/* helpers.runtime_thr_self_tid: target syscall #432 takes a user long* and
 * copies the current u32 td_tid into its eight-byte output. */
static inline int iface_prepare_tid_witness(struct iface_runtime_witness_v1 *out)
{
    uint64_t tid = 0;
    register uint64_t number __asm__("rax") = IFACE_WITNESS_THR_SELF_SYSCALL;
    register uint64_t destination __asm__("rdi") = (uintptr_t)&tid;
    unsigned char carry;
    __asm__ volatile("syscall\n\tsetc %2" : "+a"(number), "+D"(destination), "=qm"(carry)
                     : : "rcx", "r11", "memory", "cc");
    if (carry || !tid || tid > UINT32_MAX)
        return -1;
    out->user_tid = tid;
    out->flags |= IFACE_WITNESS_TID;
    return 0;
}

/* Target sysarch165 copies the current PCB +0x40/+0x48 into writable user
 * outputs for operations 0x80/0x82. Collect on the exact thread entering 504,
 * immediately before dispatch; neither a selector nor a surveyed constant is
 * a witness for these live TLS base values. No thread state is modified. */
#ifndef IFACE_WITNESS_SYSCALL
#define IFACE_WITNESS_SYSCALL syscall
#endif
static inline int
iface_prepare_base_witness(struct iface_runtime_witness_v1 *out,
                           struct iface_runtime_extra_v1 *extra,
                           unsigned requested)
{
    if ((requested & IFACE_WITNESS_FSBASE) &&
        IFACE_WITNESS_SYSCALL(IFACE_WITNESS_SYSARCH_SYSCALL,
                              IFACE_WITNESS_SYSARCH_GET_FSBASE,
                              &extra->user_fsbase) != 0)
        return -1;
    if ((requested & IFACE_WITNESS_GSBASE) &&
        IFACE_WITNESS_SYSCALL(IFACE_WITNESS_SYSARCH_SYSCALL,
                              IFACE_WITNESS_SYSARCH_GET_GSBASE,
                              &extra->user_gsbase) != 0)
        return -1;
    out->flags |= requested & (IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE);
    return 0;
}
#endif
