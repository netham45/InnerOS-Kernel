#ifndef PS5_IFACE_LAYOUT_TRAPFRAME_H
#define PS5_IFACE_LAYOUT_TRAPFRAME_H
#include "layout_signal.h"
#include "../runtime_register_witness.h"

#if defined(PS5_CASE_TRAPFRAME_TF_ADDR_INDEX)
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "../runtime/cfi_route.h"
struct ps5_trap_callback_state {
    struct ps5_iface_callback_completion fired;
    uintptr_t vector, thread;
    uint64_t observed;
    unsigned field, width, invoked, frame_valid, failed;
    struct ps5_cfi_route route;       /* CFI-valid sv_trap thunk (table 0x2bc580) routed to ps5_trap_user_fault */
};

static struct ps5_trap_callback_state *ps5_trap_callback_owner(void)
{
    uintptr_t vector = ps5_signal_current_vector();
    return (struct ps5_trap_callback_state *)__atomic_load_n(
        (uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
}

static int ps5_trap_user_fault(void *thread)
{
    uintptr_t vector = ps5_signal_current_vector();
    uintptr_t frame;
    struct iface_clone_extension_v1 *extension;
    struct ps5_trap_callback_state *state;
    struct iface_checks checks = {0, 0};
    if (!kernel_object(vector) || (vector & 0xfff))
        return 1;
    extension = (struct iface_clone_extension_v1 *)(vector +
        IFACE_CLONE_EXTENSION_OFFSET);
    if (!ps5_iface_private_hook_enter(extension))
        return 1;
    state = (struct ps5_trap_callback_state *)__atomic_load_n(
        (uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
    if (!kernel_object((uintptr_t)state) || state->vector != vector) {
        ps5_iface_private_hook_leave(extension);
        return 1;
    }
    if (__atomic_fetch_add(&state->invoked, 1u, __ATOMIC_ACQ_REL) == 0) {
        state->thread = (uintptr_t)thread;
        state->frame_valid = ps5_proc_thread_valid(&checks, thread) &&
            ps5_proc_stack(&checks, thread, PS5_PROC_TD_KSTACK,
                           PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB);
        if (state->frame_valid) {
            frame = ps5_proc_u64((uintptr_t)thread, PS5_PROC_TD_FRAME);
            state->observed = state->width == 8 ?
                ps5_proc_u64(frame, state->field) :
                ps5_proc_u32(frame, state->field);
        }
    }
    ps5_iface_callback_mark(&state->fired);
    ps5_iface_private_hook_leave(extension);
    /* Target raw0x42bff7: zero consumes the #PF; nonzero continues the
     * native fault and signal path to the sibling's real user sigaction. */
    return 1;
}

static uint64_t ps5_trap_fault_fixture(unsigned index, void *td,
                                      const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct iface_runtime_witness_v1 witness;
    struct iface_runtime_callback_v2 exchange;
    struct ps5_trap_callback_state *state;
    uintptr_t proc, vector, *slot;
    unsigned offset, width;
    uint64_t expected;
    int (*pause_sbt)(const char *, int64_t, int64_t, int);
    if (index == PS5_CASE_TRAPFRAME_TF_ADDR_INDEX) {
        offset = PS5_CASE_TRAPFRAME_TF_ADDR_FIELD_OFFSET; width = 8;
    } else if (index == PS5_CASE_TRAPFRAME_TF_R11_INDEX) {
        offset = PS5_CASE_TRAPFRAME_TF_R11_FIELD_OFFSET; width = 8;
    } else {
        offset = PS5_CASE_TRAPFRAME_TF_TRAPNO_FIELD_OFFSET; width = 4;
    }
    if (!uap[3] || (uap[3] & 0xfff) || !uap[3] || (uap[3] & 0xfff) ||
        !ps5_proc_thread_valid(&checks, td))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    proc = ps5_proc_current_proc(&checks, td, uap);
    if (!proc || !iface_check(&checks,
        ps5_iface_load_callback_exchange(uap, &witness, &exchange) &&
        (witness.flags & (IFACE_WITNESS_CLONE |
            IFACE_WITNESS_FAULT_SIBLING | IFACE_WITNESS_REENTER)) ==
            (IFACE_WITNESS_CLONE | IFACE_WITNESS_FAULT_SIBLING |
             IFACE_WITNESS_REENTER) &&
        exchange.stage >= IFACE_CALLBACK_STAGE_ARM &&
        exchange.stage <= IFACE_CALLBACK_STAGE_FINISH &&
        offset <= PS5_PROC_FRAME_SIZE - width,
        "typed fault frame requires real sibling and reentry exchange"))
        return result_from_checks(checks);
    vector = ps5_proc_u64(proc, PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
    if (!iface_check(&checks,
        ps5_signal_private_vector(vector, (uintptr_t)uap[3]) &&
        vector == exchange.clone_vector &&
        exchange.vector_bytes >= IFACE_CLONE_EXTENSION_OFFSET +
            sizeof(struct iface_clone_extension_v1) &&
        *(volatile uint64_t *)(vector + IFACE_CLONE_EXTENSION_OFFSET) ==
            IFACE_CLONE_EXTENSION_MAGIC &&
        exchange.vector_bytes >=
            PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET +
            sizeof(uintptr_t),
        "only stamped private vector supports a page-fault observer"))
        return result_from_checks(checks);
    slot = (uintptr_t *)(vector +
        PS5_BINDING_HELPERS_SYSENTVEC_USER_PAGEFAULT_CALLBACK_FIELD_OFFSET);
    if (exchange.stage == IFACE_CALLBACK_STAGE_ARM) {
        if (!iface_check(&checks, !exchange.kernel_state &&
            !exchange.armed && !exchange.caught && !exchange.reserved &&
            !__atomic_load_n((uint32_t *)(vector + IFACE_CLONE_ACTIVE_OFFSET),
                             __ATOMIC_ACQUIRE) &&
            __atomic_load_n(slot, __ATOMIC_ACQUIRE) == 0,
            "ARM follows drained and absent private page-fault hook"))
            return result_from_checks(checks);
        state = ((void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
            (uap[1] + PS5_BINDING_HELPERS_MALLOC_TEXT_OFFSET))
            (sizeof(*state), (struct malloc_type *)(uintptr_t)
            (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET), ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_NOWAIT_ZERO));
        if (!iface_check(&checks, kernel_object((uintptr_t)state),
                         "persistent fault callback state allocation failed"))
            return result_from_checks(checks);
        __builtin_memset(state, 0, sizeof(*state));
        state->vector = vector;
        state->field = offset;
        state->width = width;
        __atomic_store_n((uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
            (uintptr_t)state, __ATOMIC_RELEASE);
        /* the trap dispatcher range-checks sv_trap (0x42c011-0x42c032: (r13-TEXT-0x2bc580)>>>3 <= 0x685): route a free thunk */
        if (!iface_check(&checks, ps5_cfi_route_install(&ps5_route_kernel_env, uap[1], PS5_ROUTE_SPEC_SV_TRAP,
                                                        (uint64_t)(uintptr_t)ps5_trap_user_fault, &state->route) == 0,
                         "CFI route for the sv_trap thunk installs on stock bytes"))
            return result_from_checks(checks);
        __atomic_store_n(slot, state->route.thunk_va, __ATOMIC_RELEASE);
        exchange.kernel_state = (uintptr_t)state;
        if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange) ||
            !ps5_iface_arm_callback_sibling(uap, &witness))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,
                          IFACE_CALLBACK_STAGE_ARM, 0);
    }
    state = ps5_trap_callback_owner();
    if (!iface_check(&checks, kernel_object((uintptr_t)state) &&
        (uintptr_t)state == exchange.kernel_state &&
        state->vector == vector && state->field == offset &&
        state->width == width,
        "live private vector owns this fault callback exchange")) {
        /* which condition failed: bit0 state not a kernel object, bit1 != exchange.kernel_state, bit2 vector, bit3 field, bit4 width, stage in bits 8.. */
        const unsigned ok_object = kernel_object((uintptr_t)state);
        iface_observe(td, (uint64_t)(!ok_object) | ((uint64_t)(!ok_object || (uintptr_t)state != exchange.kernel_state) << 1) |
                      ((uint64_t)(!ok_object || state->vector != vector) << 2) | ((uint64_t)(!ok_object || state->field != offset) << 3) |
                      ((uint64_t)(!ok_object || state->width != width) << 4) | ((uint64_t)exchange.stage << 8));
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
    }
    if (exchange.stage == IFACE_CALLBACK_STAGE_TRIGGER) {
        if (!ps5_iface_callback_wait(uap[1], &state->fired, 3000))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
        pause_sbt = (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET);
        for (unsigned elapsed = 0; elapsed < 3000; ++elapsed) {
            if (!ps5_iface_load_callback_exchange(uap, &witness, &exchange))
                return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
            if (exchange.caught)
                break;
            (void)pause_sbt("iface #pf",
                (int64_t)(UINT64_C(1) << 32) / 1000, 0,
                ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
        }
        if (!exchange.caught)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
        state->failed = !state->frame_valid ||
            state->thread == (uintptr_t)td ||
            ps5_iface_callback_count(&state->fired) < 1 ||     /* the hook sees every #PF of the process: at least one */
            __atomic_load_n(&state->invoked, __ATOMIC_ACQUIRE) < 1 ||
            __atomic_load_n(slot, __ATOMIC_ACQUIRE) !=
                state->route.thunk_va;
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,
                          IFACE_CALLBACK_STAGE_TRIGGER, 0);
    }
    if (!iface_check(&checks, exchange.armed &&
        exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED &&
        exchange.caught && ps5_iface_callback_count(&state->fired) >= 1 &&
        __atomic_load_n(slot, __ATOMIC_ACQUIRE) ==
            state->route.thunk_va,
        "FINISH requires joined user fault and installed observer"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    expected = index == PS5_CASE_TRAPFRAME_TF_ADDR_INDEX ?
        exchange.fault_address : index == PS5_CASE_TRAPFRAME_TF_R11_INDEX ?
        (uint64_t)(uint32_t)exchange.trapno : 12;    /* r11: on 10.60 the SDK's user ucontext slot named mc_trapno holds the kernel tf_r11 (observed 0xffe9 for both) and mc_r11 holds something else (0x18) */    /* T_PAGEFLT: the user ucontext mc_trapno of the SDK reads 0xffe9 on 10.60, so it is not an oracle */
    if (!iface_check(&checks, !state->failed && state->frame_valid &&
        state->thread != (uintptr_t)td &&
        (index == PS5_CASE_TRAPFRAME_TF_R11_INDEX ? (state->observed & 0xffffffffu) : state->observed) == expected &&
        exchange.signal_number == 11 &&
        exchange.fault_address != 0,
        "real user #PF frame field differs from joined signal mcontext"))
        /* kernel value (low 16) | expected << 16 (low 16) | failed<<32 | frame_valid<<33 | other thread<<34 | signal<<40 */
        iface_observe(td, (state->observed & 0xffff) | ((expected & 0xffff) << 16) | ((uint64_t)(state->failed & 1) << 32) |
                      ((uint64_t)(state->frame_valid != 0) << 33) | ((uint64_t)(state->thread != (uintptr_t)td) << 34) |
                      ((uint64_t)(exchange.signal_number & 0xff) << 40));
    if (!ps5_iface_private_hook_restore_and_drain(uap[1],
        (volatile uintptr_t *)slot, 0,
        (struct iface_clone_extension_v1 *)(vector +
            IFACE_CLONE_EXTENSION_OFFSET), 3000,
        exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    iface_check(&checks, __atomic_load_n(slot, __ATOMIC_ACQUIRE) == 0,
                "private page-fault hook restored after sibling joined");
    if (ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &state->route))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
    exchange.kernel_state = 0;
    if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    return result_from_checks(checks);
}
#endif

static int ps5_trap_user_address(uint64_t value)
{
    return value >= 0x4000 && value < (UINT64_C(1) << 47);
}

static uint64_t ps5_iface_layout_trapframe(unsigned index, void *td,
                                          const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t frame;
    uint64_t observed;
    unsigned offset;
#if defined(PS5_CASE_TRAPFRAME_TF_ADDR_INDEX)
    if (index == PS5_CASE_TRAPFRAME_TF_ADDR_INDEX ||
        index == PS5_CASE_TRAPFRAME_TF_R11_INDEX ||
        index == PS5_CASE_TRAPFRAME_TF_TRAPNO_INDEX)
        return ps5_trap_fault_fixture(index, td, uap);
#endif
    switch (index) {
    case PS5_CASE_TRAPFRAME_TF_DS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_DS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_ES_INDEX: offset = PS5_CASE_TRAPFRAME_TF_ES_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_FS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_FS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_GS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_GS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RCX_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RCX_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_ERR_INDEX: offset = PS5_CASE_TRAPFRAME_TF_ERR_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_FLAGS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_FLAGS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RFLAGS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RFLAGS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RIP_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RIP_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RSP_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RSP_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_SS_INDEX: offset = PS5_CASE_TRAPFRAME_TF_SS_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RAX_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RAX_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RBX_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RBX_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_RBP_INDEX: offset = PS5_CASE_TRAPFRAME_TF_RBP_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_R12_INDEX: offset = PS5_CASE_TRAPFRAME_TF_R12_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_R13_INDEX: offset = PS5_CASE_TRAPFRAME_TF_R13_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_R14_INDEX: offset = PS5_CASE_TRAPFRAME_TF_R14_FIELD_OFFSET; break;
    case PS5_CASE_TRAPFRAME_TF_R15_INDEX: offset = PS5_CASE_TRAPFRAME_TF_R15_FIELD_OFFSET; break;
    default: return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!ps5_proc_thread_valid(&checks, td) ||
        !ps5_proc_stack(&checks, td, PS5_PROC_TD_KSTACK,
                        PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB))
        return result_from_checks(checks);
    frame = ps5_proc_u64((uintptr_t)td, PS5_PROC_TD_FRAME);
    if (!iface_check(&checks, offset <= PS5_PROC_FRAME_SIZE -
        (index == PS5_CASE_TRAPFRAME_TF_FLAGS_INDEX ?
            sizeof(uint32_t) :
         index == PS5_CASE_TRAPFRAME_TF_DS_INDEX ||
         index == PS5_CASE_TRAPFRAME_TF_ES_INDEX ||
         index == PS5_CASE_TRAPFRAME_TF_FS_INDEX ||
         index == PS5_CASE_TRAPFRAME_TF_GS_INDEX ?
            sizeof(uint16_t) : sizeof(uint64_t)),
        "typed field extends beyond the invoking trapframe"))
        return result_from_checks(checks);
    if (index == PS5_CASE_TRAPFRAME_TF_DS_INDEX ||
        index == PS5_CASE_TRAPFRAME_TF_ES_INDEX ||
        index == PS5_CASE_TRAPFRAME_TF_FS_INDEX ||
        index == PS5_CASE_TRAPFRAME_TF_GS_INDEX) {
        struct iface_runtime_witness_v1 witness;
        struct iface_runtime_extra_v1 extra;
        uint16_t expected;
        if (!iface_check(&checks,
            ps5_iface_load_extra(uap, &witness, &extra) &&
            (witness.flags & IFACE_WITNESS_SELECTORS) != 0,
            "user segment selector witness missing or malformed"))
            return result_from_checks(checks);
        expected = index == PS5_CASE_TRAPFRAME_TF_DS_INDEX ? extra.ds :
                   index == PS5_CASE_TRAPFRAME_TF_ES_INDEX ? extra.es :
                   index == PS5_CASE_TRAPFRAME_TF_FS_INDEX ? extra.fs : extra.gs;
        iface_check(&checks,
            *(const volatile uint16_t *)(frame + offset) == expected,
            "saved user selector differs from independent user register");
        return result_from_checks(checks);
    }
    /* The narrow flags field is adjacent to two saved segment selectors. */
    observed = index == PS5_CASE_TRAPFRAME_TF_FLAGS_INDEX ?
        ps5_proc_u32(frame, offset) : ps5_proc_u64(frame, offset);
    if (index == PS5_CASE_TRAPFRAME_TF_RCX_INDEX)
        iface_check(&checks, observed == uap[3],
            "fast syscall RCX slot does not contain the actual R10 input");
    else if (index == PS5_CASE_TRAPFRAME_TF_RAX_INDEX)
        iface_check(&checks, observed == 504, "saved RAX differs from direct user syscall 504");
    else if (index == PS5_CASE_TRAPFRAME_TF_RBX_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_RBX_XOR), "RBX user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_RBP_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_RBP_XOR), "RBP user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_R12_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_R12_XOR), "R12 user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_R13_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_R13_XOR), "R13 user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_R14_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_R14_XOR), "R14 user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_R15_INDEX)
        iface_check(&checks, observed == (uap[5] ^ IFACE_WITNESS_R15_XOR), "R15 user witness differs");
    else if (index == PS5_CASE_TRAPFRAME_TF_ERR_INDEX)
        /* Entry 0x252ab8 writes the syscall discriminator, not a fault code. */
        iface_check(&checks,
            observed == PS5_BINDING_HELPERS_TRAPFRAME_SYSCALL_TF_ERR_VALUE,
            "not a fast-syscall entry frame");
    else if (index == PS5_CASE_TRAPFRAME_TF_FLAGS_INDEX)
        /* Entry 0x252b0d marks the saved segment state valid. */
        iface_check(&checks,
            observed == PS5_BINDING_HELPERS_TRAPFRAME_SYSCALL_TF_FLAGS_VALUE,
            "syscall segment-state flag missing");
    else if (index == PS5_CASE_TRAPFRAME_TF_RFLAGS_INDEX)
        iface_check(&checks, (observed & 0x202) == 0x202 &&
            (observed & (UINT64_C(0xffffffffffe00000) | 0x23000)) == 0,
            "saved user RFLAGS has impossible reserved, IOPL or VM bits");
    else if (index == PS5_CASE_TRAPFRAME_TF_RIP_INDEX)
        iface_check(&checks, ps5_trap_user_address(observed),
            "syscall return instruction is not a canonical user address");
    else if (index == PS5_CASE_TRAPFRAME_TF_RSP_INDEX)
        iface_check(&checks, ps5_trap_user_address(observed) && (observed & 7) == 0,
            "saved user ABI stack is not a canonical aligned user address");
    else
        /* C1_syscall.md:84, entry 0x252aa0 establishes the user SS selector. */
        iface_check(&checks, observed == PS5_BINDING_KABI_CONSTANT_UDATASEL_VALUE,
            "syscall SS is not the user data selector");
    return result_from_checks(checks);
}
#endif
