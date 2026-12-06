#ifndef PS5_IFACE_FUNCTION_MEM_H
#define PS5_IFACE_FUNCTION_MEM_H
#include "function_vm.h"
#include "../runtime/callback_wait.h"
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "../runtime/cfi_route.h"

/* Owned kmem, held references, bounded byte operations, and a separately
 * admitted final-phase external-mbuf release callback. */
static uint64_t
ps5_iface_function_mem_random(void (*draw)(void *, unsigned int, int))
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_ARC4RAND(&checks, draw);
    return result_from_checks(checks);
}

static uint64_t ps5_mem_bytes_fixture(void *(*fill)(void *, int, size_t),
                                      void (*zero)(void *, size_t))
{
    struct iface_checks checks = {0, 0};
    uint8_t bytes[273];
    unsigned n;
    int guard = 1, filled = 1, cleared = 1;
    for (n = 0; n < sizeof(bytes); ++n)
        bytes[n] = 0xa5;
    iface_check(&checks, fill(bytes + 8, 0x5a, 257) == bytes + 8,
                "memset must return the original owned destination");
    for (n = 0; n < 257; ++n)
        filled &= bytes[8 + n] == 0x5a;
    iface_check(&checks, filled, "memset must fill every requested byte");
    for (n = 0; n < 8; ++n)
        guard &= bytes[n] == 0xa5 && bytes[265 + n] == 0xa5;
    iface_check(&checks, guard, "memset must preserve both guards");
    zero(bytes + 8, 257);
    for (n = 0; n < 257; ++n)
        cleared &= bytes[8 + n] == 0;
    iface_check(&checks, cleared, "bzero must clear every requested byte");
    guard = 1;
    for (n = 0; n < 8; ++n)
        guard &= bytes[n] == 0xa5 && bytes[265 + n] == 0xa5;
    iface_check(&checks, guard, "bzero must preserve both guards");
    return result_from_checks(checks);
}

static uint64_t ps5_mem_kmem_fixture(const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct vmem *arena;
    void *p;
    void *(*allocate)(struct vmem *, size_t, int, uint64_t, uint64_t, int8_t);
    void (*release)(struct vmem *, void *, size_t);
    if (!ps5_vm_bases(uap))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    arena = *(struct vmem **)(uintptr_t)(uap[3] + PS5_BINDING_KIMPORTS_KERNEL_ARENA_DATA_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)arena), "live kernel arena required"))
        return result_from_checks(checks);
    allocate = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_KMEM_MALLOC_TEXT_OFFSET, void *(*)(struct vmem *, size_t, int, uint64_t, uint64_t, int8_t));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_KMEM_FREE_TEXT_OFFSET, void (*)(struct vmem *, void *, size_t));
    /* B2_vm.md:65-76: explicit physical low/high/memattr, NOWAIT|ZERO,
     * one whole target owner extent, and exactly matching original size. */
    p = allocate(arena, PS5_VM_PAGE_SIZE, 0x101, 0, UINT64_MAX, 6);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)p) &&
                     ((uintptr_t)p & (PS5_VM_PAGE_SIZE - 1)) == 0,
                     "nonwaiting mapped allocation failed or is unaligned"))
        return result_from_checks(checks);
    ps5_vm_pattern(&checks, (volatile uint8_t *)p, PS5_VM_PAGE_SIZE, 1);
    release(arena, p, PS5_VM_PAGE_SIZE);
    return result_from_checks(checks);
}

static int ps5_mem_release_credential(struct iface_checks *checks,
    struct ucred *owner, struct ucred *held, void (*release)(struct ucred *))
{
    const int matches = iface_check(checks, held == owner,
        "credential hold must preserve live owner identity");
    /* Release the acquired object, not the thread's borrowed owner, even
     * when the identity assertion fails. An invalid return is not dereferenced. */
    if (ps5_vm_object((uintptr_t)held))
        release(held);
    else
        iface_check(checks, 0, "hold must return a canonical credential");
    return matches;
}

static uint64_t ps5_mem_credential_fixture(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ucred *cred, *held;
    struct ucred *(*hold)(struct ucred *);
    void (*release)(struct ucred *);
    if (!ps5_vm_bases(uap) || !ps5_vm_object((uintptr_t)td))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    cred = *(struct ucred **)((uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_UCRED_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)cred), "live thread credential required"))
        return result_from_checks(checks);
    hold = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_CRHOLD_TEXT_OFFSET, struct ucred *(*)(struct ucred *));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_CRFREE_TEXT_OFFSET, void (*)(struct ucred *));
    held = hold(cred);
    if (!ps5_mem_release_credential(&checks, cred, held, release))
        return result_from_checks(checks);
    iface_check(&checks, *(struct ucred **)((uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_UCRED_FIELD_OFFSET) == cred,
                "balanced credential release must preserve thread owner");
    return result_from_checks(checks);
}

static uint64_t ps5_mem_copy_bounds_fixture(const uint64_t uap[6], unsigned which)
{
    struct iface_checks checks = {0, 0};
    uint8_t owned[17];
    size_t done = 0;
    unsigned n;
    int error, unchanged = 1;
    const void *bad = (const void *)(uintptr_t)UINT64_MAX;
    int (*copy)(const void *, void *, size_t);
    int (*copy_string)(const void *, void *, size_t, size_t *);
    if (!ps5_vm_bases(uap))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    for (n = 0; n < sizeof(owned); ++n)
        owned[n] = 0xa5;
    /* Only the statically proven user-range/overflow rejection path is used:
     * no deliberately unmapped lower-half address, no fault recovery probe.
     * ps5_compat_import_symbols.json copyin/copyinstr/copyout target_evidence. */
    if (which == 2) {
        copy_string = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_COPYINSTR_TEXT_OFFSET, int (*)(const void *, void *, size_t, size_t *));
        error = copy_string(bad, owned + 8, 1, &done);
    } else {
        copy = PS5_VM_FN(uap[1], which == 0 ? PS5_BINDING_KIMPORTS_COPYIN_TEXT_OFFSET : PS5_BINDING_KIMPORTS_COPYOUT_TEXT_OFFSET,
                          int (*)(const void *, void *, size_t));
        error = which == 0 ? copy(bad, owned + 8, 1) :
                            copy(owned + 8, (void *)(uintptr_t)bad, 1);
    }
    iface_check(&checks, error == 14, "non-user range must return EFAULT before accessing it");
    for (n = 0; n < sizeof(owned); ++n)
        unchanged &= owned[n] == 0xa5;
    iface_check(&checks, unchanged, "rejected user range must preserve owned kernel buffer and guards");
    return result_from_checks(checks);
}

struct malloc_type;
/* Firmware type layout: research/B2_vm.md:80 and lifecycle evidence.
 * This is a genuine caller-owned type object, never a borrowed builtin. */
struct ps5_mem_type {
    uintptr_t next;
    uint64_t magic;
    const char *description;
    uintptr_t handle;
};
_Static_assert(sizeof(struct ps5_mem_type) == 0x20, "target malloc type size");

static void ps5_mem_typed_allocation(struct iface_checks *checks,
    const uint64_t uap[6], struct malloc_type *type)
{
    void *p;
    void *(*allocate)(size_t, struct malloc_type *, int);
    void (*release)(void *, struct malloc_type *);
    allocate = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET, void *(*)(size_t, struct malloc_type *, int));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_FREE_TEXT_OFFSET, void (*)(void *, struct malloc_type *));
    p = allocate(257, type, 0x101);
    if (!iface_check(checks, ps5_vm_object((uintptr_t)p),
                     "owned typed nonwaiting allocation failed"))
        return;
    ps5_vm_pattern(checks, p, 257, 1);
    release(p, type);
}

static uint64_t ps5_mem_malloc_fixture(const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_mem_type *type;
    if (!ps5_vm_bases(uap))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    type = (struct ps5_mem_type *)(uintptr_t)(uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
    if (!iface_check(&checks, type->magic == 0x3454f8e9u &&
                     ps5_vm_object(type->handle), "live target M_TEMP type required"))
        return result_from_checks(checks);
    ps5_mem_typed_allocation(&checks, uap, (struct malloc_type *)type);
    return result_from_checks(checks);
}

static uint64_t ps5_mem_type_lifetime_fixture(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_mem_type type = {0, 0x3454f8e9u, "ps5-iface-private", 0};
    void (*initialize)(struct malloc_type *);
    void (*uninitialize)(struct malloc_type *);
    if (!ps5_vm_bases(uap) || !ps5_vm_object((uintptr_t)td))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    /* Main permits <=64 KiB ordinary M_WAITOK work in SELF/THREAD 504 context
     * only with no locks/critical section held. This fixture acquires no lock
     * and rejects interrupt/critical context before entering registration. */
    if (!iface_check(&checks,
        *(const uint32_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) == 0 &&
        *(const uint32_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_INTR_NESTING_LEVEL_FIELD_OFFSET) == 0,
        "malloc registration requires sleepable syscall context"))
        return result_from_checks(checks);
    initialize = PS5_VM_FN(uap[1], PS5_BINDING_LOADER_MALLOC_INIT_TEXT_OFFSET, void (*)(struct malloc_type *));
    uninitialize = PS5_VM_FN(uap[1], PS5_BINDING_LOADER_MALLOC_UNINIT_TEXT_OFFSET, void (*)(struct malloc_type *));
    initialize((struct malloc_type *)&type);
    if (iface_check(&checks, ps5_vm_object(type.handle),
                    "registration must create live accounting for this private type"))
        ps5_mem_typed_allocation(&checks, uap, (struct malloc_type *)&type);
    /* Unregister even if the subsequent allocation or any assertion failed.
     * Every successful allocation has already been freed with this same type. */
    uninitialize((struct malloc_type *)&type);
    iface_check(&checks, type.handle == 0,
                "unregistration must clear this private type's accounting handle");
    iface_check(&checks, type.magic == 0x3454f8e9u,
                "private type lifecycle must preserve the caller-owned metadata");
    return result_from_checks(checks);
}

struct ps5_mem_mbuf_alloc_args {
    int32_t flags;
    uint16_t type;
    uint16_t reserved;
};
_Static_assert(sizeof(struct ps5_mem_mbuf_alloc_args) ==
               PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_SIZE_VALUE,
               "target mbuf zone argument size");
_Static_assert(__builtin_offsetof(struct ps5_mem_mbuf_alloc_args, flags) ==
               PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_FLAGS_FIELD_OFFSET,
               "target mbuf zone flags offset");
_Static_assert(__builtin_offsetof(struct ps5_mem_mbuf_alloc_args, type) ==
               PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_TYPE_FIELD_OFFSET,
               "target mbuf zone type offset");

struct ps5_mem_mbuf;
struct ps5_mem_external {
    struct ps5_iface_callback_completion completion;
    struct ps5_mem_mbuf *expected;
    unsigned wrong_owner;
    int data_valid;
    unsigned armed;
    uint8_t *bytes;
};
struct ps5_mem_mbuf_owner {
    struct ps5_mem_external ext[2];
    uint64_t free_thunk;      /* CFI-valid thunk the kernel calls instead of ps5_mem_external_release (see cfi_route.h) */
};
_Static_assert(sizeof(struct ps5_mem_mbuf_owner) <= 256,
               "callback owner must fit one pinned M_TEMP allocation");

static void ps5_mem_external_release(struct ps5_mem_mbuf *m, void *arg, void *unused)
{
    struct ps5_mem_external *entry = arg;
    if (m != entry->expected || unused != entry)
        __atomic_add_fetch(&entry->wrong_owner, 1u, __ATOMIC_RELEASE);
    ps5_iface_callback_mark(&entry->completion);
}

static int ps5_mem_mbuf_attach(struct ps5_mem_mbuf *m,
    struct ps5_mem_external *entry, uint64_t free_thunk,
    int (*external_init)(void *, uint32_t, struct ps5_mem_mbuf *))
{
    uint8_t *raw = (uint8_t *)m;
    uint32_t *mbuf_flags = (uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_M_FLAGS_FIELD_OFFSET);
    const uint32_t original_flags = *mbuf_flags;
    uint32_t *ext_flags = (uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_TYPE_FLAGS_FIELD_OFFSET);
    /* Zone 0x33b2270 has the ordinary 0x4694e0 constructor. Never replace an
     * unexpected preexisting external owner. A partial initializer is retired
     * as an ordinary mbuf by restoring the original flags before m_freem. */
    if (original_flags & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE)
        return 0;
    const int error = external_init(entry->bytes,
                                    PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE, m);
    if (error ||
        *(uint8_t **)(raw + PS5_BINDING_HELPERS_MBUF_M_DATA_FIELD_OFFSET) != entry->bytes ||
        *(uint32_t *)(raw + PS5_BINDING_HELPERS_MBUF_EXT_REFCNT_FIELD_OFFSET) != 1 ||
        (*mbuf_flags & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE) == 0 ||
        (*ext_flags & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE) == 0) {
        *mbuf_flags = original_flags;
        return 0;
    }
    entry->data_valid = 1;
    /* Once the pointer can be observed, the entire owner and both 256-byte
     * buffers remain pinned even after a successful synchronous release. */
    entry->armed = 1;
    *(void (**)(struct ps5_mem_mbuf *, void *, void *))
      (raw + PS5_BINDING_HELPERS_MBUF_EXT_FREE_FIELD_OFFSET) =
        (void (*)(struct ps5_mem_mbuf *, void *, void *))(uintptr_t)free_thunk;
    *(void **)(raw + PS5_BINDING_HELPERS_MBUF_EXT_ARG1_FIELD_OFFSET) = entry;
    *(void **)(raw + PS5_BINDING_HELPERS_MBUF_EXT_ARG2_FIELD_OFFSET) = entry;
    *ext_flags = (*ext_flags & ~UINT32_C(0xff)) | PS5_BINDING_HELPERS_MBUF_EXT_MOD_TYPE_VALUE;
    return 1;
}

static uint64_t ps5_mem_mbuf_after_free(struct ps5_mem_mbuf_owner *owner,
    struct ps5_mem_mbuf *first, void (*release)(struct ps5_mem_mbuf *),
    uint64_t text_base)
{
    struct iface_checks checks = {0, 0};
    unsigned n, byte;
    release(first);
    for (n = 0; n < 2; ++n) {
        if (!ps5_iface_callback_wait(text_base, &owner->ext[n].completion, 256))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
        iface_check(&checks, ps5_iface_callback_count(&owner->ext[n].completion) == 1 &&
                    __atomic_load_n(&owner->ext[n].wrong_owner, __ATOMIC_ACQUIRE) == 0,
                    "each owned mbuf must invoke its own release callback exactly once");
        iface_check(&checks, owner->ext[n].data_valid,
                    "target initializer must attach the owned external data buffer");
        for (byte = 0; byte < PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE; ++byte)
            iface_check(&checks, owner->ext[n].bytes[byte] ==
                        (uint8_t)(n * 29u + byte * 37u + 5u),
                        "external buffer must retain the independent byte pattern");
    }
    release(NULL);
    for (n = 0; n < 2; ++n)
        iface_check(&checks, ps5_iface_callback_count(&owner->ext[n].completion) == 1,
                    "m_freem(NULL) must not trigger another release callback");
    return result_from_checks(checks);
}

static uint64_t ps5_mem_mbuf_run(struct ps5_mem_mbuf_owner *owner,
    struct ps5_mem_mbuf *a, struct ps5_mem_mbuf *b,
    int (*external_init)(void *, uint32_t, struct ps5_mem_mbuf *),
    void (*release)(struct ps5_mem_mbuf *), uint64_t text_base)
{
    unsigned n, byte;
    *(struct ps5_mem_mbuf **)((uint8_t *)a + PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET) = b;
    for (n = 0; n < 2; ++n) {
        struct ps5_mem_external *entry = &owner->ext[n];
        entry->expected = n == 0 ? a : b;
        if (!ps5_mem_mbuf_attach(entry->expected, entry, owner->free_thunk, external_init)) {
            release(a);
            if (n == 1 &&
                !ps5_iface_callback_wait(text_base, &owner->ext[0].completion, 256))
                return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        }
        volatile uint8_t *data = *(uint8_t **)((uint8_t *)entry->expected +
                                   PS5_BINDING_HELPERS_MBUF_M_DATA_FIELD_OFFSET);
        for (byte = 0; byte < PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE; ++byte)
            data[byte] = (uint8_t)(n * 29u + byte * 37u + 5u);
    }
    return ps5_mem_mbuf_after_free(owner, a, release, text_base);
}

static uint64_t ps5_mem_mbuf_fixture(const uint64_t uap[6])
{
    struct ps5_mem_mbuf_alloc_args args = {0, PS5_BINDING_HELPERS_MBUF_MT_DATA_VALUE, 0};
    struct ps5_mem_mbuf_owner *owner;
    struct ps5_mem_mbuf *a, *b;
    struct malloc_type *type;
    struct uma_zone *zone;
    void *(*zalloc)(struct uma_zone *, void *, int);
    int (*external_init)(void *, uint32_t, struct ps5_mem_mbuf *);
    void (*release)(struct ps5_mem_mbuf *);
    uint64_t result;
    struct ps5_cfi_route route;
    if (!ps5_vm_bases(uap))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    type = (struct malloc_type *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET);
    zone = *(struct uma_zone **)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_MBUF_ZONE_DATA_OFFSET);
    if (!ps5_vm_object((uintptr_t)zone) ||
        ((struct ps5_mem_type *)type)->magic != 0x3454f8e9u ||
        !ps5_vm_object(((struct ps5_mem_type *)type)->handle))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    zalloc = PS5_VM_FN(uap[1], PS5_BINDING_HELPERS_UMA_ZALLOC_ARG_TEXT_OFFSET,
                      void *(*)(struct uma_zone *, void *, int));
    external_init = PS5_VM_FN(uap[1], PS5_BINDING_HELPERS_MBUF_EXTERNAL_INIT_TEXT_OFFSET,
                             int (*)(void *, uint32_t, struct ps5_mem_mbuf *));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_M_FREEM_TEXT_OFFSET,
                        void (*)(struct ps5_mem_mbuf *));
    /* One small owner and two independent 256-byte external buffers live in
     * persistent M_TEMP storage; no callback ever references a module stack. */
    owner = ps5_iface_callback_alloc(uap[1], uap[3], sizeof(*owner));
    if (!ps5_vm_object((uintptr_t)owner))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    for (unsigned n = 0; n < 2; ++n) {
        owner->ext[n].bytes = ps5_iface_callback_alloc(uap[1], uap[3],
            PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE);
        if (!ps5_vm_object((uintptr_t)owner->ext[n].bytes)) {
            for (unsigned prior = 0; prior < n; ++prior)
                ps5_iface_callback_free(uap[1], uap[3], owner->ext[prior].bytes);
            ps5_iface_callback_free(uap[1], uap[3], owner);
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        }
    }
    /* mb_free_ext range-checks the ext_free callee (0x468164/0x4681ab, table TEXT+0x2ae950, 0x41 thunks): give it a CFI-valid
     * thunk whose int3 landing this module rewrites to ps5_mem_external_release. */
    __builtin_memset(&route, 0, sizeof(route));
    if (ps5_cfi_route_install(&ps5_route_kernel_env, uap[1], PS5_ROUTE_SPEC_EXT_FREE,
                              (uint64_t)(uintptr_t)&ps5_mem_external_release, &route)) {
        for (unsigned n = 0; n < 2; ++n)
            ps5_iface_callback_free(uap[1], uap[3], owner->ext[n].bytes);
        ps5_iface_callback_free(uap[1], uap[3], owner);
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    }
    owner->free_thunk = route.thunk_va;
    a = zalloc(zone, &args, PS5_BINDING_HELPERS_MBUF_M_NOWAIT_VALUE);
    b = zalloc(zone, &args, PS5_BINDING_HELPERS_MBUF_M_NOWAIT_VALUE);
    if (!ps5_vm_object((uintptr_t)a) || !ps5_vm_object((uintptr_t)b)) {
        if (ps5_vm_object((uintptr_t)a))
            release(a);
        if (ps5_vm_object((uintptr_t)b))
            release(b);
        (void)ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &route);
        for (unsigned n = 0; n < 2; ++n)
            ps5_iface_callback_free(uap[1], uap[3], owner->ext[n].bytes);
        ps5_iface_callback_free(uap[1], uap[3], owner);
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    }
    result = ps5_mem_mbuf_run(owner, a, b, external_init, release, uap[1]);
    /* every callback has returned unless the run timed out: then the route stays for a late entrant */
    if (((result >> 32) & 0xffu) != IFACE_STATUS_CALLBACK_TIMEOUT &&
        ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &route))
        result = IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    if (!owner->ext[0].armed && !owner->ext[1].armed) {
        for (unsigned n = 0; n < 2; ++n)
            ps5_iface_callback_free(uap[1], uap[3], owner->ext[n].bytes);
        ps5_iface_callback_free(uap[1], uap[3], owner);
    }
    return result;
}

static uint64_t
ps5_iface_function_mem(unsigned index, void *td, const uint64_t uap[6])
{
    switch (index) {
    case PS5_CASE_KIMPORTS_MALLOC_INDEX:
    case PS5_CASE_LOADER_MALLOC_INDEX:
    case PS5_CASE_KIMPORTS_FREE_INDEX:
    case PS5_CASE_LOADER_FREE_INDEX:
        return ps5_mem_malloc_fixture(uap);
    case PS5_CASE_LOADER_MALLOC_INIT_INDEX:
    case PS5_CASE_LOADER_MALLOC_UNINIT_INDEX:
        return ps5_mem_type_lifetime_fixture(td, uap);
    case PS5_CASE_KIMPORTS_COPYIN_INDEX:
    case PS5_CASE_LOADER_COPYIN_INDEX:
        return ps5_mem_copy_bounds_fixture(uap, 0);
    case PS5_CASE_KIMPORTS_COPYOUT_INDEX:
    case PS5_CASE_LOADER_COPYOUT_INDEX:
        return ps5_mem_copy_bounds_fixture(uap, 1);
    case PS5_CASE_KIMPORTS_COPYINSTR_INDEX:
    case PS5_CASE_LOADER_COPYINSTR_INDEX:
        return ps5_mem_copy_bounds_fixture(uap, 2);
    case PS5_CASE_KIMPORTS_CRFREE_INDEX:
    case PS5_CASE_LOADER_CRFREE_INDEX:
        return ps5_mem_credential_fixture(td, uap);
    case PS5_CASE_KIMPORTS_KMEM_MALLOC_INDEX:
    case PS5_CASE_LOADER_KMEM_MALLOC_INDEX:
    case PS5_CASE_KIMPORTS_KMEM_FREE_INDEX:
    case PS5_CASE_LOADER_KMEM_FREE_INDEX:
        return ps5_mem_kmem_fixture(uap);
    case PS5_CASE_KIMPORTS_KVA_FREE_INDEX:
    case PS5_CASE_LOADER_KVA_FREE_INDEX:
        return ps5_vm_page_fixture(uap, PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET);
    case PS5_CASE_LOADER_BZERO_INDEX:
    case PS5_CASE_LOADER_MEMSET_INDEX:
        if (!ps5_vm_bases(uap))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        return ps5_mem_bytes_fixture(
            PS5_VM_FN(uap[1], PS5_BINDING_LOADER_MEMSET_TEXT_OFFSET, void *(*)(void *, int, size_t)),
            PS5_VM_FN(uap[1], PS5_BINDING_LOADER_BZERO_TEXT_OFFSET, void (*)(void *, size_t)));
    case PS5_CASE_LOADER_ARC4RAND_INDEX:
        if (!ps5_vm_bases(uap))
            return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
        return ps5_iface_function_mem_random(PS5_VM_FN(uap[1],
            PS5_CASE_LOADER_ARC4RAND_TEXT_OFFSET,
            void (*)(void *, unsigned int, int)));
    case PS5_CASE_KIMPORTS_M_FREEM_INDEX:
    case PS5_CASE_LOADER_M_FREEM_INDEX:
        return ps5_mem_mbuf_fixture(uap);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
}
#endif
