/* Actual inline/live-object fixtures plus separately counted build-only proofs. */
#ifndef PS5_IFACE_FAMILY_INLINE_SEMANTICS_H
#define PS5_IFACE_FAMILY_INLINE_SEMANTICS_H
#include "function_misc.h"
#include "data_symbols.h"
#include "layout_entry.h"
#include "function_vm.h"

/* Compile-local only: actual production declarations, never PS5 runtime PASS. */
#include "../../../core/entry/lkl_keep.h"
#include "../../../core/entry/lease_internal.h"
#include "../../../core/entry/snap_kernel_internal.h"
#include "../../../core/frame/frame_uapi.h"
#include "../../../core/vec/vec_internal.h"
#include "../../../core/host/host_log_layout.h"
#include "../../../core/host/host_obj_layout.h"
#include "../../../core/host/host_timer_layout.h"
#include "../../../core/host/lkl_host.h"
#include "../../../core/include/lkl_vdso_abi.h"
#include "../../../core/mm/lkl_mm.h"
#include "../../../core/proc/ext_task_if.h"
#include "../../../core/vec/ext_user_if.h"
#include "../../../core/vec/vec_perf_layout.h"
#define LKI_COUNT_(field) + 1
_Static_assert(__builtin_offsetof(struct lkl_blob_header, reloc_off) == 112, "H_RELOC_OFF");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, reloc_count) == 120, "H_RELOC_COUNT");
_Static_assert(LKL_BLOB_MAGIC == 0x0045524F434C4B4CULL, "entry.S magic");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, version) == 8, "H_VERSION");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, relocated_base) == 152, "H_RELOCATED");
_Static_assert(LKL_BLOB_ALIGN == 16384u && LKL_CORE_ABI_VERSION == 2u, "entry.S constants");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, magic) == 0, "H_MAGIC");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, total_size) == 40, "H_TOTAL_SIZE");
_Static_assert(sizeof(struct lkl_blob_header) <= 512, "entry.S HDR_MIN is 512");
_Static_assert(__builtin_offsetof(struct lkl_blob_header, image_size) == 32, "H_IMAGE_SIZE");
_Static_assert(LKL_HOST_DEAD_FAULT == 3, "fault.c pad passes 3");
_Static_assert(__builtin_offsetof(struct lkl_keep, reloc_state) == 0, "entry.S gate word");
_Static_assert(sizeof(struct k_holdhist) == 8 + 2 * 8 * HIST_KINDS * HIST_BUCKETS + 5 * 8, "holdhist mirror");
_Static_assert(sizeof(struct k_peek) == 160, "peek mirror");
_Static_assert(sizeof(struct k_fault_profile) == 36 * 8, "fault_profile mirror");
_Static_assert(sizeof(struct k_guest_census) == 6 * 8 + 192 * LKL_SNAP_CENSUS_MAX, "guest_census mirror");
_Static_assert(sizeof(struct k_cpu_acct) == 33 * 8, "cpu_acct mirror");
_Static_assert(sizeof(struct fx_crtc) == 104, "drm_mode_crtc");
_Static_assert(sizeof(struct fx_fb_cmd) == 28, "drm_mode_fb_cmd");
_Static_assert(sizeof(struct fx_card_res) == 64, "drm_mode_card_res");
_Static_assert(sizeof(struct fx_gem_close) == 8, "drm_gem_close");
_Static_assert(sizeof(struct fx_modeinfo) == 68, "drm_mode_modeinfo");
_Static_assert(sizeof(struct fx_map_dumb) == 16, "drm_mode_map_dumb");
_Static_assert(sizeof(struct lkl_log_entry) == 128, "log entry is 128 bytes");
_Static_assert(sizeof(struct host_obj) == 32, "header keeps 16-byte payload alignment");
_Static_assert(sizeof(struct lkl_host_jb) <= sizeof(((struct lkl_jmp_buf *)0)->buf), "jmp buffer");
_Static_assert(HOST_MAX_TIMERS == 32u, "tm_due/tm_pending are sized 32");
_Static_assert(sizeof(struct lkl_trace_event) == 128, "lkl_trace_event layout");
_Static_assert(sizeof(struct lkl_snap_task) == 168, "lkl_snap_task layout");
_Static_assert(sizeof(lkl_u64) == 8 && sizeof(lkl_u32) == 4, "type widths");
_Static_assert(sizeof(struct lkl_blob_header) % 8 == 0, "header is u64 aligned");
_Static_assert(sizeof(struct lkl_snap_census_task) == 192, "lkl_snap_census_task layout");
_Static_assert(sizeof(void *) == 8, "LKL core ABI is LP64 only");
_Static_assert(sizeof(struct lkl_sys_ctl_args) == 16, "sysent arg slots");
_Static_assert(sizeof(struct lkl_ctl_console_args) == 48, "lkl_ctl_console_args layout");
_Static_assert(sizeof(struct lkl_reloc) == 16, "reloc entry");
_Static_assert(__builtin_offsetof(struct lkl_kimports, reserved) ==
               __builtin_offsetof(struct lkl_kimports, reserved0) + 4 + 8 * (0 LKL_KIMPORTS_REQUIRED(LKI_COUNT_) LKL_KIMPORTS_OPTIONAL(LKI_COUNT_) - 1),
               "LKL_KIMPORTS_REQUIRED/OPTIONAL must list every kimports field exactly once");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, basetime) == 32, "basetime");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, tsc_base) == 240, "arch_data");
_Static_assert(sizeof(struct lkl_vdso_data) == 272, "struct vdso_data + LKL arch data");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, tz_minuteswest) == 224, "tz");
_Static_assert(sizeof(struct lkl_mm_projection) == 48, "mirror of struct lkl_ext_user_projection");
_Static_assert(__builtin_offsetof(struct lkl_et_xstate, data) == 64, "xstate data offset");
_Static_assert(sizeof(struct lkl_et_lifecycle) == 40 + 25 * 8 && __builtin_offsetof(struct lkl_et_lifecycle, regs) == 40,
               "lifecycle");
_Static_assert(sizeof(struct lkl_et_wait_result) == 320, "wait result");
_Static_assert(sizeof(struct lkl_et_siginfo) == 40, "siginfo");
_Static_assert(__builtin_offsetof(struct lkl_vec_siginfo, address) == 32 && sizeof(struct lkl_vec_siginfo) == 40,
               "lkl_external_siginfo layout");
_Static_assert(sizeof(struct lkl_vec_segemu) == 32, "lkl_ext_user_segemu layout");
_Static_assert(sizeof(struct lkl_vec_regs) == 25 * 8, "lkl_ext_user_regs layout");
_Static_assert(sizeof(struct vec_perf_counters) == sizeof(((struct lkl_snap_perf *)0)->entries) + sizeof(((struct lkl_snap_perf *)0)->phase_sum) +
                   sizeof(((struct lkl_snap_perf *)0)->phase_max) + sizeof(((struct lkl_snap_perf *)0)->phase_hist), "perf layout");
#undef LKI_COUNT_

static uint64_t
ps5_inline_semantics_identity(uintptr_t observed, void *td)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_CURTHREAD(&checks, observed, (uintptr_t)td);
    return result_from_checks(checks);
}

static uint64_t
ps5_inline_counter(unsigned operation, unsigned field, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uint32_t before, entered, after;
    uintptr_t enter, leave;
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff), "valid balanced nesting context"))
        return result_from_checks(checks);
    if (operation == 0) {
        uint32_t observed = *(const volatile uint32_t *)((const uint8_t *)td + field);
        iface_check(&checks, observed == 0,
                     "user syscall thread is not an interrupt handler");
        return result_from_checks(checks);
    }
    if (operation == 1) {
        enter = uap[1] + PS5_BINDING_KIMPORTS_CRITICAL_ENTER_TEXT_OFFSET;
        leave = uap[1] + PS5_BINDING_KIMPORTS_CRITICAL_EXIT_TEXT_OFFSET;
    } else if (operation == 2) {
        enter = uap[1] + PS5_BINDING_HELPERS_SCHED_PIN_TEXT_OFFSET;
        leave = uap[1] + PS5_BINDING_HELPERS_SCHED_UNPIN_TEXT_OFFSET;
    } else {
        enter = uap[1] + PS5_BINDING_HELPERS_SPINLOCK_ENTER_TEXT_OFFSET;
        leave = uap[1] + PS5_BINDING_HELPERS_SPINLOCK_EXIT_TEXT_OFFSET;
    }
    before = *(const volatile uint32_t *)((const uint8_t *)td + field);
    ((void (*)(void))enter)();
    entered = *(const volatile uint32_t *)((const uint8_t *)td + field);
    /* Always balance before recording assertions or returning. */
    ((void (*)(void))leave)();
    after = *(const volatile uint32_t *)((const uint8_t *)td + field);
    IFACE_SHARED_CRITICAL_ENTER(&checks, entered == before + 1);
    IFACE_SHARED_CRITICAL_EXIT(&checks, after == before);
    return result_from_checks(checks);
}

static uint64_t
ps5_inline_links(unsigned operation, unsigned field, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t process, parent, head, walk, previous, next;
    unsigned steps;
    int found = 0, linked = 0;
    struct sx *lock;
    int (*try_shared)(struct sx *, const char *, int) =
        (int (*)(struct sx *, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_ALLPROC_TRY_SLOCK_TEXT_OFFSET);
    void (*unlock_shared)(struct sx *, const char *, int) =
        (void (*)(struct sx *, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_SX_SUNLOCK_TEXT_OFFSET);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff) &&
        kernel_object(uap[3]) && !(uap[3] & 0xfff), "valid live list context"))
        return result_from_checks(checks);
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object(process) &&
        *(const uint32_t *)(process + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "list target is the independent user getpid process"))
        return result_from_checks(checks);
    lock = (struct sx *)(uintptr_t)(uap[3] + (operation == 0 ?
        PS5_BINDING_SYMBOL_ALLPROC_LOCK_DATA_OFFSET : PS5_BINDING_SYMBOL_PROCTREE_LOCK_DATA_OFFSET));
    if (!iface_check(&checks, try_shared(lock, __FILE__, __LINE__) == 1,
                     "nonblocking list lock acquired"))
        return result_from_checks(checks);
    if (operation == 0) {
        head = uap[3] + PS5_BINDING_SYMBOL_ALLPROC_DATA_OFFSET;
        walk = *(const uintptr_t *)head;
        for (steps = 0; steps < 4096 && kernel_object(walk); steps++) {
            if (walk == process) { found = 1; break; }
            walk = *(const uintptr_t *)(walk + PS5_BINDING_INLINE_STRUCT_PROC_P_LIST_FIELD_OFFSET);
        }
        previous = *(const uintptr_t *)(process + field + 8);
        next = *(const uintptr_t *)(process + field);
        linked = kernel_object(previous) && *(const uintptr_t *)previous == process;
        if (next)
            linked = linked && kernel_object(next) &&
                *(const uintptr_t *)(next + PS5_BINDING_INLINE_STRUCT_PROC_P_LIST_FIELD_OFFSET + 8) == process + field;
        iface_check(&checks, found && linked,
                     "independent locked allproc traversal and reciprocal links contain caller");
    } else {
        parent = *(const uintptr_t *)(process + (operation == 1 ? field :
            PS5_BINDING_INLINE_STRUCT_PROC_P_PPTR_FIELD_OFFSET));
        if (iface_check(&checks, kernel_object(parent) && parent != process,
                         "live distinct process parent")) {
            head = parent + PS5_BINDING_INLINE_STRUCT_PROC_P_CHILDREN_FIELD_OFFSET;
            walk = *(const uintptr_t *)head;
            for (steps = 0; steps < 4096 && kernel_object(walk); steps++) {
                if (walk == process) { found = 1; break; }
                walk = *(const uintptr_t *)(walk + PS5_BINDING_INLINE_STRUCT_PROC_P_SIBLING_FIELD_OFFSET);
            }
            previous = *(const uintptr_t *)(process + PS5_BINDING_INLINE_STRUCT_PROC_P_SIBLING_FIELD_OFFSET + 8);
            linked = kernel_object(previous) && *(const uintptr_t *)previous == process;
            iface_check(&checks, found && linked,
                         "parent's independent live child chain contains calling process");
        }
        if (operation == 2) {
            head = process + field;
            walk = *(const uintptr_t *)head;
            iface_check(&checks, walk == 0 || (kernel_object(walk) &&
                *(const uintptr_t *)(walk + PS5_BINDING_INLINE_STRUCT_PROC_P_PPTR_FIELD_OFFSET) == process &&
                *(const uintptr_t *)(walk + PS5_BINDING_INLINE_STRUCT_PROC_P_SIBLING_FIELD_OFFSET + 8) == head),
                "live child-head has independent parent/back-link identity");
        } else if (operation == 3) {
            previous = *(const uintptr_t *)(process + field + 8);
            next = *(const uintptr_t *)(process + field);
            linked = kernel_object(previous) && *(const uintptr_t *)previous == process;
            if (next)
                linked = linked && kernel_object(next) &&
                    *(const uintptr_t *)(next + PS5_BINDING_INLINE_STRUCT_PROC_P_SIBLING_FIELD_OFFSET + 8) == process + field;
            iface_check(&checks, linked, "live sibling has independent reciprocal links");
        }
    }
    unlock_shared(lock, __FILE__, __LINE__);
    return result_from_checks(checks);
}

static uint64_t
ps5_iface_inline_semantics(unsigned index, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t observed;
    switch (index) {
    case PS5_CASE_DATA_INLINE_CORE_DEV_DEV_ENV_C_ASSEMBLY_7AB4EDD10524_INDEX:
    case PS5_CASE_DATA_INLINE_CORE_HOST_HOST_INTERNAL_H_ASSEMBLY_0DF39EF7E942_INDEX:
    case PS5_CASE_DATA_INLINE_CORE_VEC_VEC_INTERNAL_H_ASSEMBLY_0C8F8D82FE40_INDEX:
        if (!iface_check(&checks, kernel_object((uintptr_t)td), "valid invoking thread"))
            return result_from_checks(checks);
        __asm__ volatile("movq %%gs:(%1), %0" : "=r"(observed) :
            "r"((uintptr_t)PS5_BINDING_LOADER_CURTHREAD_FIELD_OFFSET));
        return ps5_inline_semantics_identity(observed, td);
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_INTR_NESTING_LEVEL_INDEX:
        return ps5_inline_counter(0, PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_INTR_NESTING_LEVEL_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_CRITNEST_INDEX:
        return ps5_inline_counter(1, PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_PINNED_INDEX:
        return ps5_inline_counter(2, PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_PINNED_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_MD_INDEX:
        return ps5_inline_counter(3, PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_MD_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_PROC_P_LIST_INDEX:
        return ps5_inline_links(0, PS5_CASE_DATA_INLINE_STRUCT_PROC_P_LIST_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_PROC_P_PPTR_INDEX:
        return ps5_inline_links(1, PS5_CASE_DATA_INLINE_STRUCT_PROC_P_PPTR_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_PROC_P_CHILDREN_INDEX:
        return ps5_inline_links(2, PS5_CASE_DATA_INLINE_STRUCT_PROC_P_CHILDREN_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_PROC_P_SIBLING_INDEX:
        return ps5_inline_links(3, PS5_CASE_DATA_INLINE_STRUCT_PROC_P_SIBLING_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_REALUCRED_INDEX:
        return ps5_misc_credential(td,
            (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_CRHOLD_TEXT_OFFSET),
            (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_CRFREE_TEXT_OFFSET));
    case PS5_CASE_DATA_INLINE_STRUCT_THREAD_TD_URETOFF_INDEX:
        if (!iface_check(&checks, kernel_object((uintptr_t)td), "valid invoking thread"))
            return result_from_checks(checks);
        ps5_entry_getpid(&checks, (uintptr_t)(uap[1] + PS5_BINDING_HELPERS_SYS_GETPID_TEXT_OFFSET), td, uap);
        return result_from_checks(checks);
    case PS5_CASE_DATA_INLINE_SIZEOF_CAP_RIGHTS_INDEX:
        return ps5_misc_rights((uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_CAP_RIGHTS_INIT_TEXT_OFFSET));
    case PS5_CASE_DATA_INLINE_STRUCT_NAMEIDATA_NI_VP_INDEX:
        return ps5_io_nameidata(td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_VNODE_V_TYPE_INDEX:
        return ps5_io_nameidata(td, uap);
    case PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_FLAGS_INDEX:
        return ps5_vm_page_fields(uap, PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET,
            PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET,
            PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_FLAGS_FIELD_OFFSET,
            PS5_BINDING_LOADER_PG_ZERO_VALUE);
    case PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_WIRE_COUNT_INDEX:
        return ps5_vm_page_fields(uap, PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET,
            PS5_CASE_DATA_INLINE_STRUCT_VM_PAGE_WIRE_COUNT_FIELD_OFFSET, 0, 0);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
}
#endif
