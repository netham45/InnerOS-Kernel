/* Live entry objects and independently observed owned syscall/fault callbacks. */
#ifndef PS5_IFACE_FAMILY_LAYOUT_ENTRY_H
#define PS5_IFACE_FAMILY_LAYOUT_ENTRY_H
#include "layout_proc_thread.h"
#include "function_misc.h"
#include "layout_signal.h"
struct thread; struct syscall_args;

/* Never invoke a mutable process-vector pointer; compare to the typed
 * independently bound native implementation instead. */
/* On 10.60 the sysent / sysentvec slots hold CFI thunks (`e9 rel32` jumps), not the function entries the survey types.
 * Console 2026-11-19 (diag-getpid-bytes `e9 f3 e1 03 00` at TEXT+0x2b6a38 -> TEXT+0x2f4c30 = typed sys_getpid):
 * the slot may equal the typed function OR its thunk. Thunk offsets are read-only observations of the live slots
 * (sysent[20].sy_call, sv_fetch_syscall_args, sv_set_syscall_retval); no kernel text byte is read here. */
#define PS5_THUNK_SYS_GETPID_OFFSET ps5_iface_value(PS5_FW_PS5_FUNC_THUNK_SYS_GETPID_OFFSET)
#define PS5_THUNK_FETCH_SYSCALL_ARGS_OFFSET ps5_iface_value(PS5_FW_PS5_FUNC_FETCH_SYSCALL_ARGS_THUNK)
#define PS5_THUNK_SET_SYSCALL_RETVAL_OFFSET ps5_iface_value(PS5_FW_PS5_FUNC_THUNK_SET_SYSCALL_RETVAL_OFFSET)
static int
ps5_entry_native_target(uintptr_t observed, uintptr_t expected)
{
    return observed == expected;
}
static int
ps5_entry_native_target_thunk(uintptr_t observed, uintptr_t expected, uintptr_t text_base, uint64_t thunk_offset)
{
    return ps5_entry_native_target(observed, expected) || observed == text_base + thunk_offset;
}
/* A zero flags value alone cannot distinguish the flags word from narg=0.
 * The 677 vector instead probes syscall3, whose independently qualified
 * narg=3 differs from its zero flags word. */
static int
ps5_entry_flag_matches(uint32_t observed_flags, uint32_t expected_flags,
                       uint32_t observed_narg, uint32_t expected_narg)
{
    return observed_flags == expected_flags && observed_narg == expected_narg &&
        observed_flags != observed_narg;
}
static int
ps5_entry_return_offset(struct iface_checks *checks)
{
    return iface_check(checks,
        PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET ==
            PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET,
        "native return union agrees with independently typed retval field");
}


static int
ps5_entry_objects(struct iface_checks *checks, void *td, const uint64_t uap[6],
                  uintptr_t *frame, uintptr_t *vector, uintptr_t *table)
{
    uintptr_t process;
    if (!iface_check(checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff), "valid invoking entry context"))
        return 0;
    /* Prove the native frame is entirely inside this caller's live kernel
     * stack before a single frame read, copy or mutation. */
    if (!ps5_proc_thread_valid(checks, td) ||
        !ps5_proc_stack(checks, td, PS5_PROC_TD_KSTACK,
                        PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB) ||
        !ps5_entry_return_offset(checks))
        return 0;
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(checks, kernel_object(process), "live invoking process"))
        return 0;
    if (!iface_check(checks, uap[4] != 0 &&
        *(const uint32_t *)(process + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "process PID agrees with independent user getpid"))
        return 0;
    *frame = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET);
    *vector = *(const uintptr_t *)(process +
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
    if (!iface_check(checks, kernel_object(*frame) && kernel_object(*vector),
                     "live user frame and process vector"))
        return 0;
    *table = *(const uintptr_t *)(*vector +
        PS5_BINDING_KABI_OFFSET_SYSENTVEC_SV_TABLE_FIELD_OFFSET);
    return iface_check(checks, kernel_object(*table), "live process syscall table");
}

struct ps5_entry_output {
    uint64_t before;
    uint64_t words[11];
    uint64_t after;
};

static int
ps5_entry_fetch(struct iface_checks *checks, void *td, const uint64_t uap[6],
                uintptr_t frame, struct ps5_entry_output *out)
{
    const uint64_t guard = 0x549ea6d83bf017c2ULL;
    uint64_t saved[2];
    int valid;
    unsigned n;
    int error;
    int (*fetch)(struct thread *, struct syscall_args *) =
        (int (*)(struct thread *, struct syscall_args *))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_NATIVE_FETCH_SYSCALL_ARGS_TEXT_OFFSET);
    if (!iface_check(checks, *(const uint64_t *)(frame +
        PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RAX_FIELD_OFFSET) == 504,
        "fetch fixture entered via independent syscall 504"))
        return 0;
    out->before = out->after = guard;
    for (n = 0; n < 11; n++)
        out->words[n] = 0xa5a5a5a5a5a5a5a5ULL;
    saved[0] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
    saved[1] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t));
    error = fetch(td, (void *)out->words);
    valid = iface_check(checks, error == 0 && out->before == guard &&
        out->after == guard, "real fetch succeeds within owned guarded output");
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET) = saved[0];
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t)) = saved[1];
    return valid;
}

static void
ps5_entry_getpid(struct iface_checks *checks, uintptr_t subject, void *td,
                 const uint64_t uap[6])
{
    uint64_t saved[2], returned;
    int error;
    if (!ps5_proc_thread_valid(checks, td) ||
        !ps5_proc_stack(checks, td, PS5_PROC_TD_KSTACK,
                        PS5_PROC_TD_PAGES, PS5_PROC_TD_PCB) ||
        !ps5_entry_return_offset(checks))
        return;
    saved[0] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
    saved[1] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t));
    error = ((int (*)(struct thread *, void *))subject)(td, NULL);
    returned = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
    iface_check(checks, error == 0 && returned == uap[4],
        "actual native getpid agrees with independent user getpid");
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET) = saved[0];
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t)) = saved[1];
}

static void
ps5_entry_retval(struct iface_checks *checks, void *td, uintptr_t frame,
                 const uint64_t uap[6])
{
    uint64_t saved[PS5_BINDING_KABI_SIZE_TRAPFRAME_VALUE / sizeof(uint64_t)], returns[2];
    unsigned n;
    void (*set)(struct thread *, int) = (void (*)(struct thread *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_NATIVE_SET_SYSCALL_RETVAL_TEXT_OFFSET);
    int error;
    /* The invoking thread owns its own complete frame and return union. */
    for (n = 0; n < sizeof(saved) / sizeof(saved[0]); n++) saved[n] = ((const uint64_t *)frame)[n];
    returns[0] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
    returns[1] = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t));
    error = ((int (*)(struct thread *, void *))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_SYS_GETPID_TEXT_OFFSET))(td, NULL);
    if (iface_check(checks, error == 0 &&
        *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET) == uap[4],
        "native getpid produced independent user-observed PID")) {
        set(td, 0);
        iface_check(checks,
            *(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RAX_FIELD_OFFSET) == uap[4] &&
            (*(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RFLAGS_FIELD_OFFSET) & 1) == 0,
            "native retval setter materializes real getpid in user frame");
        set(td, 22);
        iface_check(checks,
            *(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RAX_FIELD_OFFSET) == 22 &&
            (*(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RFLAGS_FIELD_OFFSET) & 1) != 0,
            "native retval setter materializes independent error and carry");
    }
    for (n = 0; n < sizeof(saved) / sizeof(saved[0]); n++) ((uint64_t *)frame)[n] = saved[n];
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET) = returns[0];
    *(uint64_t *)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET + sizeof(uint64_t)) = returns[1];
}

static uint64_t
ps5_entry_probe(unsigned operation, unsigned field, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_entry_output out;
    uintptr_t frame, vector, table, callp, observed, expected;
    uint32_t size;
    unsigned n;
    if (!ps5_entry_objects(&checks, td, uap, &frame, &vector, &table))
        return result_from_checks(checks);
    size = *(const uint32_t *)(vector +
        PS5_BINDING_KABI_OFFSET_SYSENTVEC_SV_SIZE_FIELD_OFFSET);
    if (!iface_check(&checks, size > 504 && size <= 1024,
                     "actual syscall 504 lies inside bounded live vector"))
        return result_from_checks(checks);
    if (operation <= 5 || operation == 9 || operation == 13) {
        if (!ps5_entry_fetch(&checks, td, uap, frame, &out))
            return result_from_checks(checks);
        callp = out.words[1];
        if (!iface_check(&checks, kernel_object(callp), "fetch returned a real sysent entry"))
            return result_from_checks(checks);
        if (operation == 0) {
            const uint64_t *args = (const void *)((const uint8_t *)out.words + field);
            for (n = 0; n < 6; n++)
                iface_check(&checks, args[n] == uap[n], "fetched argument equals independent syscall register input");
        } else if (operation == 1) {
            observed = *(const uintptr_t *)((const uint8_t *)out.words + field);
            iface_check(&checks, observed == table + 504u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE,
                         "fetched callp identifies independently indexed live entry");
        } else if (operation == 2) {
            iface_check(&checks, *(const uint32_t *)((const uint8_t *)out.words + field) == 504,
                         "fetched code equals actual syscall504");
        } else if (operation == 3) {
            iface_check(&checks, *(const uint32_t *)((const uint8_t *)out.words + field) ==
                *(const uint32_t *)callp && *(const uint32_t *)callp <= 6,
                "fetched narg agrees with independently consumed live entry");
        } else if (operation == 4) {
            iface_check(&checks, *(const uint32_t *)(callp + field) ==
                *(const uint32_t *)((const uint8_t *)out.words + PS5_BINDING_KABI_OFFSET_SYSCALL_ARGS_NARG_FIELD_OFFSET),
                "live sy_narg agrees with real producer output");
        } else if (operation == 5) {
            uint32_t observed_size = *(const uint32_t *)(vector + field);
            iface_check(&checks, observed_size > 504 && observed_size <= 1024 &&
                callp >= table && callp < table + (uintptr_t)observed_size * PS5_BINDING_KABI_SIZE_SYSENT_VALUE,
                "live size contains independently fetched actual syscall entry");
        } else if (operation == 9) {
            observed = *(const uintptr_t *)(vector + field);
            iface_check(&checks, observed == table && callp == observed + 504u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE,
                         "sv_table indexes the actual producer's independently returned callp");
        } else if (operation == 13) {
            iface_check(&checks, callp >= table && (callp - table) / PS5_BINDING_KABI_SIZE_SYSENT_VALUE == 504u &&
                (callp - table) % PS5_BINDING_KABI_SIZE_SYSENT_VALUE == 0,
                "live producer's real array stride matches operational sysent extent");
        }
    } else if (operation == 6 || operation == 7) {
        observed = *(const uintptr_t *)(table + 20u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE +
            (operation == 6 ? field : PS5_BINDING_KABI_OFFSET_SYSENT_SY_CALL_FIELD_OFFSET));
        expected = uap[1] + PS5_BINDING_HELPERS_SYS_GETPID_TEXT_OFFSET;
        if (iface_check(&checks, ps5_entry_native_target_thunk(observed, expected, uap[1], PS5_THUNK_SYS_GETPID_OFFSET),
                         "getpid entry targets independently bound native implementation"))
            ps5_entry_getpid(&checks, expected, td, uap);
        if (operation == 7)
            iface_check(&checks, *(const uint32_t *)(table + 20u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE + field) == PS5_BINDING_KABI_CONSTANT_SY_THR_STATIC_VALUE,
                         "real built-in getpid entry retains static thread count");
    } else if (operation == 14) {
        uint32_t flags, narg, expected_flags, expected_narg;
        uintptr_t probe;
        if (size == PS5_BINDING_HELPERS_SYSENT_VECTOR_SIZE_734_VALUE) {
            probe = table + 20u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE;
            expected_flags = PS5_BINDING_HELPERS_SYS_GETPID_SY_FLAGS_734_VALUE;
            expected_narg = 0;
        } else if (size == PS5_BINDING_HELPERS_SYSENT_VECTOR_SIZE_677_VALUE) {
            probe = table + PS5_BINDING_HELPERS_SYSENT_677_FLAGS_PROBE_INDEX_VALUE *
                PS5_BINDING_KABI_SIZE_SYSENT_VALUE;
            expected_flags = PS5_BINDING_HELPERS_SYS_GETPID_SY_FLAGS_677_VALUE;
            expected_narg = PS5_BINDING_HELPERS_SYSENT_677_FLAGS_PROBE_NARG_VALUE;
        } else {
            iface_check(&checks, 0,
                "native vector has no independently established flags discriminator");
            return result_from_checks(checks);
        }
        flags = *(const uint32_t *)(probe + field);
        narg = *(const uint32_t *)(probe +
            PS5_BINDING_KABI_OFFSET_SYSENT_SY_NARG_FIELD_OFFSET);
        expected = uap[1] + PS5_BINDING_HELPERS_SYS_GETPID_TEXT_OFFSET;
        observed = *(const uintptr_t *)(table +
            20u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE +
            PS5_BINDING_KABI_OFFSET_SYSENT_SY_CALL_FIELD_OFFSET);
        if (iface_check(&checks,
            ps5_entry_flag_matches(flags, expected_flags, narg, expected_narg) &&
            ps5_entry_native_target_thunk(observed, expected, uap[1], PS5_THUNK_SYS_GETPID_OFFSET),
            "independent native vector flags probe rejects neighboring narg field"))
            ps5_entry_getpid(&checks, expected, td, uap);
    } else if (operation == 8) {
        observed = *(const uint64_t *)(vector + field);
        iface_check(&checks, observed != 0 && observed <= (1ULL << 47) &&
            *(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RIP_FIELD_OFFSET) < observed &&
            *(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_RSP_FIELD_OFFSET) < observed,
            "live maxuser contains independently captured user code and stack below x86 canonical boundary");
    } else if (operation == 10 || operation == 11) {
        observed = *(const uintptr_t *)(vector + field);
        expected = uap[1] + (operation == 10 ?
            PS5_BINDING_HELPERS_NATIVE_FETCH_SYSCALL_ARGS_TEXT_OFFSET :
            PS5_BINDING_HELPERS_NATIVE_SET_SYSCALL_RETVAL_TEXT_OFFSET);
        if (iface_check(&checks, ps5_entry_native_target_thunk(observed, expected, uap[1], operation == 10 ?
                             PS5_THUNK_FETCH_SYSCALL_ARGS_OFFSET : PS5_THUNK_SET_SYSCALL_RETVAL_OFFSET),
                         "live callback resolves to independently typed native implementation")) {
            if (operation == 10)
                (void)ps5_entry_fetch(&checks, td, uap, frame, &out);
            else
                ps5_entry_retval(&checks, td, frame, uap);
        }
    } else if (operation == 12) {
        uint32_t flags = *(const uint32_t *)(vector + field);
        iface_check(&checks, (flags & 0xff) == 9 && (flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) != 0 &&
            *(const uint64_t *)(frame + PS5_BINDING_KABI_OFFSET_TRAPFRAME_TF_CS_FIELD_OFFSET) == PS5_BINDING_KABI_CONSTANT_UCODESEL_VALUE,
            "live vector advertises FreeBSD LP64 consistently with independent user execution selector");
    }
    return result_from_checks(checks);
}
/* The separately proven signal observer chains the stock native sendsig
 * implementation. Check this case's own typed slot before using its real
 * sibling #PF and user-mcontext trap-number oracle. */
static uint64_t
ps5_entry_sendsig_callback(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    if (!iface_check(&checks,
        PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SENDSIG_FIELD_OFFSET ==
            PS5_BINDING_HELPERS_SYSENTVEC_SENDSIG_CALLBACK_FIELD_OFFSET,
        "typed entry sendsig slot agrees with independent callback installer"))
        return result_from_checks(checks);
    return ps5_signal_ksi_fixture(PS5_CASE_KSIGINFO_KSI_TRAPNO_INDEX, td, uap);
}


static uint64_t
ps5_iface_layout_entry(unsigned index, void *td, const uint64_t uap[6])
{
    switch (index) {
    case PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_ARGS_INDEX:
        return ps5_entry_probe(0, PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_ARGS_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_CALLP_INDEX:
        return ps5_entry_probe(1, PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_CALLP_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_CODE_INDEX:
        return ps5_entry_probe(2, PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_CODE_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_NARG_INDEX:
        return ps5_entry_probe(3, PS5_CASE_DATA_KABI_OFFSET_SYSCALL_ARGS_NARG_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_NARG_INDEX:
        return ps5_entry_probe(4, PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_NARG_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_CALL_INDEX:
        return ps5_entry_probe(6, PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_CALL_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_FLAGS_INDEX:
        return ps5_entry_probe(14, PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_FLAGS_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_THRCNT_INDEX:
        return ps5_entry_probe(7, PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_THRCNT_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_MAXUSER_INDEX:
        return ps5_entry_probe(8, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_MAXUSER_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_TABLE_INDEX:
        return ps5_entry_probe(9, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_TABLE_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_INDEX:
        return ps5_entry_probe(10, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SET_SYSCALL_RETVAL_INDEX:
        return ps5_entry_probe(11, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SET_SYSCALL_RETVAL_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FLAGS_INDEX:
        return ps5_entry_probe(12, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FLAGS_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SIZE_INDEX:
        return ps5_entry_probe(5, PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SIZE_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SENDSIG_INDEX:
        return ps5_entry_sendsig_callback(td, uap);
    case PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_TRAP_INDEX:
        return ps5_misc_clone_callback(4,
            PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_TRAP_FIELD_OFFSET, td, uap);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
}
#endif
