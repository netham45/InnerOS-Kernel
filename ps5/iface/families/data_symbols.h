/* Live scalar assertions shared with the native symbol fixture. */
#ifndef PS5_IFACE_FAMILY_DATA_SYMBOLS_H
#define PS5_IFACE_FAMILY_DATA_SYMBOLS_H
#include <stddef.h>


struct timespec;
struct ps5_data_timespec { int64_t tv_sec, tv_nsec; };
static uint64_t
ps5_data_ticks(uintptr_t address, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_data_timespec before, after;
    uint32_t first, last, delta;
    uint64_t elapsed;
    int32_t hz;
    int64_t tick_sbt;
    int error;
    void (*clock)(struct timespec *) =
        (void (*)(struct timespec *))(uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_NANOUPTIME_TEXT_OFFSET);
    int (*pause_ticks)(const char *, int64_t, int64_t, int) =
        (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object((uintptr_t)uap[1]) && !(uap[1] & 0xfff),
        "valid independent clock and sleep context"))
        return result_from_checks(checks);
    if (!iface_check(&checks,
        *(const volatile uint32_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) == 0,
        "tick observation must not sleep while critically nested"))
        return result_from_checks(checks);
    hz = *(const volatile int32_t *)(uintptr_t)(uap[3] + PS5_BINDING_SYMBOL_HZ_DATA_OFFSET);
    tick_sbt = *(const volatile int64_t *)(uintptr_t)(uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
    if (!iface_check(&checks, hz > 0 && hz <= 1000000 &&
        tick_sbt > 0 && tick_sbt <= (1LL << 32), "valid independent clock domain"))
        return result_from_checks(checks);
    clock((struct timespec *)&before);
    first = *(const volatile uint32_t *)address;
    /* One bounded kernel-owned timeout; its callback is kernel text, not ours. */
    error = pause_ticks("iface ticks", 2 * tick_sbt, 0, ps5_iface_value(PS5_FW_PS5_CONST_PAUSE_HARDCLOCK));
    last = *(const volatile uint32_t *)address;
    clock((struct timespec *)&after);
    delta = last - first;
    iface_check(&checks, error == 0 || error == 35, "bounded tick timeout returned");
    if (!iface_check(&checks, before.tv_nsec >= 0 && before.tv_nsec < 1000000000 &&
        after.tv_nsec >= 0 && after.tv_nsec < 1000000000 &&
        after.tv_sec >= before.tv_sec && after.tv_sec - before.tv_sec <= 5,
        "independent monotonic clock bounds the tick interval"))
        return result_from_checks(checks);
    {
        int64_t ns = (after.tv_sec - before.tv_sec) * 1000000000LL +
                     after.tv_nsec - before.tv_nsec;
        if (!iface_check(&checks, ns > 0, "independent time advanced"))
            return result_from_checks(checks);
        elapsed = (uint64_t)ns;
    }
    IFACE_SHARED_SCALAR(&checks, address, sizeof(void *),
        delta <= (uint32_t)hz + 1, "ticks address is invalid",
        "ticks changed outside the native bounded interval");
    iface_check(&checks, delta > 0 &&
        (uint64_t)delta * 1000000000ULL <= elapsed * (uint32_t)hz + 2000000000ULL,
        "tick progression disagrees with independent elapsed nanouptime");
    return result_from_checks(checks);
}

/* Call only with the native allproc shared lock held. Wrong list pointers,
 * backlinks and the absence of the independently PID-matched caller fail. */
static int
ps5_data_find_proc(struct iface_checks *checks, uintptr_t head,
                   uintptr_t target, unsigned link_offset)
{
    uintptr_t current = *(const uintptr_t *)head;
    uintptr_t previous = head;
    unsigned steps;
    for (steps = 0; steps < 4096 && kernel_object(current); ++steps) {
        uintptr_t link = current + link_offset;
        if (!iface_check(checks,
            *(const uintptr_t *)(link + sizeof(uintptr_t)) == previous,
            "allproc link has reciprocal predecessor"))
            return 0;
        if (current == target)
            return 1;
        previous = link;
        current = *(const uintptr_t *)link;
    }
    return iface_check(checks, 0,
        "bounded locked allproc walk did not contain independent user PID");
}

struct sx;
static uint64_t
ps5_data_allproc(uintptr_t address, uintptr_t lock_address, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t process, first;
    struct sx *lock = (struct sx *)lock_address;
    int (*try_shared)(struct sx *, const char *, int) =
        (int (*)(struct sx *, const char *, int))(uintptr_t)(uap[1] + PS5_BINDING_HELPERS_ALLPROC_TRY_SLOCK_TEXT_OFFSET);
    void (*unlock_shared)(struct sx *, const char *, int) =
        (void (*)(struct sx *, const char *, int))(uintptr_t)(uap[1] + PS5_BINDING_HELPERS_SX_SUNLOCK_TEXT_OFFSET);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff) &&
        kernel_object((uintptr_t)lock), "valid typed allproc lock context"))
        return result_from_checks(checks);
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object(process) &&
        *(const uint32_t *)(process + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "live process agrees with independent user getpid"))
        return result_from_checks(checks);
    if (!iface_check(&checks, try_shared(lock, __FILE__, __LINE__) == 1,
                     "nonblocking allproc shared lock acquired"))
        return result_from_checks(checks);
    first = *(const uintptr_t *)address;
    IFACE_SHARED_POINTER(&checks, address, first);
    if (iface_check(&checks, kernel_object(first), "live locked first process"))
        iface_check(&checks, ps5_data_find_proc(&checks, address, process,
            PS5_BINDING_INLINE_STRUCT_PROC_P_LIST_FIELD_OFFSET),
            "locked allproc contains invoking process");
    unlock_shared(lock, __FILE__, __LINE__);
    return result_from_checks(checks);
}
static uint64_t
ps5_data_selector(uint32_t value, uint32_t expected)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_SELECTOR(&checks, value);
    iface_check(&checks, value == expected,
        "live selector differs from independently typed native constant");
    return result_from_checks(checks);
}

static int
ps5_data_bytes_equal(const void *left, const void *right, size_t size)
{
    const unsigned char *a = left, *b = right;
    for (size_t n = 0; n < size; n++)
        if (a[n] != b[n])
            return 0;
    return 1;
}

/* Persistent diagnostic identities: compare a pointer to independently
 * relocated canonical DATA before reading even one byte through it. */
static int
ps5_data_named(struct iface_checks *checks, uintptr_t object,
               unsigned field, uintptr_t data_base, uintptr_t canonical,
               const char *name, size_t name_size)
{
    uintptr_t observed;
    if (!iface_check(checks, kernel_object(object) &&
        object + field >= object &&
        object + field + sizeof(observed) >= object + field,
        "persistent object name field has a valid span"))
        return 0;
    observed = *(const uintptr_t *)(object + field);
    if (!iface_check(checks, canonical >= data_base &&
        canonical + name_size >= canonical &&
        kernel_object(canonical & ~(uintptr_t)7) &&
        observed == canonical,
        "persistent object points to independently bound canonical name"))
        return 0;
    return iface_check(checks, ps5_data_bytes_equal((const void *)canonical, name, name_size),
        "canonical persistent object name matches native initializer");
}
static int
ps5_data_page_lock_names(struct iface_checks *checks,
                         uintptr_t address, uintptr_t canonical)
{
    const uintptr_t extent = PS5_BINDING_HELPERS_PA_LOCK_ARRAY_COUNT_VALUE *
        PS5_BINDING_HELPERS_PA_LOCK_ARRAY_STRIDE_VALUE;
    unsigned n;
    if (!iface_check(checks, kernel_object(canonical & ~(uintptr_t)7) &&
        canonical + sizeof("vm page") >= canonical &&
        address + extent >= address &&
        ps5_data_bytes_equal((const void *)canonical, "vm page", sizeof("vm page")),
        "canonical vm page string and complete native page-lock array span"))
        return 0;
    for (n = 0; n < PS5_BINDING_HELPERS_PA_LOCK_ARRAY_COUNT_VALUE; n++) {
        uintptr_t stripe = address +
            (uintptr_t)n * PS5_BINDING_HELPERS_PA_LOCK_ARRAY_STRIDE_VALUE;
        if (!iface_check(checks,
            *(const uintptr_t *)(stripe +
                PS5_BINDING_HELPERS_LOCK_OBJECT_LO_NAME_FIELD_OFFSET) == canonical,
            "native page-lock stripe points to independent canonical name"))
            return 0;
    }
    return 1;
}

static uint64_t
ps5_data_identity(unsigned kind, uintptr_t address, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t object, canonical, span;
    if (!iface_check(&checks, kernel_object(address) && kernel_object(uap[3]) &&
        !(uap[3] & 0xfff), "valid persistent DATA identity context"))
        return result_from_checks(checks);
    if (kind == 9 || kind == 10) {
        object = *(const uintptr_t *)address;
        if (!iface_check(&checks, kernel_object(object),
            "bound global contains a persistent initialized object"))
            return result_from_checks(checks);
        if (kind == 9) {
            canonical = uap[3] + PS5_BINDING_HELPERS_KERNEL_ARENA_IDENTITY_ORACLE_DATA_OFFSET;
            span = object + PS5_BINDING_HELPERS_VMEM_VM_NAME_FIELD_OFFSET;
            if (iface_check(&checks, canonical >= uap[3] &&
                canonical + sizeof("kernel arena") >= canonical &&
                span >= object && span + sizeof("kernel arena") >= span &&
                kernel_object(canonical & ~(uintptr_t)7),
                "inline arena name and canonical data spans")) {
                iface_check(&checks,
                    ps5_data_bytes_equal((const void *)span, (const void *)canonical,
                                         sizeof("kernel arena")) &&
                    ps5_data_bytes_equal((const void *)canonical, "kernel arena",
                                         sizeof("kernel arena")),
                    "arena inline name matches independent canonical kernel arena");
            }
        } else {
            canonical = uap[3] + PS5_BINDING_HELPERS_NAMEI_ZONE_IDENTITY_ORACLE_DATA_OFFSET;
            ps5_data_named(&checks, object,
                PS5_BINDING_HELPERS_UMA_ZONE_UZ_NAME_FIELD_OFFSET,
                uap[3], canonical, "NAMEI", sizeof("NAMEI"));
        }
    } else if (kind == 11) {
        canonical = uap[3] + PS5_BINDING_HELPERS_PROCTREE_LOCK_IDENTITY_ORACLE_DATA_OFFSET;
        ps5_data_named(&checks, address,
            PS5_BINDING_HELPERS_LOCK_OBJECT_LO_NAME_FIELD_OFFSET,
            uap[3], canonical, "proctree", sizeof("proctree"));
    } else if (kind == 12) {
        canonical = uap[3] + PS5_BINDING_HELPERS_PA_LOCK_IDENTITY_ORACLE_DATA_OFFSET;
        if (iface_check(&checks, canonical >= uap[3],
            "canonical native page-lock name is in DATA"))
            ps5_data_page_lock_names(&checks, address, canonical);
    } else if (kind == 13) {
        canonical = uap[3] + PS5_BINDING_HELPERS_SONAME_TYPE_IDENTITY_ORACLE_DATA_OFFSET;
        ps5_data_named(&checks, address,
            PS5_BINDING_HELPERS_MALLOC_TYPE_KS_SHORTDESC_FIELD_OFFSET,
            uap[3], canonical, "soname", sizeof("soname"));
        iface_check(&checks,
            *(const uint32_t *)(address +
                PS5_BINDING_HELPERS_MALLOC_TYPE_KS_MAGIC_FIELD_OFFSET) == ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_TYPE_MAGIC),
            "persistent socket-name malloc type retains native magic");
    } else if (kind == 14) {
        canonical = uap[3] + PS5_BINDING_HELPERS_SYSCTL_KERN_OID_IDENTITY_ORACLE_DATA_OFFSET;
        ps5_data_named(&checks, address,
            PS5_BINDING_HELPERS_SYSCTL_OID_OID_NAME_FIELD_OFFSET,
            uap[3], canonical, "kern", sizeof("kern"));
        iface_check(&checks,
            *(const uint32_t *)(address + PS5_BINDING_HELPERS_SYSCTL_OID_OID_NUMBER_FIELD_OFFSET) == 1 &&
            (*(const uint32_t *)(address + PS5_BINDING_HELPERS_SYSCTL_OID_OID_KIND_FIELD_OFFSET) & 15u) == 1 &&
            kernel_object(*(const uintptr_t *)(address +
                PS5_BINDING_HELPERS_SYSCTL_OID_FIRST_CHILD_FIELD_OFFSET)),
            "registered kern OID is a nonempty native CTL_KERN node");
    }
    return result_from_checks(checks);
}

/* max_ldt_segment needs an independent machdep sysctl oracle; see its NI case. */

/* Values below are read from live objects, never from survey initializers. */
static uint64_t
ps5_data_object(unsigned kind, uintptr_t address, uint64_t first, uint64_t second)
{
    struct iface_checks checks = {0, 0};
    if (kind != 3)
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    IFACE_SHARED_PROC0(&checks, address, (uint32_t)first, second);
    return result_from_checks(checks);
}
static uint64_t
ps5_iface_data_symbols(unsigned index, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t offset, address;
    unsigned kind = 0;
    uint32_t selector = 0;
    switch (index) {
    case PS5_CASE_DATA_SYMBOL_UDATASEL_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_UDATASEL_DATA_OFFSET;
        selector = PS5_BINDING_KABI_CONSTANT_UDATASEL_VALUE;
        break;
    case PS5_CASE_DATA_SYMBOL_UFSSEL_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_UFSSEL_DATA_OFFSET;
        selector = PS5_BINDING_KABI_CONSTANT_UFSSEL_VALUE;
        break;
    case PS5_CASE_DATA_SYMBOL_UGSSEL_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_UGSSEL_DATA_OFFSET;
        selector = PS5_BINDING_KABI_CONSTANT_UGSSEL_VALUE;
        break;
    case PS5_CASE_DATA_SYMBOL_PROC0_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_PROC0_DATA_OFFSET;
        kind = 3;
        break;
    case PS5_CASE_DATA_SYMBOL_KERNEL_ARENA_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_KERNEL_ARENA_DATA_OFFSET;
        kind = 9;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERNEL_ARENA_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERNEL_ARENA_DATA_OFFSET;
        kind = 9;
        break;
    case PS5_CASE_DATA_SYMBOL_NAMEI_ZONE_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_NAMEI_ZONE_DATA_OFFSET;
        kind = 10;
        break;
    case PS5_CASE_DATA_SYMBOL_PROCTREE_LOCK_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_PROCTREE_LOCK_DATA_OFFSET;
        kind = 11;
        break;
    case PS5_CASE_DATA_SYMBOL_PA_LOCK_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_PA_LOCK_DATA_OFFSET;
        kind = 12;
        break;
    case PS5_CASE_DATA_SYMBOL_M_SONAME_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_M_SONAME_DATA_OFFSET;
        kind = 13;
        break;
    case PS5_CASE_DATA_SYMBOL_SYSCTL___KERN_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_SYSCTL___KERN_DATA_OFFSET;
        kind = 14;
        break;
    case PS5_CASE_DATA_SYMBOL_ALLPROC_LOCK_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_ALLPROC_LOCK_DATA_OFFSET;
        kind = 4;
        break;
    case PS5_CASE_DATA_KIMPORTS_TICKS_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_TICKS_DATA_OFFSET;
        kind = 7;
        break;
    case PS5_CASE_DATA_SYMBOL_TICKS_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_TICKS_DATA_OFFSET;
        kind = 7;
        break;
    case PS5_CASE_DATA_SYMBOL_ALLPROC_INDEX:
        offset = PS5_CASE_DATA_SYMBOL_ALLPROC_DATA_OFFSET;
        kind = 8;
        break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    address = (uintptr_t)(uap[3] + offset);
    if (!iface_check(&checks, kernel_object((uintptr_t)uap[3]) &&
                     (uap[3] & 0xfff) == 0 && address >= uap[3] &&
                     (address & 3) == 0, "invalid live scalar binding"))
        return result_from_checks(checks);
    if (kind == 7)
        return ps5_data_ticks(address, td, uap);
    if (kind == 8)
        return ps5_data_allproc(address,
            uap[3] + PS5_BINDING_SYMBOL_ALLPROC_LOCK_DATA_OFFSET, td, uap);
    if (kind >= 9 && kind <= 14)
        return ps5_data_identity(kind, address, uap);
    if (kind == 0)
        return ps5_data_selector(*(const volatile uint32_t *)address, selector);
    if (kind == 4) {
        if (!iface_check(&checks, address ==
            uap[3] + PS5_BINDING_HELPERS_ALLPROC_LOCK_DATA_OFFSET,
            "allproc lock address agrees with independently typed lock owner"))
            return result_from_checks(checks);
        return ps5_data_allproc(uap[3] + PS5_BINDING_SYMBOL_ALLPROC_DATA_OFFSET,
            address, td, uap);
    }
    if (!iface_check(&checks, kernel_object(address),
                     "invalid aligned live object binding"))
        return result_from_checks(checks);
    /* Layout citations are retained in each manifest's layout_evidence.
     * proc0 PID/vector use typed proc.p_pid/proc.p_sysent dependencies. */
    if (kind == 3)
        return ps5_data_object(kind, address,
            *(const uint32_t *)(address + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET),
            *(const uintptr_t *)(address + PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET));
    return ps5_data_object(kind, address, 0, 0);
}
#endif
