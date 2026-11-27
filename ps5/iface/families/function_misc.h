/* Typed PS5 miscellaneous calls. Unadapted native fixtures remain NI. */
#ifndef PS5_IFACE_FAMILY_FUNCTION_MISC_H
#define PS5_IFACE_FAMILY_FUNCTION_MISC_H

#include "function_file_vfs.h"
#ifndef PS5_ROUTE_KERNEL_ENV
#define PS5_ROUTE_KERNEL_ENV 1
#endif
#include "../runtime/cfi_route.h"
#include "function_time.h"
#include "function_proc_thread.h"
#include "../runtime_witness.h"
#include "../runtime/clone_extension.h"
struct thread;
struct syscall_args;
struct ucred;
struct filecaps;


static uint64_t
ps5_misc_kva(uintptr_t subject, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    const uint64_t extent = 0x4000;
    uint64_t first, second;
    uint64_t (*reserve)(uint64_t) = (uint64_t (*)(uint64_t))subject;
    void (*release)(uint64_t, uint64_t) = (void (*)(uint64_t, uint64_t))(uintptr_t)
        (uap[1] + PS5_BINDING_KIMPORTS_KVA_FREE_TEXT_OFFSET);
    first = reserve(extent);
    IFACE_SHARED_KVA_RESERVED(&checks, first);
    if (!iface_check(&checks, kernel_object(first) && !(first & (extent - 1)),
                     "first owned target-page reservation is aligned")) {
        if (kernel_object(first)) release(first, extent);
        return result_from_checks(checks);
    }
    second = reserve(extent);
    IFACE_SHARED_KVA_RESERVED(&checks, second);
    iface_check(&checks, kernel_object(second) && !(second & (extent - 1)) &&
        ((second > first && second - first >= extent) ||
         (first > second && first - second >= extent)),
        "independent owned KVA reservations do not overlap");
    if (kernel_object(second) && second != first) release(second, extent);
    release(first, extent);
    return result_from_checks(checks);
}
static uint64_t
ps5_misc_file(unsigned operation, uintptr_t subject, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_iovec iov;
    struct ps5_io_uio uio;
    struct file *held = NULL, *again = NULL;
    unsigned char byte = 0x73;
    int fd = -1, duplicate = -1, error;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid owned file context"))
        return result_from_checks(checks);
    error = ps5_io_open(td, uap, "/dev/null", 2 | 4 | 0x100000);
    if (!ps5_io_errno(&checks, error, 0, "open owned native null descriptor"))
        goto out;
    fd = (int)*(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
    if (!iface_check(&checks, fd >= 0 && fd <= 1048576, "owned descriptor")) {
        fd = -1;
        goto out;
    }
    if (operation == 6) {
        error = ps5_io_get(td, uap, fd, &held);
        if (!ps5_io_errno(&checks, error, 0, "hold owned file for installation") ||
            !iface_check(&checks, ps5_io_pointer((uintptr_t)held), "live held file"))
            goto out;
        iface_check(&checks,
            *(const uint32_t *)((const uint8_t *)held + PS5_BINDING_HELPERS_FILE_F_COUNT_FIELD_OFFSET) >= 2,
            "owned installed file retains both descriptor and lookup references");
        error = ((int (*)(struct thread *, struct file *, int *, int,
            struct filecaps *))subject)(td, held, &duplicate, 0x100000, NULL);
        if (!ps5_io_errno(&checks, error, 0, "install duplicate owned descriptor"))
            goto out;
        error = ps5_io_get(td, uap, duplicate, &again);
        if (ps5_io_errno(&checks, error, 0, "resolve installed descriptor"))
            IFACE_SHARED_FINSTALL_IDENTITY(&checks, again, held);
    } else {
        int (*io)(struct thread *, int, struct uio *, int64_t) =
            (int (*)(struct thread *, int, struct uio *, int64_t))subject;
        ps5_io_uio_init(&uio, &iov, &byte, 1, operation == 4 ? 0 : 1, td);
        error = io(td, fd, (void *)&uio, 0);
        if (ps5_io_errno(&checks, error, 0, "native null-device positioned IO")) {
            uint64_t returned = *(const uint64_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_URETOFF_FIELD_OFFSET);
            if (operation == 4)
                IFACE_SHARED_PREAD_EOF(&checks, uio.resid, returned, byte == 0x73);
            else
                IFACE_SHARED_PWRITE_TRANSFER(&checks, uio.resid, returned);
        }
        ps5_io_errno(&checks, io(td, -1, (void *)&uio, 0), 9,
                     "positioned IO rejects invalid descriptor");
    }
out:
    if (ps5_io_pointer((uintptr_t)again))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, again), 0,
                     "release duplicate lookup hold");
    ps5_io_close(&checks, td, uap, duplicate);
    ps5_io_close(&checks, td, uap, fd);
    if (ps5_io_pointer((uintptr_t)held))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, held), 0,
                     "release final original lookup hold");
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_socket(unsigned operation, uintptr_t subject, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct ps5_io_addr address, peer;
    struct sockaddr *name = NULL;
    int fd = -1, other = -1, error;
    unsigned length;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid owned socket context"))
        return result_from_checks(checks);
    fd = ps5_io_socket(&checks, td, uap, operation == 7 ? 1 : 2);
    if (fd < 0 || !ps5_io_bound(&checks, td, uap, fd, &address))
        goto out;
    if (operation == 7) {
        uint64_t args[2] = {(uint64_t)fd, 1};
        int (*listen)(struct thread *, struct listen_args *) =
            (int (*)(struct thread *, struct listen_args *))subject;
        ps5_io_errno(&checks, listen(td, (void *)args), 0,
                     "listen on private nonblocking bound stream socket");
        args[0] = (uint64_t)-1;
        ps5_io_errno(&checks, listen(td, (void *)args), 9,
                     "listen rejects invalid descriptor");
    } else {
        int (*getpeer)(struct thread *, int, struct sockaddr **, unsigned int *) =
            (int (*)(struct thread *, int, struct sockaddr **, unsigned int *))subject;
        other = ps5_io_socket(&checks, td, uap, 2);
        if (other < 0 || !ps5_io_bound(&checks, td, uap, other, &peer))
            goto out;
        error = PS5_IO_FN(uap, PS5_IO_CONNECT,
            int (*)(struct thread *, int, int, struct sockaddr *))
            (td, -100, fd, (void *)&peer);
        if (!ps5_io_errno(&checks, error, 0, "connect UDP to owned loopback endpoint"))
            goto out;
        length = sizeof(peer);
        error = getpeer(td, fd, &name, &length);
        if (ps5_io_errno(&checks, error, 0, "query real connected UDP peer") &&
            iface_check(&checks, ps5_io_pointer((uintptr_t)name) &&
                length == sizeof(peer), "complete allocated peer address")) {
            const struct ps5_io_addr *observed = (const void *)name;
            IFACE_SHARED_PEER_ENDPOINT(&checks,
                observed->sin_family == peer.sin_family &&
                observed->sin_port == peer.sin_port &&
                observed->sin_addr.s_addr == peer.sin_addr.s_addr);
        }
        if (ps5_io_pointer((uintptr_t)name)) {
            PS5_IO_FN(uap, PS5_IO_FREE, void (*)(void *, struct malloc_type *))
                (name, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME));
            name = NULL;
        }
        length = sizeof(peer);
        ps5_io_errno(&checks, getpeer(td, other, &name, &length), 57,
                     "peer query rejects unconnected owned endpoint");
    }
out:
    if (ps5_io_pointer((uintptr_t)name))
        PS5_IO_FN(uap, PS5_IO_FREE, void (*)(void *, struct malloc_type *))
            (name, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME));
    ps5_io_close(&checks, td, uap, other);
    ps5_io_close(&checks, td, uap, fd);
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_yield(void *td, uintptr_t subject)
{
    struct iface_checks checks = {0, 0};
    uintptr_t observed;
    uint32_t nesting;
    if (!iface_check(&checks, kernel_object((uintptr_t)td), "valid invoking thread"))
        return result_from_checks(checks);
    nesting = *(const volatile uint32_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET);
    /* Ordinary syscall context only: no held fixture locks or critical section. */
    if (!iface_check(&checks, nesting == 0, "yield outside a critical section"))
        return result_from_checks(checks);
    ((void (*)(int))subject)(-2);
    __asm__ volatile("movq %%gs:0, %0" : "=r"(observed));
    IFACE_SHARED_YIELD(&checks, observed == (uintptr_t)td &&
        *(const volatile uint32_t *)((const uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) == nesting);
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_printf(uintptr_t subject)
{
    struct iface_checks checks = {0, 0};
    int written = ((int (*)(const char *, ...))subject)("%s", "");
    IFACE_SHARED_PRINTF_EMPTY(&checks, written);
    return result_from_checks(checks);
}
static uint64_t
ps5_misc_wait6(void *td, uintptr_t subject)
{
    struct iface_checks checks = {0, 0};
    int status = 0x6ac54217;
    int (*wait6)(struct thread *, int, int64_t, int *, int, void *, void *) =
        (int (*)(struct thread *, int, int64_t, int *, int, void *, void *))subject;
    if (!iface_check(&checks, kernel_object((uintptr_t)td),
        "real invoking thread required for bounded no-child wait"))
        return result_from_checks(checks);
    {
        int error = wait6(td, 0 /* P_PID; idtype 1 is P_PPID, unsupported by wait6 */, INT32_MAX, &status, 0x11 /* WNOHANG|WEXITED: wait6 rejects options without WEXITED/WUNTRACED/WCONTINUED/WTRAPPED */, NULL, NULL);
        if (!iface_check(&checks, error == 10 && status == 0x6ac54217,
            "nonexistent child reports ECHILD without altering output"))
            iface_observe(td, ((uint64_t)(uint32_t)status << 16) | (uint64_t)(error & 0xffff)); /* errno | status << 16 */
    }
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_fpugetregs(void *td, uintptr_t subject)
{
    struct iface_checks checks = {0, 0};
    int (*get)(struct thread *) = (int (*)(struct thread *))subject;
    if (!iface_check(&checks, kernel_object((uintptr_t)td),
        "real invoking thread required for native FPU state"))
        return result_from_checks(checks);
    {
        int error = get(td);
        /* fpugetregs returns the FPU ownership state (_MC_FPOWNED_NONE/FPU/PCB = 0x20000/0x20001/0x20002); observed 0x20001 on 10.60 */
        if (!iface_check(&checks, error >= 0x20000 && error <= 0x20002, "native FPU query reports a valid ownership state on invoking thread"))
            iface_observe(td, (uint64_t)(uint32_t)error);
    }
    return result_from_checks(checks);
}

typedef struct cap_rights { uint64_t cr_rights[2]; } cap_rights_t;

static uint64_t
ps5_misc_rights_state(cap_rights_t *result, cap_rights_t *value, int guards)
{
    struct iface_checks checks = {0, 0};
    /* Native CAP_RIGHTS_VERSION=0, CAP_READ/WRITE bits and valid index tags.
     * Target producer/consumer proof: ps5_target_caps_evidence.json:15-18. */
    IFACE_SHARED_RIGHTS_INIT(&checks, result == value &&
        value->cr_rights[0] == 0x0200000000000003ULL &&
        value->cr_rights[1] == 0x0400000000000000ULL && guards);
    value->cr_rights[0] &= ~2ULL;
    IFACE_SHARED_RIGHTS_MUTATE(&checks,
        value->cr_rights[0] == 0x0200000000000001ULL &&
        value->cr_rights[1] == 0x0400000000000000ULL && guards);
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_rights(uintptr_t target)
{
    struct {
        uint64_t before;
        cap_rights_t value;
        uint64_t after;
    } owned = {0x91b6d4a23c7850efULL, {{0, 0}}, 0x91b6d4a23c7850efULL};
    cap_rights_t *(*initialize)(int, cap_rights_t *, ...) =
        (cap_rights_t *(*)(int, cap_rights_t *, ...))target;
    cap_rights_t *result = initialize(0, &owned.value,
        0x0200000000000001ULL, 0x0200000000000002ULL, 0ULL);
    return ps5_misc_rights_state(result, &owned.value,
        owned.before == 0x91b6d4a23c7850efULL &&
        owned.after == 0x91b6d4a23c7850efULL);
}

static uint64_t
ps5_misc_credential(void *td, uintptr_t hold_target, uintptr_t release_target)
{
    struct iface_checks checks = {0, 0};
    struct ucred *cred, *held;
    uint32_t prior;
    struct ucred *(*hold)(struct ucred *) =
        (struct ucred *(*)(struct ucred *))hold_target;
    void (*release)(struct ucred *) = (void (*)(struct ucred *))release_target;
    if (!iface_check(&checks, kernel_object((uintptr_t)td),
                     "invalid invoking thread pointer"))
        return result_from_checks(checks);
    cred = *(struct ucred **)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_REALUCRED_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object((uintptr_t)cred) &&
                     *(const volatile uint32_t *)((const uint8_t *)cred + PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET) > 0,
                     "caller has no owned live credential"))
        return result_from_checks(checks);
    prior = *(const volatile uint32_t *)((const uint8_t *)cred +
        PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET);
    held = hold(cred);
    IFACE_SHARED_CRHOLD_IDENTITY(&checks, held, cred);
    if (!iface_check(&checks, kernel_object((uintptr_t)held),
        "held credential is a live kernel reference"))
        return result_from_checks(checks);
    IFACE_SHARED_CRHOLD_REFS(&checks, *(const volatile uint32_t *)((const uint8_t *)cred +
        PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET));
    iface_check(&checks, held == cred &&
        *(const volatile uint32_t *)((const uint8_t *)cred +
            PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET) == prior + 1,
        "native hold increased this credential's reference count exactly once");
    /* Release the returned reference, not a pointer manufactured by this fixture. */
    release(held);
    IFACE_SHARED_CRFREE_REFS(&checks, *(const volatile uint32_t *)((const uint8_t *)cred +
        PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET));
    iface_check(&checks, *(const volatile uint32_t *)((const uint8_t *)cred +
        PS5_BINDING_HELPERS_UCRED_CR_REF_FIELD_OFFSET) == prior,
        "native release restored the independently observed reference count");
    IFACE_SHARED_CREDENTIAL_IDENTITY(&checks,
        *(struct ucred **)((uint8_t *)td + PS5_BINDING_INLINE_STRUCT_THREAD_TD_REALUCRED_FIELD_OFFSET), cred);
    return result_from_checks(checks);
}
typedef int (*ps5_misc_compare_fn)(const void *, const void *, size_t);

static uint64_t
ps5_misc_compare(ps5_misc_compare_fn compare)
{
    struct iface_checks checks = {0, 0};
    unsigned char a[129] = {0}, b[129] = {0};
    IFACE_SHARED_COMPARE(&checks, compare, a, b, 128);
    b[127] = 1;
    iface_check(&checks, compare(a, b, 128) != 0,
                "comparison missed independently different final byte");
    IFACE_SHARED_COMPARE(&checks, compare, a, b, 0);
    iface_check(&checks, a[128] == 0 && b[128] == 0,
                "comparison changed an owned buffer boundary");
    return result_from_checks(checks);
}

static uint64_t
ps5_misc_privilege_result(int error)
{
    struct iface_checks checks = {0, 0};
    IFACE_SHARED_PRIV_CHECK(&checks, error);
    return result_from_checks(checks);
}

/* Only the user runtime's already-private process vector/table is modified.
 * The exchange is copied through typed copyin/out; its kernel owner is heap
 * persistent across the three separately entered user-origin 504 calls. */
struct ps5_misc_clone_owner {
    struct ps5_iface_callback_completion fired;
    uintptr_t slot, original, vector, table, text_base, data_base;
    uint32_t index, kind, in_flight, failed;
    struct ps5_cfi_route route;      /* CFI-valid thunk the kernel calls instead of the module handler */
};
_Static_assert(PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET ==
               IFACE_CLONE_OWNER_OFFSET &&
               PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET ==
               IFACE_CLONE_EXTENSION_OFFSET &&
               PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_VALUE ==
               IFACE_CLONE_EXTENSION_MAGIC &&
               PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_ACTIVE_FIELD_OFFSET ==
               IFACE_CLONE_ACTIVE_OFFSET &&
               PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_SYSCALL_FIELD_OFFSET ==
               IFACE_CLONE_SYSCALL_ORIGINAL_OFFSET &&
               PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_FETCH_FIELD_OFFSET ==
               IFACE_CLONE_FETCH_ORIGINAL_OFFSET &&
               PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_SET_FIELD_OFFSET ==
               IFACE_CLONE_SET_ORIGINAL_OFFSET &&
               PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_TRAP_FIELD_OFFSET ==
               IFACE_CLONE_TRAP_ORIGINAL_OFFSET,
               "typed private clone owner extension agrees with runtime ABI");
_Static_assert((PS5_BINDING_HELPERS_SYSENTVEC_STOCK_677_DATA_OFFSET & 0xfff) &&
               (PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_DATA_OFFSET & 0xfff) &&
               (PS5_BINDING_HELPERS_SYSENTVEC_STOCK_734_ALT_DATA_OFFSET & 0xfff),
               "all independently bound native stock vectors lack clone alignment");
static inline struct iface_clone_extension_v1 *
ps5_misc_clone_extension(uintptr_t vector)
{
    return (struct iface_clone_extension_v1 *)(vector +
        PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET);
}
/* Only the loader's page-aligned PRIVATE clone has a mode extension. The
 * independently bound stock vectors are unaligned; never inspect their
 * memory beyond the native 0x200-byte vector. After a successful owned
 * trigger returns/joins and active drains, no pre-fetched handler remains
 * when the loader restores a stock vector. Timeout retains the clone. */
static uintptr_t
ps5_misc_clone_vector(struct thread *td)
{
    uintptr_t process, vector;
    if (!kernel_object((uintptr_t)td))
        return 0;
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!kernel_object(process))
        return 0;
    vector = *(const uintptr_t *)(process +
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
    if (!kernel_object(vector) || (vector & 0xfff))
        return 0;
    return vector;
}
static struct ps5_misc_clone_owner *
ps5_misc_clone_owner_for(struct thread *td)
{
    uintptr_t vector = ps5_misc_clone_vector(td), owner;
    struct ps5_misc_clone_owner *state;
    if (!vector ||
        *(const uint64_t *)(vector +
            PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET) !=
            PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_VALUE)
        return NULL;
    owner = __atomic_load_n((const uintptr_t *)(vector +
        PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
        __ATOMIC_ACQUIRE);
    state = (struct ps5_misc_clone_owner *)owner;
    return kernel_object(owner) && state->vector == vector ? state : NULL;
}
struct ps5_misc_clone_dispatch {
    struct ps5_misc_clone_owner *state;
    struct iface_clone_extension_v1 *extension;
    uintptr_t original;
};
static unsigned
ps5_misc_clone_snapshot_offset(unsigned kind)
{
    switch (kind) {
    case 1: return PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_SYSCALL_FIELD_OFFSET;
    case 2: return PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_FETCH_FIELD_OFFSET;
    case 3: return PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_SET_FIELD_OFFSET;
    case 4: return PS5_BINDING_HELPERS_PRIVATE_VECTOR_ORIGINAL_TRAP_FIELD_OFFSET;
    default: return 0;
    }
}
static int
ps5_misc_clone_begin(struct thread *td, unsigned kind, uintptr_t handler,
                     struct ps5_misc_clone_dispatch *call)
{
    uintptr_t vector = ps5_misc_clone_vector(td);
    unsigned field = ps5_misc_clone_snapshot_offset(kind);
    struct ps5_misc_clone_owner *state;
    if (!vector || !field || !call)
        return 0;
    call->extension = ps5_misc_clone_extension(vector);
    if (!ps5_iface_private_hook_enter(call->extension))
        return 0;
    call->original = __atomic_load_n((const uintptr_t *)(vector + field),
        __ATOMIC_ACQUIRE);
    if (!((kind == 4 && !call->original) ||
          (kernel_object(call->original) && call->original != handler))) {
        ps5_iface_private_hook_leave(call->extension);
        return 0;
    }
    state = ps5_misc_clone_owner_for(td);
    call->state = state && state->kind == kind &&
        state->original == call->original ? state : NULL;
    return 1;
}
static int
ps5_misc_clone_syscall(struct thread *td, void *args)
{
    struct ps5_misc_clone_dispatch call = {0};
    int result;
    if (!ps5_misc_clone_begin(td, 1, (uintptr_t)ps5_misc_clone_syscall,
                              &call)) return 22;
    if (call.state) {
        __atomic_add_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
        ps5_iface_callback_mark(&call.state->fired);
    }
    result = ((int (*)(struct thread *, void *))call.original)(td, args);
    if (call.state)
        __atomic_sub_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
    ps5_iface_private_hook_leave(call.extension);
    return result;
}
static int
ps5_misc_clone_fetch(struct thread *td, struct syscall_args *args)
{
    struct ps5_misc_clone_dispatch call = {0};
    int result;
    if (!ps5_misc_clone_begin(td, 2, (uintptr_t)ps5_misc_clone_fetch,
                              &call)) return 22;
    if (call.state) {
        __atomic_add_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
        ps5_iface_callback_mark(&call.state->fired);
    }
    result = ((int (*)(struct thread *, struct syscall_args *))call.original)
        (td, args);
    if (call.state)
        __atomic_sub_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
    ps5_iface_private_hook_leave(call.extension);
    return result;
}
static void
ps5_misc_clone_set(struct thread *td, int error)
{
    struct ps5_misc_clone_dispatch call = {0};
    if (!ps5_misc_clone_begin(td, 3, (uintptr_t)ps5_misc_clone_set,
                              &call)) return;
    if (call.state) {
        __atomic_add_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
        ps5_iface_callback_mark(&call.state->fired);
    }
    ((void (*)(struct thread *, int))call.original)(td, error);
    if (call.state)
        __atomic_sub_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
    ps5_iface_private_hook_leave(call.extension);
}
static int
ps5_misc_clone_trap(struct thread *td)
{
    struct ps5_misc_clone_dispatch call = {0};
    int result;
    if (!ps5_misc_clone_begin(td, 4, (uintptr_t)ps5_misc_clone_trap,
                              &call)) return 22;
    if (call.state) {
        __atomic_add_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
        ps5_iface_callback_mark(&call.state->fired);
    }
    result = call.original ?
        ((int (*)(struct thread *))call.original)(td) : 1;
    if (call.state)
        __atomic_sub_fetch(&call.state->in_flight, 1u, __ATOMIC_ACQ_REL);
    ps5_iface_private_hook_leave(call.extension);
    return result;
}

static int
ps5_misc_clone_extension_valid(uintptr_t vector, uint64_t vector_bytes)
{
    return vector_bytes >= IFACE_CLONE_EXTENSION_OFFSET +
            sizeof(struct iface_clone_extension_v1) &&
        vector <= UINTPTR_MAX -
            PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET &&
        *(const uint64_t *)(vector +
            PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_OFFSET_FIELD_OFFSET) ==
            PS5_BINDING_HELPERS_IFACE_CLONE_OWNER_MAGIC_VALUE;
}

/* Pure bounds check, also exercised with wrong-but-valid clone pointers by
 * the host test. `field` is only a generator-checked typed binding. */
static int
ps5_misc_clone_location(unsigned kind,
    const struct iface_runtime_callback_v2 *exchange,
    uintptr_t process_vector, uintptr_t observed_table,
    unsigned field, uintptr_t *slot)
{
    uintptr_t relative, extent;
    if (process_vector != exchange->clone_vector ||
        observed_table != exchange->clone_table || !process_vector || !observed_table)
        return 0;
    if (kind == 1) {
        relative = 504u * PS5_BINDING_KABI_SIZE_SYSENT_VALUE + field;
        extent = exchange->table_bytes;
        *slot = exchange->clone_table + relative;
    } else {
        relative = field;
        extent = exchange->vector_bytes;
        *slot = exchange->clone_vector + relative;
    }
    return relative <= extent && extent - relative >= sizeof(uintptr_t) &&
        *slot >= (kind == 1 ? exchange->clone_table : exchange->clone_vector) &&
        !(*slot & (sizeof(uintptr_t) - 1));
}

static uint64_t
ps5_misc_clone_callback(unsigned kind, unsigned field, void *td,
                        const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct iface_runtime_witness_v1 witness;
    struct iface_runtime_callback_v2 exchange;
    struct ps5_misc_clone_owner *state;
    uintptr_t process, vector, table, slot, module_handler;
    if (!iface_check(&checks,
        ps5_iface_load_callback_exchange(uap, &witness, &exchange),
        "typed copyin of owned private-vector callback exchange"))
        return result_from_checks(checks);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff) &&
        kernel_object(uap[3]) && !(uap[3] & 0xfff),
        "live current callback context"))
        return result_from_checks(checks);
    if (!iface_check(&checks,
        kind == 4 ? (witness.flags & IFACE_WITNESS_FAULT_SIBLING) != 0 :
                    (witness.flags & IFACE_WITNESS_REENTER) != 0,
        "callback user witness names its actual trigger mechanism"))
        return result_from_checks(checks);
    process = *(const uintptr_t *)((const uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object(process) &&
        *(const uint32_t *)(process + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
        "private clone belongs to independent user PID"))
        return result_from_checks(checks);
    vector = *(const uintptr_t *)(process +
        PS5_BINDING_KABI_OFFSET_PROC_P_SYSENT_FIELD_OFFSET);
    if (!iface_check(&checks, kernel_object(vector) &&
        vector == exchange.clone_vector &&
        ps5_misc_clone_extension_valid(vector, exchange.vector_bytes),
        "runtime stamped exact mode-gated private vector extension"))
        return result_from_checks(checks);
    table = *(const uintptr_t *)(vector +
        PS5_BINDING_KABI_OFFSET_SYSENTVEC_SV_TABLE_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_misc_clone_location(kind, &exchange,
        vector, table, field, &slot),
        "slot is inside current process's exact private clone"))
        return result_from_checks(checks);
    module_handler = kind == 1 ? (uintptr_t)ps5_misc_clone_syscall :
        kind == 2 ? (uintptr_t)ps5_misc_clone_fetch :
        kind == 3 ? (uintptr_t)ps5_misc_clone_set :
                    (uintptr_t)ps5_misc_clone_trap;
    if (exchange.stage == IFACE_CALLBACK_STAGE_ARM) {
        /* The prior callback owner can belong to another family and has a
         * different heap type. Never dereference it. The shared active
         * counter and exact restored slot prove serial case ownership. */
        if (!iface_check(&checks, !exchange.kernel_state && !exchange.armed &&
            !__atomic_load_n((const uint32_t *)(vector +
                PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_ACTIVE_FIELD_OFFSET),
                __ATOMIC_ACQUIRE),
            "ARM follows only a drained private hook"))
            return result_from_checks(checks);
        state = ps5_iface_callback_alloc(uap[1], uap[3], sizeof(*state));
        if (!iface_check(&checks, kernel_object((uintptr_t)state),
            "persistent private clone callback owner allocated"))
            return result_from_checks(checks);
        state->slot = slot;
        state->original = *(const uintptr_t *)slot;
        state->vector = vector;
        state->table = table;
        state->text_base = uap[1];
        state->data_base = uap[3];
        state->index = (uint32_t)uap[2];
        state->kind = kind;
        if (!iface_check(&checks,
            (kind == 4 && !state->original) ||
            (state->original && (state->original >> 48) == 0xffff &&
             state->original != module_handler),
            "private clone preserves native callback or absent trap hook")) {
            ps5_iface_callback_free(uap[1], uap[3], state);
            return result_from_checks(checks);
        }
        /* Save the native or module-owned 504 implementation in our private
         * clone before publishing the hook. Missing-owner callbacks still
         * chain this typed, independently read back original. */
        __atomic_store_n((uintptr_t *)(vector +
            ps5_misc_clone_snapshot_offset(kind)), state->original,
            __ATOMIC_RELEASE);
        if (!iface_check(&checks,
            __atomic_load_n((const uintptr_t *)(vector +
                ps5_misc_clone_snapshot_offset(kind)), __ATOMIC_ACQUIRE) ==
                state->original,
            "private clone published exact native fallback before hook")) {
            ps5_iface_callback_free(uap[1], uap[3], state);
            return result_from_checks(checks);
        }
        /* The kernel range-checks every one of these callees (sy_call/fetch 0x42d096,0x42d2c7,0x42d400; set_retval 0x42d536;
         * sv_trap 0x42c032): route the thunk's landing to the module handler and publish the THUNK in the slot. */
        __builtin_memset(&state->route, 0, sizeof(state->route));
        if (!iface_check(&checks, ps5_cfi_route_install(&ps5_route_kernel_env, uap[1],
                kind == 3 ? PS5_ROUTE_SPEC_SV_RETVAL : kind == 4 ? PS5_ROUTE_SPEC_SV_TRAP : PS5_ROUTE_SPEC_SYSENT,
                module_handler, &state->route) == 0,
                "CFI route for the private clone callback installs on stock bytes")) {
            ps5_iface_callback_free(uap[1], uap[3], state);
            return result_from_checks(checks);
        }
        __atomic_store_n((uintptr_t *)(vector +
            PS5_BINDING_HELPERS_PRIVATE_VECTOR_CALLBACK_OWNER_FIELD_OFFSET),
            (uintptr_t)state, __ATOMIC_RELEASE);
        *(uintptr_t *)slot = state->route.thunk_va;
        exchange.kernel_state = (uintptr_t)state;
        exchange.armed = kind != 4;
        if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange) ||
            (kind == 4 && !ps5_iface_arm_callback_sibling(uap, &witness)))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED, IFACE_CALLBACK_STAGE_ARM, 0);
    }
    state = ps5_misc_clone_owner_for((struct thread *)td);
    if (!iface_check(&checks, kernel_object((uintptr_t)state) &&
        (uintptr_t)state == exchange.kernel_state &&
        state->slot == slot && state->index == uap[2] &&
        state->kind == kind && state->vector == vector &&
        state->table == table && state->text_base == uap[1] &&
        state->data_base == uap[3],
        "owned callback state matches typed exchange and live clone"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
    if (exchange.stage == IFACE_CALLBACK_STAGE_TRIGGER) {
        if (!ps5_iface_callback_wait(uap[1], &state->fired, 1000))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
        /* fetch/set_retval hooks run for EVERY syscall of the process while armed (the user runtime's own acks included), so
         * only sy_call (one 504) can be required to fire exactly once; the trap hook sees every #PF of the process. */
        iface_check(&checks, (kind != 1 ? ps5_iface_callback_count(&state->fired) >= 1 :
                              ps5_iface_callback_count(&state->fired) == 1) &&
            *(const uintptr_t *)slot == state->route.thunk_va,
            "exactly one kernel invocation reached the installed module callback");
        /* An owned sibling fault may still be leaving its signal handler;
         * only FINISH, after bounded join, can restore a trap hook. */
        if (kind != 4) {
            /* sy_call may still be inside this wrapper; it drains at FINISH. */
            *(uintptr_t *)slot = state->original;
            exchange.armed = 0;
            if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange))
                return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
        }
        /* A concurrent sibling signal writes caught/si_code into its user
         * exchange; a whole-record kernel copyout here would erase it. */
        state->failed = checks.failed;
        return IFACE_WORD(IFACE_STATUS_CALLBACK_ARMED,
            IFACE_CALLBACK_STAGE_TRIGGER, 0);
    }
    if (!iface_check(&checks,
        kind == 4 ?
            (exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED &&
             exchange.armed && exchange.caught && exchange.signal_number &&
             __atomic_load_n((const uintptr_t *)slot, __ATOMIC_ACQUIRE) ==
                 state->route.thunk_va) :
            (!exchange.armed &&
             __atomic_load_n((const uintptr_t *)slot, __ATOMIC_ACQUIRE) ==
                 state->original),
        "FINISH requires joined owned fault or completed 504 trigger"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    if (!ps5_iface_private_hook_restore_and_drain(uap[1],
        (volatile uintptr_t *)slot, state->original,
        ps5_misc_clone_extension(vector), 1000,
        kind != 4 || exchange.reserved == IFACE_CALLBACK_TRIGGER_JOINED))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
    if (!iface_check(&checks,
        __atomic_load_n(&state->in_flight, __ATOMIC_ACQUIRE) == 0,
        "owned trigger joined, original slot restored and active hook drained"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    /* the hook is drained and the slot restored: put the stock int3 landing and the page-table entries back */
    if (ps5_cfi_route_remove(&ps5_route_kernel_env, uap[1], &state->route))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
    iface_check(&checks, (kind != 1 ? ps5_iface_callback_count(&state->fired) >= 1 :
                          ps5_iface_callback_count(&state->fired) == 1) &&
        !state->failed, "the real module callback passed TRIGGER checks (exactly once for sy_call and trap)");
    exchange.kernel_state = 0;
    if (!ps5_iface_publish_callback_exchange(uap, &witness, &exchange))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    /* Published callback state is never freed; the next isolated case can
     * replace the extension owner only after the prior hook was drained. */
    return result_from_checks(checks);
}

/* Native callout chooses the module callback; the time fixture owns a
 * persistent heap timer and completion, retained on timeout. */
static uint64_t
ps5_misc_callback_callout(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    const struct ps5_time_callout_ops ops = {
        (void (*)(struct callout *, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_CALLOUT_INIT_TEXT_OFFSET),
        (int (*)(struct callout *, int64_t, int64_t, void (*)(void *),
                 void *, int, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_CALLOUT_RESET_SBT_ON_TEXT_OFFSET),
        (int (*)(struct callout *, int, void (*)(void *)))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_CALLOUT_STOP_SAFE_TEXT_OFFSET),
        (void (*)(struct timespec *))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_NANOUPTIME_TEXT_OFFSET),
        (int (*)(const char *, int64_t, int64_t, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_PAUSE_SBT_TEXT_OFFSET),
        (void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_MALLOC_TEXT_OFFSET),
        (struct malloc_type *)(uintptr_t)
            (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET)
    };
    int64_t tick;
    _Static_assert(PS5_CASE_DATA_HOOK_KIMPORTS_CALLOUT_RESET_SBT_ON_FN_VALUE == 3,
        "native callout callback occupies its independently typed fourth parameter");
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        kernel_object(uap[1]) && !(uap[1] & 0xfff) &&
        kernel_object(uap[3]) && !(uap[3] & 0xfff) &&
        *(const uint32_t *)((const uint8_t *)td +
            PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) == 0,
        "callout callback runs outside every lock and critical section"))
        return result_from_checks(checks);
    tick = *(const int64_t *)(uintptr_t)
        (uap[3] + PS5_BINDING_SYMBOL_TICK_SBT_DATA_OFFSET);
    return ps5_time_callout_case(&ops, tick, td);
}
_Static_assert(PS5_CASE_DATA_HOOK_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_FN_VALUE == 1,
    "native cpu_fork_kthread_handler callback position");
_Static_assert(PS5_CASE_DATA_HOOK_KIMPORTS_KPROC_CREATE_FN_VALUE == 0 &&
    PS5_CASE_DATA_HOOK_KIMPORTS_KPROC_KTHREAD_ADD_FN_VALUE == 0,
    "native process worker callback first argument");


static uint64_t
ps5_iface_function_misc(unsigned index, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uintptr_t offset;
    unsigned operation = 0;
    switch (index) {
    case PS5_CASE_DATA_HOOK_KIMPORTS_CALLOUT_RESET_SBT_ON_FN_INDEX:
        return ps5_misc_callback_callout(td, uap);
    case PS5_CASE_DATA_HOOK_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_FN_INDEX:
        return ps5_lifecycle_run(uap, td,
            PS5_BINDING_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_TEXT_OFFSET,
            1, NULL, NULL, 0, NULL);
    case PS5_CASE_DATA_HOOK_KIMPORTS_KPROC_CREATE_FN_INDEX:
        return ps5_lifecycle_run(uap, td,
            PS5_BINDING_KIMPORTS_KPROC_CREATE_TEXT_OFFSET,
            2, NULL, NULL, 0, NULL);
    case PS5_CASE_DATA_HOOK_KIMPORTS_KPROC_KTHREAD_ADD_FN_INDEX:
        return ps5_lifecycle_run(uap, td,
            PS5_BINDING_KIMPORTS_KPROC_KTHREAD_ADD_TEXT_OFFSET,
            3, NULL, NULL, 0, NULL);
    case PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_INDEX:
        return ps5_misc_clone_callback(1,
            PS5_CASE_DATA_HOOK_SYSENT_SY_CALL_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_HOOK_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_INDEX:
        return ps5_misc_clone_callback(2,
            PS5_CASE_DATA_HOOK_SYSENTVEC_SV_FETCH_SYSCALL_ARGS_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_HOOK_SYSENTVEC_SV_SET_SYSCALL_RETVAL_INDEX:
        return ps5_misc_clone_callback(3,
            PS5_CASE_DATA_HOOK_SYSENTVEC_SV_SET_SYSCALL_RETVAL_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_HOOK_SYSENTVEC_SV_TRAP_INDEX:
        return ps5_misc_clone_callback(4,
            PS5_CASE_DATA_HOOK_SYSENTVEC_SV_TRAP_FIELD_OFFSET, td, uap);
    case PS5_CASE_DATA_LOADER_BCMP_INDEX:
        offset = PS5_CASE_DATA_LOADER_BCMP_TEXT_OFFSET;
        break;
    case PS5_CASE_DATA_LOADER_MEMCMP_INDEX:
        offset = PS5_CASE_DATA_LOADER_MEMCMP_TEXT_OFFSET;
        break;
    case PS5_CASE_DATA_LOADER_PRIV_CHECK_INDEX:
        offset = PS5_CASE_DATA_LOADER_PRIV_CHECK_TEXT_OFFSET;
        operation = 1;
        break;
    case PS5_CASE_DATA_LOADER___CAP_RIGHTS_INIT_INDEX:
        offset = PS5_CASE_DATA_LOADER___CAP_RIGHTS_INIT_TEXT_OFFSET;
        operation = 2;
        break;
    case PS5_CASE_DATA_KIMPORTS_CAP_RIGHTS_INIT_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_CAP_RIGHTS_INIT_TEXT_OFFSET;
        operation = 2;
        break;
    case PS5_CASE_DATA_LOADER_CAP_RIGHTS_INIT_INDEX:
        offset = PS5_CASE_DATA_LOADER_CAP_RIGHTS_INIT_TEXT_OFFSET;
        operation = 2;
        break;
    case PS5_CASE_DATA_KIMPORTS_CRHOLD_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_CRHOLD_TEXT_OFFSET;
        operation = 3;
        break;
    case PS5_CASE_DATA_LOADER_CRHOLD_INDEX:
        offset = PS5_CASE_DATA_LOADER_CRHOLD_TEXT_OFFSET;
        operation = 3;
        break;
    case PS5_CASE_DATA_KIMPORTS_FINSTALL_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_FINSTALL_TEXT_OFFSET;
        operation = 6;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_WAIT6_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_WAIT6_TEXT_OFFSET;
        operation = 12;
        break;
    case PS5_CASE_DATA_LOADER_KERN_WAIT6_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_WAIT6_TEXT_OFFSET;
        operation = 12;
        break;
    case PS5_CASE_DATA_KIMPORTS_FPUGETREGS_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_FPUGETREGS_TEXT_OFFSET;
        operation = 13;
        break;
    case PS5_CASE_DATA_LOADER_FPUGETREGS_INDEX:
        offset = PS5_CASE_DATA_LOADER_FPUGETREGS_TEXT_OFFSET;
        operation = 13;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_GETPEERNAME_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_GETPEERNAME_TEXT_OFFSET;
        operation = 8;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_LISTEN_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_LISTEN_TEXT_OFFSET;
        operation = 7;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_PREADV_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_PREADV_TEXT_OFFSET;
        operation = 4;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_PWRITEV_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_PWRITEV_TEXT_OFFSET;
        operation = 5;
        break;
    case PS5_CASE_DATA_KIMPORTS_KERN_YIELD_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KERN_YIELD_TEXT_OFFSET;
        operation = 9;
        break;
    case PS5_CASE_DATA_KIMPORTS_PRINTF_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_PRINTF_TEXT_OFFSET;
        operation = 10;
        break;
    case PS5_CASE_DATA_LOADER_FINSTALL_INDEX:
        offset = PS5_CASE_DATA_LOADER_FINSTALL_TEXT_OFFSET;
        operation = 6;
        break;
    case PS5_CASE_DATA_LOADER_KERN_GETPEERNAME_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_GETPEERNAME_TEXT_OFFSET;
        operation = 8;
        break;
    case PS5_CASE_DATA_LOADER_KERN_LISTEN_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_LISTEN_TEXT_OFFSET;
        operation = 7;
        break;
    case PS5_CASE_DATA_LOADER_KERN_PREADV_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_PREADV_TEXT_OFFSET;
        operation = 4;
        break;
    case PS5_CASE_DATA_LOADER_KERN_PWRITEV_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_PWRITEV_TEXT_OFFSET;
        operation = 5;
        break;
    case PS5_CASE_DATA_LOADER_KERN_YIELD_INDEX:
        offset = PS5_CASE_DATA_LOADER_KERN_YIELD_TEXT_OFFSET;
        operation = 9;
        break;
    case PS5_CASE_DATA_LOADER_PRINTF_INDEX:
        offset = PS5_CASE_DATA_LOADER_PRINTF_TEXT_OFFSET;
        operation = 10;
        break;
    case PS5_CASE_DATA_KIMPORTS_KVA_ALLOC_INDEX:
        offset = PS5_CASE_DATA_KIMPORTS_KVA_ALLOC_TEXT_OFFSET;
        operation = 11;
        break;
    case PS5_CASE_DATA_LOADER_KVA_ALLOC_INDEX:
        offset = PS5_CASE_DATA_LOADER_KVA_ALLOC_TEXT_OFFSET;
        operation = 11;
        break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!iface_check(&checks, kernel_object((uintptr_t)uap[1]) &&
                     (uap[1] & 0xfff) == 0 &&
                     uap[1] + offset >= uap[1], "invalid relocated TEXT base"))
        return result_from_checks(checks);
    if (operation == 1) {
        int (*check)(struct thread *, int) =
            (int (*)(struct thread *, int))(uintptr_t)(uap[1] + offset);
        if (!iface_check(&checks, kernel_object((uintptr_t)td),
                         "invalid invoking thread pointer"))
            return result_from_checks(checks);
        /* PRIV_DRIVER=14: exact target operand in loader.PRIV_DRIVER. */
        return ps5_misc_privilege_result(check((struct thread *)td, PS5_BINDING_LOADER_PRIV_DRIVER_VALUE));
    }
    if (operation == 2)
        return ps5_misc_rights((uintptr_t)(uap[1] + offset));
    if (operation == 3) {
        /* Independently typed kimports.crfree; always paired with our hold. */
        return ps5_misc_credential(td, (uintptr_t)(uap[1] + offset),
                                   (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_CRFREE_TEXT_OFFSET));
    }
    if (operation >= 4 && operation <= 6)
        return ps5_misc_file(operation, (uintptr_t)(uap[1] + offset), td, uap);
    if (operation == 7 || operation == 8)
        return ps5_misc_socket(operation, (uintptr_t)(uap[1] + offset), td, uap);
    if (operation == 9)
        return ps5_misc_yield(td, (uintptr_t)(uap[1] + offset));
    if (operation == 10)
        return ps5_misc_printf((uintptr_t)(uap[1] + offset));
    if (operation == 11)
        return ps5_misc_kva((uintptr_t)(uap[1] + offset), uap);
    if (operation == 12)
        return ps5_misc_wait6(td, (uintptr_t)(uap[1] + offset));
    if (operation == 13)
        return ps5_misc_fpugetregs(td, (uintptr_t)(uap[1] + offset));
    return ps5_misc_compare((ps5_misc_compare_fn)(uintptr_t)(uap[1] + offset));
}
#endif
