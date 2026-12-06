#ifndef PS5_IFACE_LAYOUT_FILE_NET_H
#define PS5_IFACE_LAYOUT_FILE_NET_H
#include "function_socket.h"
struct uma_zone;
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "../runtime/cfi_route.h"

struct ps5_io_mbuf_args {
    int32_t flags;
    uint16_t type;
    uint16_t padding;
};
_Static_assert(sizeof(struct ps5_io_mbuf_args) ==
    PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_SIZE_VALUE, "native mbuf alloc arg extent");
_Static_assert(offsetof(struct ps5_io_mbuf_args, flags) ==
    PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_FLAGS_FIELD_OFFSET, "mbuf alloc flags");
_Static_assert(offsetof(struct ps5_io_mbuf_args, type) ==
    PS5_BINDING_HELPERS_MBUF_ALLOC_ARGS_TYPE_FIELD_OFFSET, "mbuf alloc type");

/* Owned UMA-zone mbufs exercise their independently initialized fields and
 * the target's synchronous external-free callback chain. The freed mbufs are
 * never revisited; callback state lives through the synchronous m_freem. */
struct ps5_io_ext_state {
    struct ps5_iface_callback_completion completion;
    struct mbuf *expected;
    unsigned invalid;
    uint8_t *bytes;
};
_Static_assert(2 * sizeof(struct ps5_io_ext_state) <= 256,
               "two callback owners must fit one 256-byte pinned allocation");

static void ps5_io_ext_free(struct mbuf *mbuf, void *opaque, void *unused)
{
    struct ps5_io_ext_state *state = opaque;
    if (mbuf != state->expected || unused != NULL)
        __atomic_fetch_add(&state->invalid, 1, __ATOMIC_RELAXED);
    ps5_iface_callback_mark(&state->completion);
}

static uint64_t ps5_io_mbuf_case(unsigned which, unsigned field,
                                 void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_ext_state *state = NULL;
    struct mbuf *mbufs[2] = {NULL, NULL};
    struct ps5_io_mbuf_args args = {0, PS5_BINDING_HELPERS_MBUF_MT_DATA_VALUE, 0};
    uint32_t original_flags[2] = {0};
    struct uma_zone *zone;
    unsigned i, armed = 0, timed_out = 0;
    struct ps5_cfi_route route;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid owned mbuf context"))
        return ps5_io_result(checks);
    /* The zone constructor takes a typed eight-byte flags/type record. */
    zone = *(struct uma_zone **)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_MBUF_ZONE_DATA_OFFSET);
    if (!iface_check(&checks, ps5_io_pointer((uintptr_t)zone),
                     "live native mbuf zone"))
        return ps5_io_result(checks);
    state = ps5_iface_callback_alloc(uap[1], uap[3], 2 * sizeof(*state));
    if (!iface_check(&checks, ps5_io_pointer((uintptr_t)state),
                     "allocate persistent two-mbuf callback state"))
        return ps5_io_result(checks);
    /* mb_free_ext range-checks the ext_free callee (0x468164/0x4681ab: (r15-TEXT-0x2ae950)>>>3 <= 0x40 else ud2): hand the
     * kernel a CFI-valid thunk whose landing this module rewrites to ps5_io_ext_free, restored after m_freem. */
    __builtin_memset(&route, 0, sizeof(route));
    if (!iface_check(&checks, ps5_cfi_route_install(&ps5_route_kernel_env, uap[1], PS5_ROUTE_SPEC_EXT_FREE,
                                                    (uint64_t)(uintptr_t)&ps5_io_ext_free, &route) == 0,
                     "CFI route for the mbuf ext_free thunk installs on stock bytes"))
        return ps5_io_result(checks);
    for (i = 0; i != 2; ++i) {
        uint32_t *flags;
        mbufs[i] = PS5_IO_FN(uap, PS5_BINDING_HELPERS_UMA_ZALLOC_ARG_TEXT_OFFSET,
            void *(*)(struct uma_zone *, void *, int))
            (zone, &args, PS5_BINDING_HELPERS_MBUF_M_NOWAIT_VALUE);
        if (!iface_check(&checks, ps5_io_pointer((uintptr_t)mbufs[i]),
                         "private nonwaiting mbuf zone allocation"))
            goto release;
        if (!iface_check(&checks,
            *(struct mbuf **)((uint8_t *)mbufs[i] +
                PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET) == NULL &&
            *(const uint32_t *)((const uint8_t *)mbufs[i] +
                PS5_BINDING_HELPERS_MBUF_M_LEN_FIELD_OFFSET) == 0,
            "target mbuf zone constructor initializes next and length")) {
            /* Bound cleanup even when the observed constructor invariant fails. */
            *(struct mbuf **)((uint8_t *)mbufs[i] +
                PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET) = NULL;
            goto release;
        }
        flags = (uint32_t *)((uint8_t *)mbufs[i] +
            PS5_BINDING_HELPERS_MBUF_M_FLAGS_FIELD_OFFSET);
        original_flags[i] = *flags;
        if (!iface_check(&checks,
            (original_flags[i] & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE) == 0,
            "plain mbuf constructor owns no prior external buffer"))
            goto release;
        state[i].expected = mbufs[i];
        state[i].bytes = PS5_IO_FN(uap, PS5_BINDING_HELPERS_MALLOC_TEXT_OFFSET,
            void *(*)(size_t, struct malloc_type *, int))
            (PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE,
             (void *)(uintptr_t)(uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET),
             PS5_BINDING_HELPERS_MBUF_M_NOWAIT_VALUE);
        if (!iface_check(&checks, ps5_io_pointer((uintptr_t)state[i].bytes),
                         "allocate supported external mbuf buffer"))
            goto release;
        state[i].bytes[0] = (uint8_t)(0xa5u + i);
        if (!ps5_io_errno(&checks,
            PS5_IO_FN(uap, PS5_BINDING_HELPERS_MBUF_EXTERNAL_INIT_TEXT_OFFSET,
                int (*)(void *, uint32_t, struct mbuf *))
                (state[i].bytes, PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE,
                 mbufs[i]), 0,
            "initialize private external mbuf storage")) {
            *flags = original_flags[i];
            goto release;
        }
        if (!iface_check(&checks,
            (*flags & PS5_BINDING_HELPERS_MBUF_EXT_FLAG_VALUE) != 0 &&
            *(uint8_t **)((uint8_t *)mbufs[i] +
                PS5_BINDING_HELPERS_MBUF_M_DATA_FIELD_OFFSET) == state[i].bytes &&
            *(const uint32_t *)((const uint8_t *)mbufs[i] +
                PS5_BINDING_HELPERS_MBUF_EXT_REFCNT_FIELD_OFFSET) == 1,
            "native external storage has exclusive owned reference")) {
            *flags = original_flags[i];
            goto release;
        }
        *(void **)((uint8_t *)mbufs[i] +
            PS5_BINDING_HELPERS_MBUF_EXT_FREE_FIELD_OFFSET) =
            (void *)(uintptr_t)route.thunk_va;
        *(void **)((uint8_t *)mbufs[i] +
            PS5_BINDING_HELPERS_MBUF_EXT_ARG1_FIELD_OFFSET) = &state[i];
        *(void **)((uint8_t *)mbufs[i] +
            PS5_BINDING_HELPERS_MBUF_EXT_ARG2_FIELD_OFFSET) = NULL;
        uint32_t *type_flags = (uint32_t *)((uint8_t *)mbufs[i] +
            PS5_BINDING_HELPERS_MBUF_EXT_TYPE_FLAGS_FIELD_OFFSET);
        *type_flags = (*type_flags & ~0xffu) |
            PS5_BINDING_HELPERS_MBUF_EXT_MOD_TYPE_VALUE;
        armed++;
        /* Once armed, leave the external flag and final reference untouched
         * until synchronous m_freem has invoked this callback. */
    }
    *(uint32_t *)((uint8_t *)mbufs[0] +
        PS5_BINDING_HELPERS_MBUF_M_LEN_FIELD_OFFSET) =
        PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE;
    *(uint32_t *)((uint8_t *)mbufs[1] +
        PS5_BINDING_HELPERS_MBUF_M_LEN_FIELD_OFFSET) =
        PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE;
    *(struct mbuf **)((uint8_t *)mbufs[0] +
        PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET) = mbufs[1];
    if (which == 0) {
        iface_check(&checks, field <= 0x10 &&
            *(void **)((uint8_t *)mbufs[0] + field) == state[0].bytes &&
            *(void **)((uint8_t *)mbufs[1] + field) == state[1].bytes,
            "target external initializer sets independently owned m_data");
    } else if (which == 1) {
        iface_check(&checks, field <= 0x18 &&
            *(const uint32_t *)((const uint8_t *)mbufs[0] + field) ==
                PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE &&
            *(const uint32_t *)((const uint8_t *)mbufs[1] + field) ==
                PS5_BINDING_HELPERS_MBUF_EXT_SUPPORTED_SIZE_VALUE,
            "initialized mbuf data length matches both external buffers");
    } else {
        iface_check(&checks, field == 0 &&
            *(struct mbuf **)((uint8_t *)mbufs[0] + field) == mbufs[1] &&
            *(struct mbuf **)((uint8_t *)mbufs[1] + field) == NULL,
            "typed m_next links exactly two owned mbufs");
    }
release:
    /* m_freem saves m_next before each free and invokes the final ext-free
     * callbacks synchronously; its return retires every module callback.
     * Even a missed callback cannot outlive this stack state or the buffers. */
    if (ps5_io_pointer((uintptr_t)mbufs[0]) &&
        ps5_io_pointer((uintptr_t)mbufs[1])) {
        *(struct mbuf **)((uint8_t *)mbufs[0] +
            PS5_BINDING_HELPERS_MBUF_NEXT_FIELD_OFFSET) = mbufs[1];
        PS5_IO_FN(uap, PS5_BINDING_HELPERS_M_FREEM_TEXT_OFFSET,
            void (*)(struct mbuf *))(mbufs[0]);
    } else {
        for (i = 0; i != 2; ++i)
            if (ps5_io_pointer((uintptr_t)mbufs[i]))
                PS5_IO_FN(uap, PS5_BINDING_HELPERS_M_FREEM_TEXT_OFFSET,
                    void (*)(struct mbuf *))(mbufs[i]);
    }
    PS5_IO_FN(uap, PS5_BINDING_HELPERS_M_FREEM_TEXT_OFFSET,
        void (*)(struct mbuf *))(NULL);
    for (i = 0; i != armed; ++i) {
        if (!ps5_iface_callback_wait(uap[1], &state[i].completion, 256))
            timed_out = 1;
        if (!timed_out)
            iface_check(&checks,
                ps5_iface_callback_count(&state[i].completion) == 1 &&
                __atomic_load_n(&state[i].invalid, __ATOMIC_RELAXED) == 0,
                "each owned external mbuf freed exactly once with matching args");
    }
    /* Callbacks have all returned (or were never armed): put the stock int3 landing back. On a timeout the route stays so a late
     * kernel entrant still reaches a valid handler. */
    if (!timed_out && ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &route))
        iface_check(&checks, 0, "stock int3 landing restored after the mbuf callbacks");
    /* Both 256-byte external buffers and their <=256-byte callback owner stay
     * pinned after registration, including PASS: a late kernel entrant may
     * have fetched either callback argument or an external payload pointer. */
    return timed_out ?
        IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1) :
        ps5_io_result(checks);
}

static uint64_t ps5_iface_layout_file_net(unsigned index, void *td,
                                          const uint64_t uap[6])
{
    unsigned operation, field = 0;
    switch (index) {
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_FILE_F_DATA_INDEX:
        operation = PS5_IO_OP_FILE_LAYOUT;
        field = PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_FILE_F_DATA_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_IOV_INDEX:
        operation = PS5_IO_OP_UIO;
        field = PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_IOV_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_IOVCNT_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (1u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_IOVCNT_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_OFFSET_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (2u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_OFFSET_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_RESID_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (3u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_RESID_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_RW_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (4u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_RW_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_SEGFLG_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (5u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_SEGFLG_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_TD_INDEX:
        operation = PS5_IO_OP_UIO;
        field = (6u << 16) | PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_UIO_UIO_TD_FIELD_OFFSET; break;
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_DATA_INDEX:
        return ps5_io_mbuf_case(0,
            PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_DATA_FIELD_OFFSET, td, uap);
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_LEN_INDEX:
        return ps5_io_mbuf_case(1,
            PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_LEN_FIELD_OFFSET, td, uap);
    case PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_NEXT_INDEX:
        return ps5_io_mbuf_case(2,
            PS5_CASE_LAYOUT_FILE_NET_KABI_OFFSET_MBUF_M_NEXT_FIELD_OFFSET, td, uap);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    return ps5_io_network(operation, field, td, uap);
}
#endif
