#include <sys/param.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <net/vnet.h>
#include "iface_internal.h"
#include "iface_isolation.h"
#include "iface_catalog.h"
#include "iface_control.h"
#include "iface_hook_protocol.h"
#include "iface_lifecycle.h"
#include "iface_fsync_case.h"
#include "iface_native_fault.h"
#include "iface_vfs_case.h"
#include "iface_blob_cases.h"

MALLOC_DEFINE(M_IFACETEST, "lkl-ifacetest", "Short-lived native interface test allocations");

/* Compile the production lkl_tables.c into this module under private names. */
void iface_native_tables(struct lkl_kimports *, struct lkl_kabi *);

static struct lkl_kimports native_imports;
static struct lkl_kabi native_kabi;
static struct cdev *iface_device;
static struct mtx iface_lock;
static unsigned int active_tests;
static bool loaded;
static bool unloading;

static uint64_t
iface_now_ns(void)
{
    struct timespec ts;

    nanouptime(&ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static const struct iface_catalog_entry *
iface_lookup(const char *id)
{
    size_t lo, hi, middle;
    int order;

    lo = 0;
    hi = IFACE_CATALOG_COUNT;
    while (lo < hi) {
        middle = lo + (hi - lo) / 2;
        order = strcmp(iface_catalog[middle].id, id);
        if (order == 0)
            return &iface_catalog[middle];
        if (order < 0)
            lo = middle + 1;
        else
            hi = middle;
    }
    return NULL;
}

int
iface_run_import(const char *id, struct iface_context *ctx)
{
    int error;

    error = iface_fsync_case_run(id, ctx);
    if (error == ENOENT)
        error = iface_run_lifecycle(id, ctx);
    if (error == ENOENT)
        error = iface_vm_case_run(id, ctx);
    if (error == ENOENT)
        error = iface_run_import_a(id, ctx);
    if (error == ENOENT)
        error = iface_run_import_b(id, ctx);
    return error;
}

static int
iface_dispatch(const struct iface_catalog_entry *entry, struct iface_context *ctx)
{
    switch (entry->category) {
    case IFACE_KIMPORTS:
        return iface_run_import(entry->id, ctx);
    case IFACE_KABI_OFFSET:
    case IFACE_KABI_SIZE:
    case IFACE_KABI_CONSTANT:
        return iface_run_layout(entry->id, ctx);
    case IFACE_INLINE:
        return iface_run_inline(entry->id, ctx);
    case IFACE_HOOK:
        return iface_run_hook(entry->id, ctx);
    case IFACE_SYMBOL:
        return iface_run_symbol(entry->id, ctx);
    case IFACE_LOADER:
        return iface_run_loader(entry->id, ctx);
    default:
        return ENOENT;
    }
}

/* An ioctl thread normally has no curvnet. Establish a real native scope and
 * check it before the case can evaluate any V_ macro; never infer a VNET
 * object from an unrelated declaration token. No VNET state is retained. */
static int
iface_dispatch_scoped(const struct iface_catalog_entry *entry,
    struct iface_context *ctx)
{
    int error;
#ifdef VIMAGE
    struct vnet *target = curvnet != NULL ? curvnet : vnet0;

    if (!iface_check(ctx, target != NULL &&
        target->vnet_magic_n == VNET_MAGIC_N, "native VNET context is invalid"))
        return (ENXIO);
    CURVNET_SET_QUIET(target);
    error = iface_dispatch(entry, ctx);
    if (!iface_check(ctx, curvnet == target,
        "interface case leaked its native VNET context"))
        curvnet = target; /* restore only this thread's owned scope */
    CURVNET_RESTORE();
#else
    error = iface_dispatch(entry, ctx);
#endif
    return (error);
}

/* Resource handlers publish RUNNING after acquisition, outside native locks. */
static bool
iface_fixture_gates(const struct iface_catalog_entry *entry)
{
    static const char *const names[] = {
        "cpu_copy_thread", "kern_thr_alloc", "kproc_create", "kproc_exit",
        "kproc_kthread_add", "kthread_exit", "sched_add", "sched_fork_thread",
        "thread_alloc", "thread_exit", "thread_free", "thread_link", "thread_single",
        "fork1", "exit1", "cpu_fork_kthread_handler", "kern_wait6",
        "kern_openat", "kern_close", "kern_preadv", "kern_pwritev", "kern_fsync",
        "fget", "fdrop", "finstall", "kern_socket", "kern_bindat", "kern_connectat",
        "kern_listen", "kern_accept", "kern_getsockname", "kern_getpeername",
        "kern_getsockopt", "kern_setsockopt", "kern_ioctl", "kern_sendit",
        "kern_recvit", "kern_shutdown", "free_soname", "callout_init",
        "callout_reset_sbt_on", "callout_stop_safe", "_callout_stop_safe", "_sleep",
        "PHYS_TO_VM_PAGE", "free", "kernel_arena", "kmem_malloc", "kmem_free",
        "m_lkl", "malloc", "m_freem", "kva_alloc", "kva_free", "pmap_enter",
        "pmap_remove", "pmap_protect", "pmap_qenter", "pmap_qremove",
        "soupcall_set", "soupcall_clear", "soreceive", "sopoll",
        "solisten_upcall_set", "thread_cow_get", "thread_cow_free",
        "tidhash_add", "tdsignal", "endpoint_cred_set", "crcowget", "crcowfree",
        "proc_set_cred",
        "filecaps_init", "refcount_release", "_fdrop", "SO_RCV",
        "mtx_init", "mtx_destroy_", "mtx_lock_flags_", "mtx_unlock_flags_",
        "sx_init_flags", "sx_destroy", "sx_xlock_", "sx_xunlock_",
        "sx_slock_", "sx_sunlock_", "vmspace_acquire_ref", "vmspace_free",
        "malloc_exec", "malloc_init", "malloc_uninit", "syscall_helper_register",
        "syscall_helper_unregister", "SYSCALL_INIT_LAST",
        "wakeup", "wakeup_one", "thread_unwind_safe", "ldt_set", "amd64_set_ldt",
        "ia32_syscall", "arc4rand", "cpuset_setthread",
        "update_gdt_fsbase", "update_gdt_gsbase", "shm_map", "shm_unmap",
        "pmap_kextract", "m_get2", "shm_file_info", "DTYPE_SHM", "FWRITE",
        "smp_rendezvous", "shm_create", "kern_ftruncate", "O_RDWR", "SHM_ANON", "kern_shm_open", "kern_shm_open2",
        "kq_op", "kern_kevent", "kern_kqueue", "ENOENT", "ERESTART", "EVFILT_READ", "EVFILT_USER", "EV_ADD", "EV_CLEAR", "EV_DELETE", "EV_EOF", "EV_ERROR",
        "EV_ONESHOT", "NOTE_TRIGGER", "u_short", "kern_socketpair", "kern_writev", "kern_readv",
        "sb_which", "SOCK_RECVBUF_LOCK", "SOCK_RECVBUF_UNLOCK", "SOCK_SENDBUF_LOCK", "SOCK_SENDBUF_UNLOCK", "SOCKBUF_LOCK", "SOCKBUF_UNLOCK", "SOLISTEN_LOCK", "SOLISTEN_UNLOCK"
    };
    const char *name;
    size_t n;

    if (iface_vm_case_handles(entry->id) || iface_vfs_case_handles(entry->id))
        return true;
    if (entry->category == IFACE_HOOK)
        return strcmp(entry->id, "hook.moduledata.evhand") != 0;
    if (entry->category == IFACE_INLINE)
        return strcmp(entry->id, "inline.core.entry.entry.S") == 0 ||
            strcmp(entry->id, "inline.core.entry.fault.c.assembly.cff9572afccb") == 0 ||
            strcmp(entry->id, "inline.core.entry.test_k1.c.assembly.5bc7efcc5760") == 0 ||
            strcmp(entry->id, "inline.sizeof.syscall_helper_data") == 0 ||
            strcmp(entry->id, "inline.struct.file.f_type") == 0 ||
            strcmp(entry->id, "inline.struct.file.f_flag") == 0 ||
            strncmp(entry->id, "inline.sizeof.kevent", 20) == 0 || strncmp(entry->id, "inline.struct.kevent", 20) == 0 ||
            strcmp(entry->id, "inline.sizeof.timespec") == 0 || strncmp(entry->id, "inline.struct.timespec.", 23) == 0 ||
            strncmp(entry->id, "inline.struct.socket.", 21) == 0 || strncmp(entry->id, "inline.struct.sockbuf.", 22) == 0;
    if (entry->category != IFACE_KIMPORTS && entry->category != IFACE_LOADER)
        return false;
    name = entry->id + (entry->category == IFACE_KIMPORTS ? 9 : 7);
    for (n = 0; n < nitems(names); n++)
        if (strcmp(name, names[n]) == 0)
            return true;
    return false;
}

static int
iface_ioctl(struct cdev *device, u_long command, caddr_t data, int flags,
    struct thread *td)
{
    const struct iface_catalog_entry *entry;
    struct iface_result *result;
    struct iface_context ctx;
    uint64_t start;
    register_t saved_retval[2];
    u_int entry_critnest;
    bool controlled;
    int error;

    (void)device;
    (void)flags;
    if (command == IFACE_IOCTL_HOOK_PARK ||
        command == IFACE_IOCTL_HOOK_RETIRE) {
        mtx_lock(&iface_lock);
        if (!loaded || unloading) {
            mtx_unlock(&iface_lock);
            return EBUSY;
        }
        active_tests++;
        mtx_unlock(&iface_lock);
        entry_critnest = td->td_critnest;
        error = iface_hook_ioctl(command, data, td);
        if (td->td_critnest != entry_critnest)
            error = EPROTO;
        mtx_lock(&iface_lock);
        active_tests--;
        mtx_unlock(&iface_lock);
        return error;
    }
    if (command != IFACE_IOCTL_RUN)
        return iface_control_ioctl(command, data, td);
    result = (struct iface_result *)data;
    if (result->version != IFACE_PROTOCOL_VERSION ||
        result->timeout_ms == 0 || result->timeout_ms > IFACE_DEADLINE_MS ||
        result->user_length > IFACE_INPUT_MAX ||
        result->phase > IFACE_PHASE_COLLECT ||
        result->gate_stage > IFACE_CASE_FINISH ||
        strnlen(result->id, sizeof(result->id)) == sizeof(result->id))
        return EINVAL;
    entry = iface_lookup(result->id);
    if (entry == NULL)
        return ENOENT;

    mtx_lock(&iface_lock);
    if (!loaded || unloading) {
        mtx_unlock(&iface_lock);
        return EBUSY;
    }
    active_tests++;
    mtx_unlock(&iface_lock);

    result->category = entry->category;
    result->status = IFACE_FAIL;
    result->checks = result->failed_checks = 0;
    result->observed_errno = 0;
    result->detail[0] = '\0';
    strlcpy(result->short_name, entry->short_name,
        sizeof(result->short_name));
    start = iface_now_ns();
    ctx.imports = &native_imports;
    ctx.kabi = &native_kabi;
    ctx.td = td;
    ctx.result = result;
    ctx.control = NULL;
    ctx.deadline_ns = start + (uint64_t)result->timeout_ms * UINT64_C(1000000);
    saved_retval[0] = td->td_retval[0];
    saved_retval[1] = td->td_retval[1];
    entry_critnest = td->td_critnest;
    error = iface_control_begin(&ctx);
    controlled = error == 0;
    if (error == 0)
        error = iface_case_checkpoint(&ctx, IFACE_CASE_SETUP);
    if (error == 0 && !iface_fixture_gates(entry))
        error = iface_case_checkpoint(&ctx, IFACE_CASE_RUNNING);
    if (error == 0)
        error = iface_dispatch_scoped(entry, &ctx);
    if (error == 0 && !(entry->category == IFACE_HOOK &&
        result->phase == IFACE_PHASE_ARM))
        error = iface_case_checkpoint(&ctx, IFACE_CASE_FINISH);
    (void)iface_check(&ctx, td->td_critnest == entry_critnest,
        "interface case leaked native critical nesting");
    /* Syscall-level imports use td_retval for their own results; do not leak
     * descriptor/byte counts into this enclosing ioctl's return value. */
    td->td_retval[0] = saved_retval[0];
    td->td_retval[1] = saved_retval[1];
    result->elapsed_ns = iface_now_ns() - start;
    if (error == ENOENT && result->failed_checks == 0)
        (void)iface_check(&ctx, false, "No executable case for this inventory ID");
    if (error != 0 && error != ENOENT && result->failed_checks == 0)
        (void)iface_check(&ctx, false, "Test execution returned an error");
    if (result->checks == 0)
        (void)iface_check(&ctx, false, "Interface was not exercised");
    if (error != 0)
        result->observed_errno = error;
    if (result->elapsed_ns > (uint64_t)result->timeout_ms * UINT64_C(1000000))
        (void)iface_check(&ctx, false, "Per-interface time bound exceeded");
    result->status = (error == ENOENT || error == EOPNOTSUPP) ?
        IFACE_NOT_IMPLEMENTED : result->failed_checks == 0 ? IFACE_PASS : IFACE_FAIL;
    if (controlled)
        iface_control_end(&ctx);

    mtx_lock(&iface_lock);
    active_tests--;
    mtx_unlock(&iface_lock);
    return 0;
}

static struct cdevsw iface_cdevsw = {
    .d_version = D_VERSION,
    .d_ioctl = iface_ioctl,
    .d_name = "lkl_ifacetest"
};

static int
iface_event(module_t module, int event, void *arg)
{
    int error;

    iface_declarations_note_module(module, event);
    (void)arg;
    switch (event) {
    case MOD_LOAD:
        mtx_init(&iface_lock, "lkl-ifacetest", NULL, MTX_DEF);
        iface_native_tables(&native_imports, &native_kabi);
        iface_blob_native_context_init(curthread);
        iface_device = make_dev(&iface_cdevsw, 0, UID_ROOT, GID_WHEEL,
            0600, "lkl_ifacetest");
        if (iface_device == NULL) {
            mtx_destroy(&iface_lock);
            return ENOMEM;
        }
        error = iface_control_init();
        if (error != 0) {
            destroy_dev(iface_device);
            iface_device = NULL;
            mtx_destroy(&iface_lock);
            return error;
        }
        error = iface_lifecycle_init();
        if (error != 0) {
            destroy_dev(iface_device);
            iface_device = NULL;
            (void)iface_control_fini();
            mtx_destroy(&iface_lock);
            return error;
        }
        error = iface_isolation_init();
        if (error != 0) {
            destroy_dev(iface_device);
            iface_device = NULL;
            (void)iface_lifecycle_fini();
            (void)iface_control_fini();
            mtx_destroy(&iface_lock);
            return error;
        }
        loaded = true;
        return 0;
    case MOD_UNLOAD:
        /* FreeBSD calls UNLOAD after a failed LOAD, too. */
        if (!loaded)
            return 0;
        mtx_lock(&iface_lock);
        if (active_tests != 0) {
            mtx_unlock(&iface_lock);
            return EBUSY;
        }
        unloading = true;
        mtx_unlock(&iface_lock);
        if (iface_lifecycle_active_count() != 0) {
            mtx_lock(&iface_lock);
            unloading = false;
            mtx_unlock(&iface_lock);
            return EBUSY;
        }
        error = iface_control_quiesce();
        if (error != 0) {
            mtx_lock(&iface_lock);
            unloading = false;
            mtx_unlock(&iface_lock);
            return error;
        }
        /* EBUSY keeps the device sealed; fini is retry-safe after drain. */
        error = iface_isolation_fini();
        if (error != 0)
            return error;
        error = iface_lifecycle_fini();
        if (error != 0)
            return error;
        destroy_dev(iface_device);
        iface_device = NULL;
        error = iface_control_fini();
        if (error != 0)
            return error;
        loaded = false;
        mtx_destroy(&iface_lock);
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

static moduledata_t iface_module = { "lkl_ifacetest", iface_event, NULL };
DECLARE_MODULE(lkl_ifacetest, iface_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(lkl_ifacetest, 1);
