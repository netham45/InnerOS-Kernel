/* Typed live loader operands and compile-time-only ABI facts. */
#ifndef PS5_IFACE_FAMILY_LOADER_SURFACE_H
#define PS5_IFACE_FAMILY_LOADER_SURFACE_H
#include "data_symbols.h"
#include "function_vm.h"
/* Compile-local operand bounds only; these are never console PASSes. */
_Static_assert(PS5_CASE_DATA_LOADER_CTLFLAG_MPSAFE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_CTLFLAG_MPSAFE_VALUE > 0 && (PS5_CASE_DATA_LOADER_CTLFLAG_MPSAFE_VALUE & (PS5_CASE_DATA_LOADER_CTLFLAG_MPSAFE_VALUE - 1)) == 0), "loader.CTLFLAG_MPSAFE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_CTLFLAG_RD_INDEX >= 0 && (PS5_CASE_DATA_LOADER_CTLFLAG_RD_VALUE > 0 && (PS5_CASE_DATA_LOADER_CTLFLAG_RD_VALUE & (PS5_CASE_DATA_LOADER_CTLFLAG_RD_VALUE - 1)) == 0), "loader.CTLFLAG_RD compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EALREADY_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EALREADY_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EALREADY_VALUE <= UINT32_MAX), "loader.EALREADY compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EBUSY_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EBUSY_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EBUSY_VALUE <= UINT32_MAX), "loader.EBUSY compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EINTR_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EINTR_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EINTR_VALUE <= UINT32_MAX), "loader.EINTR compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EINVAL_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EINVAL_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EINVAL_VALUE <= UINT32_MAX), "loader.EINVAL compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_ENOMEM_INDEX >= 0 && (PS5_CASE_DATA_LOADER_ENOMEM_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_ENOMEM_VALUE <= UINT32_MAX), "loader.ENOMEM compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_ENXIO_INDEX >= 0 && (PS5_CASE_DATA_LOADER_ENXIO_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_ENXIO_VALUE <= UINT32_MAX), "loader.ENXIO compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EOPNOTSUPP_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EOPNOTSUPP_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EOPNOTSUPP_VALUE <= UINT32_MAX), "loader.EOPNOTSUPP compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_EPERM_INDEX >= 0 && (PS5_CASE_DATA_LOADER_EPERM_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_EPERM_VALUE <= UINT32_MAX), "loader.EPERM compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_FOLLOW_INDEX >= 0 && (PS5_CASE_DATA_LOADER_FOLLOW_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_FOLLOW_VALUE <= UINT32_MAX), "loader.FOLLOW compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_FREAD_INDEX >= 0 && (PS5_CASE_DATA_LOADER_FREAD_VALUE > 0 && (PS5_CASE_DATA_LOADER_FREAD_VALUE & (PS5_CASE_DATA_LOADER_FREAD_VALUE - 1)) == 0), "loader.FREAD compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_IO_NODELOCKED_INDEX >= 0 && (PS5_CASE_DATA_LOADER_IO_NODELOCKED_VALUE > 0 && (PS5_CASE_DATA_LOADER_IO_NODELOCKED_VALUE & (PS5_CASE_DATA_LOADER_IO_NODELOCKED_VALUE - 1)) == 0), "loader.IO_NODELOCKED compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_KERN_FAILURE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_KERN_FAILURE_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_KERN_FAILURE_VALUE <= UINT32_MAX), "loader.KERN_FAILURE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_LOOKUP_INDEX >= 0 && (PS5_CASE_DATA_LOADER_LOOKUP_VALUE == 0), "loader.LOOKUP compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_MOD_LOAD_INDEX >= 0 && (PS5_CASE_DATA_LOADER_MOD_LOAD_VALUE == 0), "loader.MOD_LOAD compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_MOD_UNLOAD_INDEX >= 0 && (PS5_CASE_DATA_LOADER_MOD_UNLOAD_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_MOD_UNLOAD_VALUE <= UINT32_MAX), "loader.MOD_UNLOAD compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_M_WAITOK_INDEX >= 0 && (PS5_CASE_DATA_LOADER_M_WAITOK_VALUE > 0 && (PS5_CASE_DATA_LOADER_M_WAITOK_VALUE & (PS5_CASE_DATA_LOADER_M_WAITOK_VALUE - 1)) == 0), "loader.M_WAITOK compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_M_ZERO_INDEX >= 0 && (PS5_CASE_DATA_LOADER_M_ZERO_VALUE > 0 && (PS5_CASE_DATA_LOADER_M_ZERO_VALUE & (PS5_CASE_DATA_LOADER_M_ZERO_VALUE - 1)) == 0), "loader.M_ZERO compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_NDF_ONLY_PNBUF_INDEX >= 0 && (PS5_CASE_DATA_LOADER_NDF_ONLY_PNBUF_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_NDF_ONLY_PNBUF_VALUE <= UINT32_MAX), "loader.NDF_ONLY_PNBUF compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_NOCRED_INDEX >= 0 && (PS5_CASE_DATA_LOADER_NOCRED_VALUE == 0), "loader.NOCRED compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_NULL_INDEX >= 0 && (PS5_CASE_DATA_LOADER_NULL_VALUE == 0), "loader.NULL compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_OID_AUTO_INDEX >= 0 && (PS5_CASE_DATA_LOADER_OID_AUTO_VALUE == -1), "loader.OID_AUTO compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_PAGE_SIZE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_PAGE_SIZE_VALUE >= 4096 && PS5_CASE_DATA_LOADER_PAGE_SIZE_VALUE <= 65536 && (PS5_CASE_DATA_LOADER_PAGE_SIZE_VALUE & (PS5_CASE_DATA_LOADER_PAGE_SIZE_VALUE-1)) == 0), "loader.PAGE_SIZE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_PG_ZERO_INDEX >= 0 && (PS5_CASE_DATA_LOADER_PG_ZERO_VALUE > 0 && (PS5_CASE_DATA_LOADER_PG_ZERO_VALUE & (PS5_CASE_DATA_LOADER_PG_ZERO_VALUE - 1)) == 0), "loader.PG_ZERO compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_PQ_NONE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_PQ_NONE_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_PQ_NONE_VALUE <= UINT32_MAX), "loader.PQ_NONE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_PRIV_DRIVER_INDEX >= 0 && (PS5_CASE_DATA_LOADER_PRIV_DRIVER_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_PRIV_DRIVER_VALUE <= UINT32_MAX), "loader.PRIV_DRIVER compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SI_ORDER_ANY_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SI_ORDER_ANY_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SI_ORDER_ANY_VALUE <= UINT32_MAX), "loader.SI_ORDER_ANY compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SI_ORDER_MIDDLE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SI_ORDER_MIDDLE_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SI_ORDER_MIDDLE_VALUE <= UINT32_MAX), "loader.SI_ORDER_MIDDLE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SI_ORDER_THIRD_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SI_ORDER_THIRD_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SI_ORDER_THIRD_VALUE <= UINT32_MAX), "loader.SI_ORDER_THIRD compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SI_SUB_DRIVERS_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SI_SUB_DRIVERS_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SI_SUB_DRIVERS_VALUE <= UINT32_MAX), "loader.SI_SUB_DRIVERS compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SI_SUB_KMEM_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SI_SUB_KMEM_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SI_SUB_KMEM_VALUE <= UINT32_MAX), "loader.SI_SUB_KMEM compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SO_RCV_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SO_RCV_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SO_RCV_VALUE <= UINT32_MAX), "loader.SO_RCV compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_TDS_CAN_RUN_INDEX >= 0 && (PS5_CASE_DATA_LOADER_TDS_CAN_RUN_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_TDS_CAN_RUN_VALUE <= UINT32_MAX), "loader.TDS_CAN_RUN compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_UIO_READ_INDEX >= 0 && (PS5_CASE_DATA_LOADER_UIO_READ_VALUE == 0), "loader.UIO_READ compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_UIO_SYSSPACE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_UIO_SYSSPACE_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_UIO_SYSSPACE_VALUE <= UINT32_MAX), "loader.UIO_SYSSPACE compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_ALLOC_NOBUSY_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_NOBUSY_VALUE > 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_NOBUSY_VALUE & (PS5_CASE_DATA_LOADER_VM_ALLOC_NOBUSY_VALUE - 1)) == 0), "loader.VM_ALLOC_NOBUSY compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_VALUE > 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_VALUE & (PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_VALUE - 1)) == 0), "loader.VM_ALLOC_WIRED compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_VALUE > 0 && (PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_VALUE & (PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_VALUE - 1)) == 0), "loader.VM_ALLOC_ZERO compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_MEMATTR_DEFAULT_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_MEMATTR_DEFAULT_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_MEMATTR_DEFAULT_VALUE <= UINT32_MAX), "loader.VM_MEMATTR_DEFAULT compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VREG_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VREG_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VREG_VALUE <= UINT32_MAX), "loader.VREG compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_FREEBSD_VERSION_INDEX >= 0 && (PS5_CASE_DATA_LOADER_FREEBSD_VERSION_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_FREEBSD_VERSION_VALUE <= UINT32_MAX), "loader.__FreeBSD_version compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_DUNDER_SIZE_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_DUNDER_SIZE_T_VALUE == sizeof(size_t)), "loader.__size_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_DUNDER_UINTPTR_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_DUNDER_UINTPTR_T_VALUE == sizeof(uintptr_t)), "loader.__uintptr_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_CAP_RIGHTS_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_CAP_RIGHTS_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_CAP_RIGHTS_T_VALUE <= UINT32_MAX), "loader.cap_rights_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_FALSE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_FALSE_VALUE == 0 && ((_Bool)PS5_CASE_DATA_LOADER_FALSE_VALUE) == (_Bool)0), "loader.false compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_MODULE_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_MODULE_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_MODULE_T_VALUE <= UINT32_MAX), "loader.module_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_MODULEDATA_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_MODULEDATA_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_MODULEDATA_T_VALUE <= UINT32_MAX), "loader.moduledata_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_OFF_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_OFF_T_VALUE == sizeof(int64_t)), "loader.off_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_REGISTER_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_REGISTER_T_VALUE == sizeof(int64_t)), "loader.register_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SIZE_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SIZE_T_VALUE == sizeof(size_t)), "loader.size_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SSIZE_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SSIZE_T_VALUE == sizeof(int64_t)), "loader.ssize_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SYSINIT_CFUNC_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SYSINIT_CFUNC_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SYSINIT_CFUNC_T_VALUE <= UINT32_MAX), "loader.sysinit_cfunc_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_SYSINIT_NFUNC_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_SYSINIT_NFUNC_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_SYSINIT_NFUNC_T_VALUE <= UINT32_MAX), "loader.sysinit_nfunc_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_TRUE_INDEX >= 0 && (PS5_CASE_DATA_LOADER_TRUE_VALUE == 1 && ((_Bool)PS5_CASE_DATA_LOADER_TRUE_VALUE) == (_Bool)1), "loader.true compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_U_CHAR_INDEX >= 0 && (PS5_CASE_DATA_LOADER_U_CHAR_VALUE == sizeof(unsigned char)), "loader.u_char compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_U_INT_INDEX >= 0 && (PS5_CASE_DATA_LOADER_U_INT_VALUE == sizeof(unsigned int)), "loader.u_int compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_U_LONG_INDEX >= 0 && (PS5_CASE_DATA_LOADER_U_LONG_VALUE == sizeof(int64_t)), "loader.u_long compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_UINTPTR_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_UINTPTR_T_VALUE == sizeof(uintptr_t)), "loader.uintptr_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_MAP_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_MAP_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_MAP_T_VALUE <= UINT32_MAX), "loader.vm_map_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_MEMATTR_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_MEMATTR_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_MEMATTR_T_VALUE <= UINT32_MAX), "loader.vm_memattr_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_OBJECT_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_OBJECT_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_OBJECT_T_VALUE <= UINT32_MAX), "loader.vm_object_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_OFFSET_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_OFFSET_T_VALUE == sizeof(uintptr_t)), "loader.vm_offset_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_OOFFSET_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_OOFFSET_T_VALUE == sizeof(uintptr_t)), "loader.vm_ooffset_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_PADDR_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_PADDR_T_VALUE == sizeof(uintptr_t)), "loader.vm_paddr_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_PAGE_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_PAGE_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_PAGE_T_VALUE <= UINT32_MAX), "loader.vm_page_t compile-local operand");
_Static_assert(PS5_CASE_DATA_LOADER_VM_PROT_T_INDEX >= 0 && (PS5_CASE_DATA_LOADER_VM_PROT_T_VALUE > 0 && (uint64_t)PS5_CASE_DATA_LOADER_VM_PROT_T_VALUE <= UINT32_MAX), "loader.vm_prot_t compile-local operand");

static uint64_t
ps5_loader_surface_identity(uintptr_t observed, void *td)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_CURTHREAD(&checks, observed, (uintptr_t)td);
    return result_from_checks(checks);
}
_Static_assert(PS5_CASE_DATA_LOADER_FOREACH_PROC_IN_SYSTEM_FIELD_OFFSET ==
    PS5_CASE_DATA_LOADER_LIST_FIRST_FIELD_OFFSET &&
    PS5_CASE_DATA_LOADER_LIST_FIRST_FIELD_OFFSET ==
    PS5_CASE_DATA_LOADER_LIST_EMPTY_FIELD_OFFSET &&
    PS5_CASE_DATA_LOADER_LIST_NEXT_FIELD_OFFSET == 0,
    "all four typed native LIST operands address their first/next pointers");

static uint64_t
ps5_loader_surface_list(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t head, first, process;
    struct sx *lock;
    int (*try_shared)(struct sx *, const char *, int) =
        (int (*)(struct sx *, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_ALLPROC_TRY_SLOCK_TEXT_OFFSET);
    void (*release)(struct sx *, const char *, int) =
        (void (*)(struct sx *, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_SX_SUNLOCK_TEXT_OFFSET);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && kernel_object(uap[3]) &&
        !(uap[1] & 0xfff) && !(uap[3] & 0xfff),
        "live locked loader list context"))
        return result_from_checks(checks);
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object(process) &&
        *(const uint32_t *)(process + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "list belongs to independent invoking user process"))
        return result_from_checks(checks);
    lock = (struct sx *)(uintptr_t)(uap[3] + PS5_BINDING_SYMBOL_ALLPROC_LOCK_DATA_OFFSET);
    if (!iface_check(&checks, try_shared(lock, __FILE__, __LINE__) == 1,
        "native allproc read lock acquired without sleeping"))
        return result_from_checks(checks);
    head = uap[3] + PS5_BINDING_SYMBOL_ALLPROC_DATA_OFFSET;
    first = *(const uintptr_t *)(head + PS5_CASE_DATA_LOADER_LIST_FIRST_FIELD_OFFSET);
    IFACE_SHARED_POINTER(&checks, head, first);
    if (iface_check(&checks, kernel_object(first), "nonempty live allproc first pointer"))
        iface_check(&checks, ps5_data_find_proc(&checks, head, process,
            PS5_BINDING_INLINE_STRUCT_PROC_P_LIST_FIELD_OFFSET +
            PS5_CASE_DATA_LOADER_LIST_NEXT_FIELD_OFFSET),
            "native FOREACH reaches independently observed user process");
    release(lock, __FILE__, __LINE__);
    return result_from_checks(checks);
}


static uint64_t
ps5_iface_loader_surface(unsigned index, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t observed;
    (void)uap;
    switch (index) {
    case PS5_CASE_DATA_LOADER___CURTHREAD_INDEX:
    case PS5_CASE_DATA_LOADER_CURTHREAD_INDEX:
        break;
    case PS5_CASE_DATA_LOADER_FOREACH_PROC_IN_SYSTEM_INDEX:
    case PS5_CASE_DATA_LOADER_LIST_EMPTY_INDEX:
    case PS5_CASE_DATA_LOADER_LIST_FIRST_INDEX:
    case PS5_CASE_DATA_LOADER_LIST_NEXT_INDEX:
        return ps5_loader_surface_list(td, uap);
    case PS5_CASE_DATA_LOADER_VM_PAGE_TO_PHYS_INDEX:
        return ps5_vm_page_fields(uap, PS5_CASE_DATA_LOADER_VM_PAGE_TO_PHYS_FIELD_OFFSET,
            PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, 0, 0);
    case PS5_CASE_DATA_LOADER_VM_PAGE_WIRED_INDEX:
        return ps5_vm_page_fields(uap, PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET,
            PS5_CASE_DATA_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, 0, 0);
    case PS5_CASE_DATA_LOADER_PAGE_SIZE_INDEX:
    case PS5_CASE_DATA_LOADER_PG_ZERO_INDEX:
    case PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_INDEX:
    case PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_INDEX:
        return ps5_vm_page_operands(uap,
            PS5_CASE_DATA_LOADER_PAGE_SIZE_VALUE,
            PS5_CASE_DATA_LOADER_PG_ZERO_VALUE,
            PS5_CASE_DATA_LOADER_VM_ALLOC_ZERO_VALUE,
            PS5_CASE_DATA_LOADER_VM_ALLOC_WIRED_VALUE);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!iface_check(&checks, kernel_object((uintptr_t)td),
                     "invalid invoking thread pointer"))
        return result_from_checks(checks);
    /* Each typed binding selects the same proven kernel GS current-thread slot. */
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(observed) :
        "r"((uintptr_t)(index == PS5_CASE_DATA_LOADER___CURTHREAD_INDEX ?
            PS5_CASE_DATA_LOADER___CURTHREAD_FIELD_OFFSET :
            PS5_CASE_DATA_LOADER_CURTHREAD_FIELD_OFFSET)));
    return ps5_loader_surface_identity(observed, td);
}
#endif
