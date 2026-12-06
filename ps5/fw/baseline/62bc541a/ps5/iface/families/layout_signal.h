#ifndef PS5_IFACE_LAYOUT_SIGNAL_H
#define PS5_IFACE_LAYOUT_SIGNAL_H
#include "layout_proc_thread.h"
#include "../runtime/clone_extension.h"

#if defined(PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET)
#include "../runtime/callback_wait.h"
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "../runtime/cfi_route.h"
_Static_assert(PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET ==
    IFACE_CLONE_OWNER_OFFSET, "typed private vector owner extension drift");

struct malloc_type;
struct ps5_signal_callback_state {
    struct ps5_iface_callback_completion fired;
    uintptr_t original, vector;
    uint64_t observed;
    unsigned field, width, invoked, failed;
    struct ps5_cfi_route route;       /* CFI-valid sendsig thunk (table 0x2ae950) routed to ps5_signal_sendsig */
};
/* Argless sendsig derives its pinned M_TEMP owner from the writable,
 * loader-stamped extension of the current process's PRIVATE vector. The
 * pointer survives successful restoration in case native code pre-fetched
 * the old callback. No module globals exist in the RX-only image. */
static uintptr_t ps5_signal_current_vector(void)
{
    uintptr_t thread = ps5_proc_current_thread();
    uintptr_t proc = ps5_proc_u64(thread, PS5_PROC_TD_PROC);
    return ps5_proc_u64(proc,
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
}

static struct ps5_signal_callback_state *ps5_signal_owner(void)
{
    uintptr_t vector = ps5_signal_current_vector();
    return (struct ps5_signal_callback_state *)__atomic_load_n(
        (uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
}

static void ps5_signal_sendsig(uintptr_t catcher, void *ksi, void *mask)
{
    uintptr_t vector = ps5_signal_current_vector();
    uintptr_t original;
    struct iface_clone_extension_v1 *extension;
    struct ps5_signal_callback_state *state;
    if (vector & 0xfff) {
        /* Native stock sysentvec objects are not page-aligned private
         * clones. A prefetched observer can run after vector restoration. */
        original = __atomic_load_n((uintptr_t *)(vector +
            PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET),
            __ATOMIC_ACQUIRE);
        ((void (*)(uintptr_t, void *, void *))original)(catcher, ksi, mask);
        return;
    }
    extension = (struct iface_clone_extension_v1 *)(vector +
        IFACE_CLONE_EXTENSION_OFFSET);
    /* This immutable field was copied from native stock +0x30 before the
     * loader published this exact private vector. No callback owner needed
     * to preserve signal delivery after a late fetch or damaged owner. */
    original = __atomic_load_n((uintptr_t *)(vector +
        PS5_BINDING_HELPERS_PRIVATE_VECTOR_STOCK_SENDSIG_ORIGINAL_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
    if (!ps5_iface_private_hook_enter(extension)) {
        ((void (*)(uintptr_t, void *, void *))original)(catcher, ksi, mask);
        return;
    }
    state = (struct ps5_signal_callback_state *)__atomic_load_n(
        (uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
    if (kernel_object((uintptr_t)state) &&
        state->vector == vector && state->original == original) {
        if (__atomic_fetch_add(&state->invoked, 1u, __ATOMIC_ACQ_REL) == 0) {
            uintptr_t field = (uintptr_t)ksi + state->field;
            state->observed = state->width == 8 ?
                *(volatile uint64_t *)field : *(volatile uint32_t *)field;
        }
        ((void (*)(uintptr_t, void *, void *))original)(catcher, ksi, mask);
        ps5_iface_callback_mark(&state->fired);
    } else {
        ((void (*)(uintptr_t, void *, void *))original)(catcher, ksi, mask);
    }
    ps5_iface_private_hook_leave(extension);
}

static int ps5_signal_private_vector(uintptr_t vector, uintptr_t data_base)
{
    return kernel_object(vector) && !(vector & 0xfff) &&
        vector != data_base + PS5_BINDING_HELPERS_SYSENTVEC_STOCK_677_DATA_OFFSET &&
        vector != data_base + PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_DATA_OFFSET &&
        vector != data_base + PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_ALT_DATA_OFFSET;
}


static uint64_t ps5_signal_ksi_fixture(unsigned index, void *td,
                                      const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct iface_runtime_witness_v1 witness;
    struct iface_runtime_callback_v2 exchange;
    struct ps5_signal_callback_state *state;
    uintptr_t proc, vector, *slot;
    unsigned offset, width;
    uint64_t expected;
    int (*pause_sbt)(const char *, int64_t, int64_t, int);
    if (!uap[1] || (uap[1] & 0xfff) ||
        !uap[3] || (uap[3] & 0xfff))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    if (index == PS5_CASE_KSIGINFO_KSI_ADDR_INDEX) {
        offset = PS5_CASE_KSIGINFO_KSI_ADDR_FIELD_OFFSET; width = 8;
    } else if (index == PS5_CASE_KSIGINFO_KSI_CODE_INDEX) {
        offset = PS5_CASE_KSIGINFO_KSI_CODE_FIELD_OFFSET; width = 4;
    } else if (index == PS5_CASE_KSIGINFO_KSI_SIGNO_INDEX) {
        offset = PS5_CASE_KSIGINFO_KSI_SIGNO_FIELD_OFFSET; width = 4;
    } else {
        offset = PS5_CASE_KSIGINFO_KSI_TRAPNO_FIELD_OFFSET; width = 4;
    }
    if (!ps5_proc_thread_valid(&checks, td))
        return result_from_checks(checks);
    proc = ps5_proc_current_proc(&checks, td, uap);
    if (!proc || !iface_check(&checks,
        ps5_iface_load_callback_exchange(uap, &witness, &exchange) &&
        (witness.flags & (IFACE_WITNESS_CLONE |
            IFACE_WITNESS_FAULT_SIBLING | IFACE_WITNESS_REENTER)) ==
            (IFACE_WITNESS_CLONE | IFACE_WITNESS_FAULT_SIBLING |
             IFACE_WITNESS_REENTER) &&
        exchange.stage >= IFACE_CALLBACK_STAGE_ARM &&
        exchange.stage <= IFACE_CALLBACK_STAGE_FINISH &&
        offset <= 112 - width,
        "valid real-signal sibling and reentry exchange required"))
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
            PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET +
            sizeof(uintptr_t),
        "only loader-stamped private vector supports signal hook"))
        return result_from_checks(checks);
    slot = (uintptr_t *)(vector +
        PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET);
    if (exchange.stage == IFACE_CALLBACK_STAGE_ARM) {
        uintptr_t original = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (!iface_check(&checks, !exchange.kernel_state &&
            !exchange.armed && !exchange.caught && !exchange.reserved &&
            !__atomic_load_n((uint32_t *)(vector + IFACE_CLONE_ACTIVE_OFFSET),
                             __ATOMIC_ACQUIRE) &&
            original == (uintptr_t)(uap[1] +
                PS5_BINDING_HELPERS_SYSENTVEC_STOCK_SENDSIG_ENTRY_TEXT_OFFSET) &&
            original == __atomic_load_n((uintptr_t *)(vector +
                PS5_BINDING_HELPERS_PRIVATE_VECTOR_STOCK_SENDSIG_ORIGINAL_FIELD_OFFSET),
                __ATOMIC_ACQUIRE),
            "ARM follows drained clone and native sendsig slot"))
            return result_from_checks(checks);
        state = ((void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
            (uap[1] + PS5_BINDING_HELPERS_MALLOC_TEXT_OFFSET))
            (sizeof(*state), (struct malloc_type *)(uintptr_t)
            (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET), 0x101);
        if (!iface_check(&checks, kernel_object((uintptr_t)state),
                         "persistent signal callback owner allocation failed"))
            return result_from_checks(checks);
        __builtin_memset(state, 0, sizeof(*state));
        state->original = original;
        state->vector = vector;
        state->field = offset;
        state->width = width;
        __atomic_store_n((uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
            (uintptr_t)state, __ATOMIC_RELEASE);
        /* the kernel range-checks the sendsig callee (0x5857da, 0x5867f0; table TEXT+0x2ae950, 0x41 thunks): route a free thunk */
        if (!iface_check(&checks, ps5_cfi_route_install(&ps5_route_kernel_env, uap[1], PS5_ROUTE_SPEC_EXT_FREE,
                                                        (uint64_t)(uintptr_t)ps5_signal_sendsig, &state->route) == 0,
                         "CFI route for the sendsig thunk installs on stock bytes"))
            return result_from_checks(checks);
        __atomic_store_n(slot, state->route.thunk_va, __ATOMIC_RELEASE);
        exchange.kernel_state = (uintptr_t)state;
        /* Publish metadata before releasing the sibling; after arming only
         * the 4-byte arm word can be copied out until the sibling joins. */
        if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange) ||
            !ps5_iface_arm_callback_sibling(uap, &witness))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,
                          IFACE_CALLBACK_STAGE_ARM, 0);
    }
    state = ps5_signal_owner();
    if (!iface_check(&checks, kernel_object((uintptr_t)state) &&
        (uintptr_t)state == exchange.kernel_state &&
        state->vector == vector && state->field == offset &&
        state->width == width &&
        state->original == (uintptr_t)(uap[1] +
            PS5_BINDING_HELPERS_SYSENTVEC_STOCK_SENDSIG_ENTRY_TEXT_OFFSET),
        "live private vector owns this signal callback exchange"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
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
            (void)pause_sbt("iface signal",
                (int64_t)(UINT64_C(1) << 32) / 1000, 0, 0x100);
        }
        if (!exchange.caught)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
        state->failed = ps5_iface_callback_count(&state->fired) != 1 ||
            __atomic_load_n(&state->invoked, __ATOMIC_ACQUIRE) != 1 ||
            __atomic_load_n(slot, __ATOMIC_ACQUIRE) !=
                state->route.thunk_va;
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,
                          IFACE_CALLBACK_STAGE_TRIGGER, 0);
    }
    if (!iface_check(&checks, exchange.armed &&
        exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED &&
        exchange.caught && ps5_iface_callback_count(&state->fired) == 1 &&
        __atomic_load_n(slot, __ATOMIC_ACQUIRE) ==
            state->route.thunk_va,
        "FINISH requires joined user fault and installed observer"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    if (index == PS5_CASE_KSIGINFO_KSI_ADDR_INDEX)
        expected = exchange.fault_address;
    else if (index == PS5_CASE_KSIGINFO_KSI_CODE_INDEX)
        expected = (uint32_t)exchange.si_code;
    else if (index == PS5_CASE_KSIGINFO_KSI_SIGNO_INDEX)
        expected = exchange.signal_number;
    else
        expected = 12;    /* T_PAGEFLT; the SDK's user mc_trapno reads 0xffe9 on 10.60 and is not an oracle */
    if (!iface_check(&checks, !state->failed && state->observed == expected &&
        exchange.signal_number == 11 && exchange.fault_address != 0 &&
        __atomic_load_n(&state->invoked, __ATOMIC_ACQUIRE) == 1,
        "real sendsig ksiginfo differs from joined independent user siginfo"))
        /* observed kernel value (low 16 bits) | expected user value << 16 | failed<<32 | invoked<<33 | signal<<40 */
        iface_observe(td, (state->observed & 0xffff) | ((expected & 0xffff) << 16) | ((uint64_t)(state->failed & 1) << 32) |
                      ((uint64_t)(__atomic_load_n(&state->invoked, __ATOMIC_ACQUIRE) & 0xff) << 33) |
                      ((uint64_t)(exchange.signal_number & 0xff) << 40));
    if (!ps5_iface_private_hook_restore_and_drain(uap[1],
        (volatile uintptr_t *)slot, state->original,
        (struct iface_clone_extension_v1 *)(vector +
            IFACE_CLONE_EXTENSION_OFFSET), 3000,
        exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    iface_check(&checks,
        __atomic_load_n(slot, __ATOMIC_ACQUIRE) == state->original,
        "private sendsig restored after owned sibling joined and hook drained");
    if (ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &state->route))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
    exchange.kernel_state = 0;
    if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    return result_from_checks(checks);
}

#endif /* typed private-vector callback owner */

static uint64_t ps5_iface_layout_signal(unsigned index, void *td,
                                       const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t proc, acts;
#if defined(PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET)
    if (index == PS5_CASE_KSIGINFO_KSI_ADDR_INDEX ||
        index == PS5_CASE_KSIGINFO_KSI_CODE_INDEX ||
        index == PS5_CASE_KSIGINFO_KSI_SIGNO_INDEX ||
        index == PS5_CASE_KSIGINFO_KSI_TRAPNO_INDEX)
        return ps5_signal_ksi_fixture(index, td, uap);
#endif
    if (index != PS5_CASE_SIGACTS_PS_MTX_INDEX)
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    if (!ps5_proc_thread_valid(&checks, td))
        return result_from_checks(checks);
    proc = ps5_proc_current_proc(&checks, td, uap);
    if (!proc)
        return result_from_checks(checks);
    /* Borrow the current process's live signal actions; never mutate a
     * disposition, take a lock, or dereference an external lock owner. */
    acts = ps5_proc_u64(proc, PS5_PROC_P_SIGACTS);
    if (iface_check(&checks, kernel_object(acts), "current sigacts is invalid"))
        ps5_proc_mutex(&checks, acts + PS5_CASE_SIGACTS_PS_MTX_FIELD_OFFSET);
    return result_from_checks(checks);
}
#endif
