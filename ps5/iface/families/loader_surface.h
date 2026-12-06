/* Typed live loader operands and compile-time-only ABI facts. */
#ifndef PS5_IFACE_FAMILY_LOADER_SURFACE_H
#define PS5_IFACE_FAMILY_LOADER_SURFACE_H
#include "data_symbols.h"
#include "function_vm.h"
/* Compile-local operand bounds only; these are never console PASSes. */

static uint64_t
ps5_loader_surface_identity(uintptr_t observed, void *td)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_CURTHREAD(&checks, observed, (uintptr_t)td);
    return result_from_checks(checks);
}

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
        kernel_object(uap[3]) && kernel_object(uap[3]) &&
        !(uap[3] & 0xfff) && !(uap[3] & 0xfff),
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
