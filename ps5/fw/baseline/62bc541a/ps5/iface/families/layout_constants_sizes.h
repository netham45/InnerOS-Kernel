/* Survey constants require independently addressed live state. */
#ifndef PS5_IFACE_FAMILY_LAYOUT_CONSTANTS_SIZES_H
#define PS5_IFACE_FAMILY_LAYOUT_CONSTANTS_SIZES_H
#include "layout_proc_thread.h"
/* Compile-local operand bounds only; these are never console PASSes. */
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_LKL_KICK_SIG_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_LKL_KICK_SIG_VALUE >= 32 && PS5_CASE_DATA_KABI_CONSTANT_LKL_KICK_SIG_VALUE <= 128), "kabi.constant.LKL_KICK_SIG compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_MAXCOMLEN_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_MAXCOMLEN_VALUE > 0 && PS5_CASE_DATA_KABI_CONSTANT_MAXCOMLEN_VALUE < 256), "kabi.constant.MAXCOMLEN compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_PCATCH_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_PCATCH_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_PCATCH_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_PCATCH_VALUE - 1)) == 0), "kabi.constant.PCATCH compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_PCB_FULL_IRET_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_PCB_FULL_IRET_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_PCB_FULL_IRET_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_PCB_FULL_IRET_VALUE - 1)) == 0), "kabi.constant.PCB_FULL_IRET compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_PS_NOCLDWAIT_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_PS_NOCLDWAIT_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_PS_NOCLDWAIT_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_PS_NOCLDWAIT_VALUE - 1)) == 0), "kabi.constant.PS_NOCLDWAIT compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_P_HADTHREADS_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_P_HADTHREADS_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_P_HADTHREADS_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_P_HADTHREADS_VALUE - 1)) == 0), "kabi.constant.P_HADTHREADS compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SA_NODEFER_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SA_NODEFER_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_SA_NODEFER_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_SA_NODEFER_VALUE - 1)) == 0), "kabi.constant.SA_NODEFER compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SO_RCV_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SO_RCV_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_SO_RCV_VALUE <= UINT32_MAX), "kabi.constant.SO_RCV compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SO_SND_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SO_SND_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_SO_SND_VALUE <= UINT32_MAX), "kabi.constant.SO_SND compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SRQ_HOLDTD_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SRQ_HOLDTD_VALUE == 0), "kabi.constant.SRQ_HOLDTD compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SYSENT_NARG_SIZE_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SYSENT_NARG_SIZE_VALUE == sizeof(uint32_t)), "kabi.constant.SYSENT_NARG_SIZE compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_SY_THR_STATIC_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_SY_THR_STATIC_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_SY_THR_STATIC_VALUE <= UINT32_MAX), "kabi.constant.SY_THR_STATIC compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_TDP_EXECVMSPC_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_TDP_EXECVMSPC_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_TDP_EXECVMSPC_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_TDP_EXECVMSPC_VALUE - 1)) == 0), "kabi.constant.TDP_EXECVMSPC compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_TDS_CAN_RUN_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_TDS_CAN_RUN_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_TDS_CAN_RUN_VALUE <= UINT32_MAX), "kabi.constant.TDS_CAN_RUN compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_TF_HASSEGS_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_TF_HASSEGS_VALUE > 0 && (PS5_CASE_DATA_KABI_CONSTANT_TF_HASSEGS_VALUE & (PS5_CASE_DATA_KABI_CONSTANT_TF_HASSEGS_VALUE - 1)) == 0), "kabi.constant.TF_HASSEGS compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_T_PAGEFLT_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_T_PAGEFLT_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_T_PAGEFLT_VALUE <= UINT32_MAX), "kabi.constant.T_PAGEFLT compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_CONSTANT_UIO_SYSSPACE_INDEX >= 0 && (PS5_CASE_DATA_KABI_CONSTANT_UIO_SYSSPACE_VALUE > 0 && (uint64_t)PS5_CASE_DATA_KABI_CONSTANT_UIO_SYSSPACE_VALUE <= UINT32_MAX), "kabi.constant.UIO_SYSSPACE compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_CALLOUT_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_CALLOUT_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_CALLOUT_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_CALLOUT_VALUE % 4) == 0), "kabi.size.callout compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_FORK_REQ_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_FORK_REQ_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_FORK_REQ_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_FORK_REQ_VALUE % 4) == 0), "kabi.size.fork_req compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_IOVEC_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_IOVEC_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_IOVEC_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_IOVEC_VALUE % 4) == 0), "kabi.size.iovec compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_MSGHDR_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_MSGHDR_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_MSGHDR_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_MSGHDR_VALUE % 4) == 0), "kabi.size.msghdr compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_MTX_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_MTX_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_MTX_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_MTX_VALUE % 4) == 0), "kabi.size.mtx compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SIGACTION_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SIGACTION_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SIGACTION_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SIGACTION_VALUE % 4) == 0), "kabi.size.sigaction compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN_VALUE % 4) == 0), "kabi.size.sockaddr_in compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN6_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN6_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN6_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_IN6_VALUE % 4) == 0), "kabi.size.sockaddr_in6 compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SOCKADDR_STORAGE_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_STORAGE_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SOCKADDR_STORAGE_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SOCKADDR_STORAGE_VALUE % 4) == 0), "kabi.size.sockaddr_storage compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SX_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SX_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SX_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SX_VALUE % 4) == 0), "kabi.size.sx compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SYSCALL_ARGS_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SYSCALL_ARGS_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SYSCALL_ARGS_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SYSCALL_ARGS_VALUE % 4) == 0), "kabi.size.syscall_args compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_SYSENT_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_SYSENT_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_SYSENT_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_SYSENT_VALUE % 4) == 0), "kabi.size.sysent compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_TRAPFRAME_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_TRAPFRAME_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_TRAPFRAME_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_TRAPFRAME_VALUE % 4) == 0), "kabi.size.trapframe compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_UIO_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_UIO_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_UIO_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_UIO_VALUE % 4) == 0), "kabi.size.uio compile-local operand");
_Static_assert(PS5_CASE_DATA_KABI_SIZE_VM_PAGE_INDEX >= 0 && (PS5_CASE_DATA_KABI_SIZE_VM_PAGE_VALUE > 0 && PS5_CASE_DATA_KABI_SIZE_VM_PAGE_VALUE <= 4096 && (PS5_CASE_DATA_KABI_SIZE_VM_PAGE_VALUE % 4) == 0), "kabi.size.vm_page compile-local operand");

static uint64_t
ps5_constant_selector(uint32_t expected, uint32_t observed)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_SELECTOR(&checks, observed);
    iface_check(&checks, observed == expected,
                "constant differs from independent live selector");
    return result_from_checks(checks);
}


static uint64_t
ps5_iface_layout_constants_sizes(unsigned index, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t address, frame, offset;
    uint32_t expected = 0;
    switch (index) {
    case PS5_CASE_DATA_KABI_CONSTANT_UDATASEL_INDEX:
        /* Independently bound symbol._udatasel, same typed table, not local sizeof. */
        offset = PS5_BINDING_SYMBOL_UDATASEL_DATA_OFFSET;
        expected = PS5_CASE_DATA_KABI_CONSTANT_UDATASEL_VALUE;
        break;
    case PS5_CASE_DATA_KABI_CONSTANT_UFSSEL_INDEX:
        /* Independently bound symbol._ufssel, same typed table, not local sizeof. */
        offset = PS5_BINDING_SYMBOL_UFSSEL_DATA_OFFSET;
        expected = PS5_CASE_DATA_KABI_CONSTANT_UFSSEL_VALUE;
        break;
    case PS5_CASE_DATA_KABI_CONSTANT_UGSSEL_INDEX:
        /* Independently bound symbol._ugssel, same typed table, not local sizeof. */
        offset = PS5_BINDING_SYMBOL_UGSSEL_DATA_OFFSET;
        expected = PS5_CASE_DATA_KABI_CONSTANT_UGSSEL_VALUE;
        break;
    case PS5_CASE_DATA_KABI_CONSTANT_UCODESEL_INDEX:
        if (!iface_check(&checks, kernel_object((uintptr_t)td),
                         "invalid invoking thread pointer") ||
            !ps5_proc_thread_valid(&checks, td) ||
            !ps5_proc_stack(&checks, td, PS5_PROC_TD_KSTACK,
                            PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB))
            return result_from_checks(checks);
        /* Independently typed live thread frame and trapframe code selector. */
        frame = *(const uintptr_t *)((const uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET);
        if (!iface_check(&checks, kernel_object(frame),
                         "invalid invoking user trapframe"))
            return result_from_checks(checks);
        return ps5_constant_selector(PS5_CASE_DATA_KABI_CONSTANT_UCODESEL_VALUE,
            (uint32_t)*(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_CS_FIELD_OFFSET));
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    address = (uintptr_t)(uap[3] + offset);
    if (!iface_check(&checks, kernel_object((uintptr_t)uap[3]) &&
                     (uap[3] & 0xfff) == 0 && address >= uap[3] &&
                     (address & 3) == 0, "invalid independent DATA binding"))
        return result_from_checks(checks);
    return ps5_constant_selector(expected, *(const volatile uint32_t *)address);
}
#endif
