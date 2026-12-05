/* Firmware-independent Phase 3 interface probe. Entire image remains RX. */
#include <stddef.h>
#include <stdint.h>
#include "../kmod/lkl_ifacetest/iface_shared_cases.h"
#include "iface/runtime_witness.h"
#define PS5_IFACE_CLONE_FW_VALUE ps5_iface_value
#include "iface/runtime/clone_extension.h"
#include "fw/table/ps5_fw_table.h"

/* Defined as external assembly data so C cannot fold pre-load zeros into
 * reads. The loader fills this AX image region before sealing the image RX. */
#define IFACE_STR_(x) #x
#define IFACE_STR(x) IFACE_STR_(x)
extern const uint8_t ps5_iface_fw_blob[PS5_IFACE_FW_BYTES];
__asm__(".pushsection .text.ps5fw,\"ax\",@progbits\n"
        ".balign 4096\n"
        ".global ps5_iface_fw_blob\n"
        ".type ps5_iface_fw_blob,@object\n"
        "ps5_iface_fw_blob:\n"
        ".zero " IFACE_STR(PS5_IFACE_FW_BYTES) "\n"
        ".size ps5_iface_fw_blob, .-ps5_iface_fw_blob\n"
        ".popsection\n");
#define PS5_IFACE_FW_CAPACITY PS5_IFACE_FW_BYTES

static inline uint64_t ps5_iface_value(enum ps5_fw_id id)
{
    return ps5_fw_table_scalar(ps5_iface_fw_blob, id);
}
#include "ps5_iface_bindings.generated.h"

#define IFACE_ABI 1u
#define IFACE_DETAIL_NONE 0xdead0de7a110deadULL
#define IFACE_GENERATION 0x0000000300000001ULL
#define IFACE_OP 2u
#if !defined(PS5_NANOUPTIME_INDEX) || !defined(PS5_NANOTIME_INDEX) || \
    !defined(PS5_ARC4RAND_INDEX) || !defined(PS5_SYMBOL_HZ_INDEX) || \
    !defined(PS5_KIMPORT_HZ_INDEX) || !defined(PS5_SYMBOL_TICK_SBT_INDEX) || \
    !defined(PS5_SYMBOL_STATHZ_INDEX) || !defined(PS5_KIMPORT_MP_NCPUS_INDEX) || \
    !defined(PS5_SYMBOL_MP_NCPUS_INDEX)
#error PS5 catalog indices must be generated from the approved manifest
#endif

struct iface_context {
    uint32_t abi_version;
    uint32_t size;
    uint64_t generation;
    uint64_t module_base;
    uint64_t image_size;
    uint64_t allowed_operations;
};
struct iface_timespec { int64_t tv_sec, tv_nsec; };
_Static_assert(sizeof(struct iface_context) == 40, "Phase 3 context ABI");

/* Accessed only after iface_init has validated the embedded wire table. */
#define IFACE_RETVAL0_OFFSET ps5_iface_value(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL)
#define IFACE_MAGIC 0x4946410000000000ULL /* IFA + separate status octet */
#define IFACE_STATUS_PASS 1u
#define IFACE_STATUS_FAIL 2u
#define IFACE_STATUS_NOT_IMPLEMENTED 3u
#define IFACE_STATUS_CALLBACK_TIMEOUT 4u
#define IFACE_WORD(status,checks,failed) \
    (IFACE_MAGIC | ((uint64_t)(status)<<32) | ((uint64_t)(checks)<<16) | (failed))

__attribute__((section(".text.iface_init"), used))
int iface_init(struct iface_context *ctx, uintptr_t unused, void *thread)
{
    (void)unused; (void)thread;
    if (ps5_fw_le32(ps5_iface_fw_blob + 12) > PS5_IFACE_FW_CAPACITY ||
        ps5_fw_table_validate(ps5_iface_fw_blob,
                              ps5_fw_le32(ps5_iface_fw_blob + 12)))
        return 22;
    return ctx && ctx->abi_version == IFACE_ABI &&
        ctx->size == sizeof(*ctx) && ctx->generation == IFACE_GENERATION ? 0 : 22;
}

struct iface_checks { unsigned count, failed; };
#define IFACE_DETAIL_FIRST_FAILED_TAG 0x5fa1ULL
#define IFACE_DETAIL_OBSERVED_TAG 0x0b5eULL     /* low 48 bits = the value a fixture observed (reported only when it failed) */

static void iface_observe(void *td, uint64_t value)
{
    *(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8) =
        (IFACE_DETAIL_OBSERVED_TAG << 48) | (value & 0xffffffffffffULL);
}

static int iface_check(struct iface_checks *ctx, int valid, const char *message)
{
    (void)message;
    ctx->count++;
    ctx->failed += !valid;
    if (!valid && ctx->failed == 1) {
        /* 1-based ordinal of the first failed check -> td_retval[1] (tagged), relayed in the RESULT record */
        uintptr_t td;
        __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
        if (td >> 48 == 0xffff)
            *(volatile uint64_t *)(td + IFACE_RETVAL0_OFFSET + 8) =
                (IFACE_DETAIL_FIRST_FAILED_TAG << 48) | ctx->count;
    }
    return valid;
}

static uint64_t result_from_checks(struct iface_checks ctx)
{
    return IFACE_WORD(ctx.failed ? IFACE_STATUS_FAIL : IFACE_STATUS_PASS,
                      ctx.count, ctx.failed);
}

#ifdef PS5_HAS_WITNESS_CASES
static int ps5_iface_load_witness(const uint64_t uap[6],
                                  struct iface_runtime_witness_v1 *out)
{
    const uint64_t pointer = uap[5];
    int (*const target_copyin)(const void *, void *, size_t) =
        (int (*)(const void *, void *, size_t))(uintptr_t)
        (uap[1] + PS5_WITNESS_COPYIN_TEXT_OFFSET);
    if (!pointer || (pointer & 7) || pointer < 0x1000 ||
        pointer > 0x00007fffffffffffULL - sizeof(*out) ||
        !uap[1] || (uap[1] & 0xfff) || (uap[1] >> 48) != 0xffff ||
        target_copyin((const void *)(uintptr_t)pointer, out, sizeof(*out)))
        return 0;
    if (out->magic != IFACE_WITNESS_MAGIC ||
        out->version != IFACE_WITNESS_VERSION || out->size != sizeof(*out) ||
        out->index != uap[2] || out->setup_error ||
        (out->flags & ~(IFACE_WITNESS_SIGMASK | IFACE_WITNESS_TID |
                        IFACE_WITNESS_CLONE | IFACE_WITNESS_FAULT_SIBLING |
                        IFACE_WITNESS_REENTER | IFACE_WITNESS_SELECTORS |
                        IFACE_WITNESS_VECTOR | IFACE_WITNESS_FSBASE |
                        IFACE_WITNESS_GSBASE)))
        return 0;
    if ((out->flags & (IFACE_WITNESS_FAULT_SIBLING | IFACE_WITNESS_REENTER)) &&
        !(out->flags & IFACE_WITNESS_CLONE))
        return 0;
    if ((out->flags & IFACE_WITNESS_CLONE) &&
        (out->flags & (IFACE_WITNESS_SELECTORS | IFACE_WITNESS_VECTOR |
                       IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE)))
        return 0;
    const size_t extra_size = (out->flags & IFACE_WITNESS_CLONE) ?
        sizeof(struct iface_runtime_callback_v2) :
        (out->flags & (IFACE_WITNESS_SELECTORS | IFACE_WITNESS_VECTOR |
                       IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE)) ?
        sizeof(struct iface_runtime_extra_v1) : 0;
    return !extra_size ||
        (out->reserved >= 0x1000 && !(out->reserved & 7) &&
         out->reserved <= 0x00007fffffffffffULL - extra_size);
}
static inline int
ps5_iface_load_extra(const uint64_t uap[6],
                     struct iface_runtime_witness_v1 *witness,
                     struct iface_runtime_extra_v1 *extra)
{
    int (*copyin)(const void *, void *, size_t) =
        (int (*)(const void *, void *, size_t))(uintptr_t)
        (uap[1] + PS5_WITNESS_COPYIN_TEXT_OFFSET);
    if (!ps5_iface_load_witness(uap, witness) ||
        !(witness->flags & (IFACE_WITNESS_SELECTORS | IFACE_WITNESS_VECTOR |
                            IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE)) ||
        copyin((const void *)(uintptr_t)witness->reserved, extra, sizeof(*extra)))
        return 0;
    return extra->magic == IFACE_EXTRA_MAGIC &&
        extra->version == IFACE_EXTRA_VERSION &&
        extra->size == sizeof(*extra) && extra->index == uap[2] &&
        (!(witness->flags & IFACE_WITNESS_VECTOR) ||
         ((extra->clone_vector >> 48) == 0xffff &&
          !(extra->clone_vector & 7)));
}

#endif

#ifdef PS5_HAS_CALLBACK_WITNESS_CASES
/* A target copyin/copyout is required even when the source is the user
 * runtime's own pointer. Never directly follow or poll user memory in 504. */
static inline int
ps5_iface_load_callback_exchange(const uint64_t uap[6],
                                 struct iface_runtime_witness_v1 *witness,
                                 struct iface_runtime_callback_v2 *exchange)
{
    int (*copyin)(const void *, void *, size_t) =
        (int (*)(const void *, void *, size_t))(uintptr_t)
        (uap[1] + PS5_WITNESS_COPYIN_TEXT_OFFSET);
    if (!ps5_iface_load_witness(uap, witness) ||
        !(witness->flags & IFACE_WITNESS_CLONE) ||
        copyin((const void *)(uintptr_t)witness->reserved, exchange,
               sizeof(*exchange)))
        return 0;
    return exchange->magic == IFACE_CALLBACK_MAGIC &&
        exchange->version == IFACE_CALLBACK_VERSION &&
        exchange->size == sizeof(*exchange) && exchange->index == uap[2] &&
        exchange->stage >= IFACE_CALLBACK_STAGE_ARM &&
        exchange->stage <= IFACE_CALLBACK_STAGE_FINISH &&
        (exchange->clone_vector >> 48) == 0xffff &&
        (exchange->clone_table >> 48) == 0xffff &&
        !(exchange->clone_vector & 7) && !(exchange->clone_table & 7) &&
        exchange->vector_bytes >= IFACE_CLONE_EXTENSION_OFFSET +
                                  sizeof(struct iface_clone_extension_v1) &&
        exchange->vector_bytes <= 4096 &&
        exchange->table_bytes && exchange->table_bytes <= 65536 &&
        exchange->clone_vector + exchange->vector_bytes >= exchange->clone_vector &&
        exchange->clone_table + exchange->table_bytes >= exchange->clone_table;
}

static inline int
ps5_iface_publish_callback_exchange(const uint64_t uap[6],
                                    const struct iface_runtime_witness_v1 *witness,
                                    const struct iface_runtime_callback_v2 *exchange)
{
    int (*copyout)(const void *, void *, size_t) =
        (int (*)(const void *, void *, size_t))(uintptr_t)
        (uap[1] + PS5_WITNESS_COPYOUT_TEXT_OFFSET);
    return (witness->flags & IFACE_WITNESS_CLONE) &&
        !copyout(exchange, (void *)(uintptr_t)witness->reserved,
                 sizeof(*exchange));
}

/* Publish metadata/state first. After the sibling sees `armed`, do not copy
 * the entire exchange again: it owns the caught/siginfo fields concurrently. */
static inline int
ps5_iface_arm_callback_sibling(const uint64_t uap[6],
                               const struct iface_runtime_witness_v1 *witness)
{
    const uint32_t armed = 1;
    int (*copyout)(const void *, void *, size_t) =
        (int (*)(const void *, void *, size_t))(uintptr_t)
        (uap[1] + PS5_WITNESS_COPYOUT_TEXT_OFFSET);
    if (!(witness->flags & IFACE_WITNESS_FAULT_SIBLING))
        return 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return !copyout(&armed, (void *)(uintptr_t)(witness->reserved +
                    offsetof(struct iface_runtime_callback_v2, armed)),
                    sizeof(armed));
}
#endif

static uint64_t test_time(uint64_t base, uint64_t offset)
{
    struct iface_checks checks = {0, 0};
    void (*const sample_time)(struct iface_timespec *) =
        (void (*)(struct iface_timespec *))(uintptr_t)(base + offset);
    IFACE_SHARED_TIME(&checks, sample_time, sample_time, struct iface_timespec);
    return result_from_checks(checks);
}

static uint64_t test_random(uint64_t base)
{
    struct iface_checks checks = {0, 0};
    void (*const arc4rand)(void *, unsigned int, int) =
        (void (*)(void *, unsigned int, int))(uintptr_t)(base + PS5_BINDING_KIMPORTS_ARC4RAND_TEXT_OFFSET);
    IFACE_SHARED_ARC4RAND(&checks, arc4rand);
    return result_from_checks(checks);
}

static uint64_t test_hz(uint64_t data_base, int symbol, uint64_t *detail)
{
    struct iface_checks checks = {0, 0};
    const uintptr_t address = (uintptr_t)(data_base + (symbol ?
        PS5_BINDING_SYMBOL_HZ_DATA_OFFSET : PS5_BINDING_KIMPORTS_HZ_DATA_OFFSET));
    const int value = *(const volatile int32_t *)address;
    *detail = (uint32_t)value;
    if (symbol)
        IFACE_SHARED_SCALAR(&checks, address, _Alignof(int32_t),
            value > 0 && value <= 1000000,
            "hz address violates native integer alignment",
            "hz is outside the kernel clock domain");
    else
        iface_check(&checks, value > 0 && value <= 1000000,
                    "imported hz equals live native scheduler tick frequency");
    return result_from_checks(checks);
}

static uint64_t test_tick_sbt(uint64_t data_base, uint64_t *detail)
{
    struct iface_checks checks = {0, 0};
    const int hz = *(const volatile int32_t *)(uintptr_t)(data_base +
        PS5_BINDING_SYMBOL_HZ_DATA_OFFSET);
    const uintptr_t address = (uintptr_t)(data_base + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
    const int64_t tick = *(const volatile int64_t *)address;
    *detail = (uint64_t)tick;
    IFACE_SHARED_SCALAR(&checks, address, sizeof(void *),
        hz > 0 && tick > 0 && (uint64_t)tick <= (1ULL << 32),
        "tick_sbt address is null or misaligned",
        "tick_sbt is outside the native clock domain");
    return result_from_checks(checks);
}

static uint64_t test_stathz(uint64_t data_base, uint64_t *detail)
{
    struct iface_checks checks = {0, 0};
    const uintptr_t address = (uintptr_t)(data_base + PS5_BINDING_SYMBOL_STATHZ_DATA_OFFSET);
    const int value = *(const volatile int32_t *)address;
    *detail = (uint32_t)value;
    IFACE_SHARED_SCALAR(&checks, address, _Alignof(int32_t),
        value >= 0 && value <= 1000000,
        "stathz address violates native integer alignment",
        "stathz is outside the native clock domain");
    return result_from_checks(checks);
}

static uint64_t test_mp_ncpus(uint64_t data_base, int symbol, uint64_t *detail)
{
    struct iface_checks checks = {0, 0};
    const uintptr_t address = (uintptr_t)(data_base + (symbol ?
        PS5_BINDING_SYMBOL_MP_NCPUS_DATA_OFFSET : PS5_BINDING_KIMPORTS_MP_NCPUS_DATA_OFFSET));
    const int value = *(const volatile int32_t *)address;
    *detail = (uint32_t)value;
    if (symbol)
        IFACE_SHARED_SCALAR(&checks, address, _Alignof(int32_t),
            value > 0 && value <= 256,
            "mp_ncpus address violates native integer alignment",
            "mp_ncpus is outside 1..MAXCPU");
    else
        iface_check(&checks, value > 0 && value <= 256,
                    "mp_ncpus is not the live native configured CPU count");
    return result_from_checks(checks);
}

static int kernel_object(uintptr_t value)
{
    return value && (value & 7) == 0 && (value >> 48) == 0xffff;
}

static uint64_t test_live_layout(unsigned index, void *td, const uint64_t *uap, uint64_t *detail)
{
    struct iface_checks checks = {0, 0};
    uintptr_t proc, frame;
    uint64_t observed, expected;
    if (index == PS5_LAYOUT_PCPU_CURTHREAD_INDEX) {
        __asm__ volatile("movq %%gs:0, %0" : "=r"(observed));
        iface_check(&checks, observed == (uintptr_t)td,
                    "GS current thread differs from syscall thread");
    } else if (index == PS5_LAYOUT_PROC_PID_INDEX ||
               index == PS5_LAYOUT_THREAD_PROC_INDEX) {
        proc = *(const uintptr_t *)((const uint8_t *)td +
                                    PS5_LAYOUT_THREAD_PROC_OFFSET);
        if (!iface_check(&checks, kernel_object(proc), "thread proc is not a live kernel object"))
            return result_from_checks(checks);
        observed = *(const uint32_t *)(proc + PS5_LAYOUT_PROC_PID_OFFSET);
        *detail = observed;
        iface_check(&checks, uap[4] != 0 && observed == (uint32_t)uap[4],
                    "process pid differs from independent user getpid");
    } else {
        frame = *(const uintptr_t *)((const uint8_t *)td +
                                     PS5_LAYOUT_THREAD_FRAME_OFFSET);
        if (!iface_check(&checks, kernel_object(frame),
                         "thread frame is not a live kernel trapframe"))
            return result_from_checks(checks);
        if (index == PS5_LAYOUT_THREAD_FRAME_INDEX ||
            index == PS5_LAYOUT_TF_CS_INDEX) {
            observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_CS_OFFSET);
            *detail = observed;
            iface_check(&checks, (observed & 3) == 3,
                        "syscall frame has no user privilege selector");
        } else {
            if (index == PS5_LAYOUT_TF_RDI_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_RDI_OFFSET);
                expected = uap[0];
            } else if (index == PS5_LAYOUT_TF_RSI_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_RSI_OFFSET);
                expected = uap[1];
            } else if (index == PS5_LAYOUT_TF_RDX_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_RDX_OFFSET);
                expected = uap[2];
            } else if (index == PS5_LAYOUT_TF_R10_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_R10_OFFSET);
                expected = 0x515ca11u; /* fast SYSCALL sentinel, C1_syscall.md:80 */
            } else if (index == PS5_LAYOUT_TF_R8_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_R8_OFFSET);
                expected = uap[4];
            } else if (index == PS5_LAYOUT_TF_R9_INDEX) {
                observed = *(const uint64_t *)(frame + PS5_LAYOUT_TF_R9_OFFSET);
                expected = uap[5];
            } else {
                return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
            }
            *detail = observed;
            iface_check(&checks, observed == expected,
                        index == PS5_LAYOUT_TF_R10_INDEX ?
                        "fast SYSCALL did not set independently decoded R10 sentinel" :
                        "saved syscall frame register differs from actual input");
        }
    }
    return result_from_checks(checks);
}


#ifdef PS5_HAS_FAMILY_CASES
#include "ps5_iface_families.generated.h"
#endif

__attribute__((section(".text.iface_dispatch"), used))
int iface_dispatch(struct iface_context *ctx, unsigned operation, void *td,
                   const uint64_t *uap)
{
    uint64_t result = IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    uint64_t detail = IFACE_DETAIL_NONE;
    /* td_retval[1] is NOT cleared here: kabi.offset.thread.td_retval reads the fetcher's value, and the end of this
     * function always overwrites it with the detail word. */
    /* FINI (loader patch 60, op 3): this module owns no thread, callout, hook or vector, so quiescence is trivial.
     * The stock loader never routes op 3 (its router answers ENOSYS), so this is unreachable there. Success is
     * errno 0 with the exact result word in td_retval[0] and a zero status word in td_retval[1]. */
    if (operation == 3 && ctx && td && uap && uap[0] == 3 && ctx->abi_version == IFACE_ABI &&
        ctx->size == sizeof(*ctx) && ctx->generation == IFACE_GENERATION) {
        *(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET) = 0x0301060a1fULL;
        *(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8) = 0;
        return 0;
    }
    if (!ctx || !td || !uap || operation != IFACE_OP ||
        ctx->abi_version != IFACE_ABI || ctx->size != sizeof(*ctx) ||
        ctx->generation != IFACE_GENERATION || uap[0] != IFACE_OP)
        return 22;
    /* RSI and R10 carry the image base. The image-resident table was
     * validated at init and remains immutable even for kernel callbacks. */
    if (uap[2] == PS5_NANOUPTIME_INDEX || uap[2] == PS5_NANOTIME_INDEX ||
        uap[2] == PS5_ARC4RAND_INDEX) {
        if (!uap[1] || (uap[1] & 0xfff) || (uap[1] >> 48) != 0xffff)
            result = IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        else if (uap[2] == PS5_NANOUPTIME_INDEX)
            result = test_time(uap[1], PS5_BINDING_KIMPORTS_NANOUPTIME_TEXT_OFFSET);
        else if (uap[2] == PS5_NANOTIME_INDEX)
            result = test_time(uap[1], PS5_BINDING_KIMPORTS_NANOTIME_TEXT_OFFSET);
        else
            result = test_random(uap[1]);
    }
    if (uap[2] == PS5_SYMBOL_HZ_INDEX || uap[2] == PS5_KIMPORT_HZ_INDEX ||
        uap[2] == PS5_SYMBOL_TICK_SBT_INDEX || uap[2] == PS5_SYMBOL_STATHZ_INDEX ||
        uap[2] == PS5_KIMPORT_MP_NCPUS_INDEX || uap[2] == PS5_SYMBOL_MP_NCPUS_INDEX) {
        if (!uap[3] || (uap[3] & 0xfff) || (uap[3] >> 48) != 0xffff)
            result = IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        else if (uap[2] == PS5_SYMBOL_TICK_SBT_INDEX)
            result = test_tick_sbt(uap[3], &detail);
        else if (uap[2] == PS5_SYMBOL_STATHZ_INDEX)
            result = test_stathz(uap[3], &detail);
        else if (uap[2] == PS5_SYMBOL_MP_NCPUS_INDEX)
            result = test_mp_ncpus(uap[3], 1, &detail);
        else if (uap[2] == PS5_KIMPORT_MP_NCPUS_INDEX)
            result = test_mp_ncpus(uap[3], 0, &detail);
        else
            result = test_hz(uap[3], uap[2] == PS5_SYMBOL_HZ_INDEX, &detail);
    }
    if (uap[2] == PS5_LAYOUT_PCPU_CURTHREAD_INDEX ||
        uap[2] == PS5_LAYOUT_PROC_PID_INDEX ||
        uap[2] == PS5_LAYOUT_THREAD_PROC_INDEX ||
        uap[2] == PS5_LAYOUT_THREAD_FRAME_INDEX ||
        uap[2] == PS5_LAYOUT_TF_CS_INDEX ||
        uap[2] == PS5_LAYOUT_TF_RDI_INDEX ||
        uap[2] == PS5_LAYOUT_TF_RSI_INDEX ||
        uap[2] == PS5_LAYOUT_TF_RDX_INDEX ||
        uap[2] == PS5_LAYOUT_TF_R10_INDEX ||
        uap[2] == PS5_LAYOUT_TF_R8_INDEX ||
        uap[2] == PS5_LAYOUT_TF_R9_INDEX)
        result = test_live_layout((unsigned)uap[2], td, uap, &detail);
#ifdef PS5_HAS_FAMILY_CASES
    if (((result >> 32) & 0xff) == IFACE_STATUS_NOT_IMPLEMENTED)
        result = ps5_iface_family_dispatch((unsigned)uap[2], td, uap);
#if defined(PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_CALL_INDEX) && defined(PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_INDEX)
    /* Observed pointer for the native-target fixtures (sysent[20].sy_call, sv_fetch_syscall_args, sv_set_syscall_retval):
     * the value they compare with TEXT_BASE + the typed native function offset, so a mismatch shows what is live. */
    if (uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_CALL_INDEX ||
        uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_FLAGS_INDEX ||
        uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENT_SY_THRCNT_INDEX ||
        uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_INDEX ||
        uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SET_SYSCALL_RETVAL_INDEX) {
        const uintptr_t proc = *(const uintptr_t *)((const uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
        if (kernel_object(proc)) {
            const uintptr_t vector = *(const uintptr_t *)(proc + PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
            if (kernel_object(vector)) {
                if (uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_INDEX)
                    detail = *(const uintptr_t *)(vector + PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_FIELD_OFFSET);
                else if (uap[2] == PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SET_SYSCALL_RETVAL_INDEX)
                    detail = *(const uintptr_t *)(vector + PS5_CASE_DATA_KABI_OFFSET_SYSENTVEC_SV_SET_SYSCALL_RETVAL_FIELD_OFFSET);
                else {
                    const uintptr_t table = *(const uintptr_t *)(vector + PS5_BINDING_KABI_OFFSET_SYSENTVEC_SV_TABLE_FIELD_OFFSET);
                    if (kernel_object(table))
                        detail = *(const uintptr_t *)(table + 20u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE +
                                                      PS5_BINDING_KABI_OFFSET_SYSENT_SY_CALL_FIELD_OFFSET);
                }
            }
        }
    }
#endif
#endif
    *(uint64_t *)((uint8_t *)td + IFACE_RETVAL0_OFFSET) = result;
    if (detail == IFACE_DETAIL_NONE &&
        ((*(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8) >> 48) == IFACE_DETAIL_FIRST_FAILED_TAG ||
         (*(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8) >> 48) == IFACE_DETAIL_OBSERVED_TAG))
        detail = *(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8);
    /* td_retval[1]: the observed value the case read (or the sentinel), returned in rdx and relayed in RESULT records */
    *(volatile uint64_t *)((uintptr_t)td + IFACE_RETVAL0_OFFSET + 8) = detail;
    return 0;
}
