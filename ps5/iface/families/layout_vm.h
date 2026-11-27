#ifndef PS5_IFACE_LAYOUT_VM_H
#define PS5_IFACE_LAYOUT_VM_H
#include "function_vm.h"

static int ps5_vm_pmap_backpointer(const uint8_t *vm, size_t map_offset,
                                  size_t pmap_offset, size_t pointer_offset)
{
    const uintptr_t observed = *(const uintptr_t *)(vm + map_offset + pointer_offset);
    return observed == (uintptr_t)(vm + pmap_offset);
}

static uint64_t ps5_vm_vmspace_layout(unsigned index, void *td,
                                     const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct proc *proc;
    struct vmspace *vm, *held;
    struct vmspace *(*acquire)(struct proc *);
    void (*release)(struct vmspace *);
    size_t map_offset = PS5_BINDING_KABI_OFFSET_VMSPACE_VM_MAP_FIELD_OFFSET;
    size_t pmap_offset = PS5_BINDING_KABI_OFFSET_VMSPACE_VM_PMAP_FIELD_OFFSET;
    if (!ps5_vm_bases(uap) || !ps5_vm_object((uintptr_t)td))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    proc = *(struct proc **)((uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)proc), "live invoking process required"))
        return result_from_checks(checks);
    if (!iface_check(&checks, uap[4] != 0 &&
        *(const uint32_t *)((const uint8_t *)proc + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "process PID must match independent user getpid"))
        return result_from_checks(checks);
    vm = *(struct vmspace **)((uint8_t *)proc + PS5_BINDING_KABI_OFFSET_PROC_P_VMSPACE_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)vm), "live invoking vmspace required"))
        return result_from_checks(checks);
    acquire = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_VMSPACE_ACQUIRE_REF_TEXT_OFFSET, struct vmspace *(*)(struct proc *));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_VMSPACE_FREE_TEXT_OFFSET, void (*)(struct vmspace *));
    held = acquire(proc);
    if (!iface_check(&checks, held == vm, "layout fixture must own an invoking-vmspace reference"))
        return result_from_checks(checks);
    if (index == PS5_CASE_KABI_OFFSET_VMSPACE_VM_MAP_INDEX)
        map_offset = PS5_CASE_KABI_OFFSET_VMSPACE_VM_MAP_FIELD_OFFSET;
    else
        pmap_offset = PS5_CASE_KABI_OFFSET_VMSPACE_VM_PMAP_FIELD_OFFSET;
    iface_check(&checks, ps5_vm_pmap_backpointer((const uint8_t *)vm,
        map_offset, pmap_offset, PS5_BINDING_HELPERS_VM_MAP_PMAP_FIELD_OFFSET),
        "independently stored map pmap must identify the embedded vmspace pmap");
    release(vm);
    return result_from_checks(checks);
}

static uint64_t
ps5_iface_layout_vm(unsigned index, void *td, const uint64_t uap[6])
{
    if (index == PS5_CASE_KABI_OFFSET_VM_PAGE_PHYS_ADDR_INDEX)
        return ps5_vm_page_fixture(uap,
            PS5_CASE_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET);
    if (index == PS5_CASE_KABI_OFFSET_VMSPACE_VM_MAP_INDEX ||
        index == PS5_CASE_KABI_OFFSET_VMSPACE_VM_PMAP_INDEX)
        return ps5_vm_vmspace_layout(index, td, uap);
    return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
}
#endif
