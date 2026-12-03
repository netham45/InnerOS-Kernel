/* Survey constants require independently addressed live state. */
#ifndef PS5_IFACE_FAMILY_LAYOUT_CONSTANTS_SIZES_H
#define PS5_IFACE_FAMILY_LAYOUT_CONSTANTS_SIZES_H
#include "layout_proc_thread.h"
/* Compile-local operand bounds only; these are never console PASSes. */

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
