#ifndef PS5_IFACE_FUNCTION_FILE_VFS_H
#define PS5_IFACE_FUNCTION_FILE_VFS_H
#include "function_socket.h"
struct nameidata; struct vnode; struct cap_rights;

#define PS5_IO_OPEN PS5_BINDING_KIMPORTS_KERN_OPENAT_TEXT_OFFSET
#define PS5_IO_MALLOC PS5_BINDING_HELPERS_MALLOC_TEXT_OFFSET
#define PS5_IO_NDINIT PS5_BINDING_LOADER_NDINIT_TEXT_OFFSET
#define PS5_IO_NDFREE PS5_BINDING_LOADER_NDFREE_TEXT_OFFSET
#define PS5_IO_CAP_INIT PS5_BINDING_KIMPORTS_CAP_RIGHTS_INIT_TEXT_OFFSET

enum ps5_io_file_operation {
    PS5_IO_FILE_OPEN, PS5_IO_FILE_CLOSE, PS5_IO_FILE_GET,
    PS5_IO_FILE_DROP
};

static int ps5_io_open(void *td, const uint64_t uap[6], const char *path, int flags)
{
    /* Actual seven-argument kernel-path ABI, not the native six-arg import. */
    return PS5_IO_FN(uap, PS5_IO_OPEN,
        int (*)(struct thread *, int, const char *, int, int, uint32_t, int))
        (td, -100, path, 1, flags, 0600, 0);
}

/* The exact native nc_fdrop fixture: allocate a real uninstalled kernel
 * file, acquire its second reference, and exercise the 2->1->0 drop path. */
static uint64_t ps5_io_file_noop(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct file *fp = NULL;
    uint32_t *count;
    int error;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid uninstalled file context"))
        return ps5_io_result(checks);
    error = PS5_IO_FN(uap, PS5_BINDING_HELPERS_FALLOC_NOINSTALL_TEXT_OFFSET,
        int (*)(struct thread *, struct file **))(td, &fp);
    if (!ps5_io_errno(&checks, error, 0, "allocate native uninstalled file") ||
        !iface_check(&checks, ps5_io_pointer((uintptr_t)fp), "uninstalled file pointer"))
        return ps5_io_result(checks);
    count = (uint32_t *)((uint8_t *)fp + PS5_BINDING_HELPERS_FILE_F_COUNT_FIELD_OFFSET);
    __atomic_fetch_add(count, 1, __ATOMIC_RELAXED);
    iface_check(&checks, *count == 2,
                 "private uninstalled file did not gain its second reference");
    error = ps5_io_drop(td, uap, fp);
    iface_check(&checks, error == 0 && *count == 1,
                 "native nonfinal fdrop did not return zero and retain the file");
    error = ps5_io_drop(td, uap, fp);
    IFACE_SHARED_FDROP(&checks, error);
    return ps5_io_result(checks);
}

static uint64_t ps5_io_file(unsigned operation, void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct file *fp = NULL, *again = NULL;
    int fd = -1, error;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid kernel file context"))
        return ps5_io_result(checks);
    /* The same read/write null-device fixture as native ia_file; never a
     * user's path or data, never O_CREAT/TRUNC on an existing object. */
    error = ps5_io_open(td, uap, "/dev/null", 2 | 4 | ps5_iface_value(PS5_FW_PS5_CONST_OPENAT_KERNEL_FLAGS));
    if (!ps5_io_errno(&checks, error, 0, "open native null device without creating a file"))
        goto out;
    fd = (int)*(uint64_t *)((uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET);
    if (!iface_check(&checks, fd >= 0 && fd <= 1048576, "owned null descriptor")) {
        fd = -1;
        goto out;
    }
    if (operation == PS5_IO_FILE_OPEN) {
        error = ps5_io_open(td, uap, "", 4);
        ps5_io_errno(&checks, error, 2, "openat empty pathname must fail");
        if (error == 0)
            ps5_io_close(&checks, td, uap, (int)*(uint64_t *)((uint8_t *)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_RETVAL_FIELD_OFFSET));
        goto out;
    }
    if (operation == PS5_IO_FILE_CLOSE) {
        ps5_io_close(&checks, td, uap, fd);
        fd = -1;
        ps5_io_errno(&checks, PS5_IO_FN(uap, PS5_IO_CLOSE,
            int (*)(struct thread *, int))(td, -1), 9,
            "close rejects invalid descriptor");
        goto out;
    }
    error = ps5_io_get(td, uap, fd, &fp);
    if (!ps5_io_errno(&checks, error, 0, "fget holds live descriptor") ||
        !iface_check(&checks, ps5_io_pointer((uintptr_t)fp), "held null file pointer"))
        goto out;
    IFACE_SHARED_FILE_HOLD(&checks,
        *(const uint32_t *)((uint8_t *)fp +
            PS5_BINDING_HELPERS_FILE_F_COUNT_FIELD_OFFSET),
        *(const uint32_t *)((uint8_t *)fp +
            PS5_BINDING_HELPERS_FILE_F_FLAG_FIELD_OFFSET), 3);
    if (operation == PS5_IO_FILE_GET) {
        ps5_io_errno(&checks, ps5_io_get(td, uap, -1, &again), 9,
                      "fget rejects invalid descriptor");
    }
out:
    if (ps5_io_pointer((uintptr_t)again))
        ps5_io_errno(&checks, ps5_io_drop(td, uap, again), 0,
                      "release additional lookup hold");
    ps5_io_close(&checks, td, uap, fd);
    /* Closing the descriptor first makes this the final owned reference. */
    if (ps5_io_pointer((uintptr_t)fp)) {
        error = ps5_io_drop(td, uap, fp);
        IFACE_SHARED_FDROP(&checks, error);
    }
    return ps5_io_result(checks);
}

/* A real target initializer operates on owned storage, not a guessed native
 * nameidata declaration. The full 4 KiB is allocated; guard bytes immediately
 * after the proven +0xe7 write footprint detect unexpected stores safely.
 * M_SONAME is a proven live malloc_type and is balanced on every path. */
static uint64_t ps5_io_nameidata(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    uint8_t *allocation = NULL, *nd;
    struct vnode *vp = NULL;
    struct ucred *cred;
    uint64_t empty[2] = {0, 0};
    unsigned n;
    int flags, error, pass;
    uint8_t byte = 0x73;
    int64_t residual = 1;
    uint64_t diag = 0;   /* observed values reported through td_retval[1] when a check fails */
    const char *const path = "/dev/null";
    const uint64_t guard = 0x694643765346536eULL;
    if (!iface_check(&checks, ps5_io_context(td, uap), "valid nameidata context"))
        return ps5_io_result(checks);
    cred = *(struct ucred **)((uint8_t *)td +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_UCRED_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_io_pointer((uintptr_t)cred), "active vnode credential"))
        return ps5_io_result(checks);
    allocation = PS5_IO_FN(uap, PS5_IO_MALLOC,
        void *(*)(size_t, struct malloc_type *, int))
        (4128, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME), ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_NOWAIT_ZERO));
    if (!iface_check(&checks, ps5_io_pointer((uintptr_t)allocation),
                     "allocate guarded target-owned nameidata"))
        return ps5_io_result(checks);
    nd = allocation + 16;
    *(uint64_t *)allocation = *(uint64_t *)(allocation + 8) = guard;
    for (n = ps5_iface_value(PS5_FW_PS5_OFF_NAMEIDATA_GUARD_TAIL_START); n < 4096; n++)
        nd[n] = 0xa5;
    *(uint64_t *)(nd + 4096) = *(uint64_t *)(nd + 4104) = guard;
    PS5_IO_FN(uap, PS5_IO_CAP_INIT,
        void *(*)(int, void *, ...))(0, empty, (uint64_t)0);
    /* Adapt the owned native VFS fixture to the authorized null device.
     * The native ENOTDIR, rights and guard assertions remain unchanged;
     * the independently known null-device read invariant is EOF. */
    for (pass = 0; pass < 2; pass++) {
        const char *selected = pass ? "/dev/null/lkl-ifacetest-child" : path;
        for (n = 0; n < ps5_iface_value(PS5_FW_PS5_OFF_NAMEIDATA_GUARD_TAIL_START); n++)
            nd[n] = 0;
        PS5_IO_FN(uap, PS5_IO_NDINIT,
            void (*)(struct nameidata *, uint64_t, uint64_t, int, const char *, int,
                     struct vnode *, struct cap_rights *, struct thread *))
            ((void *)nd, 0, ps5_iface_value(PS5_FW_PS5_CONST_NDINIT_FLAGS),
             ps5_iface_value(PS5_FW_KABI_CONSTANT_UIO_SYSSPACE), selected, -100, NULL, NULL, td);
        iface_check(&checks, ps5_io_equal(nd +
            PS5_BINDING_HELPERS_NAMEIDATA_RIGHTS_FIELD_OFFSET,
            empty, sizeof(empty)),
                     "NDINIT initializes independently empty native rights");
        iface_check(&checks,
            *(const char **)(nd + PS5_BINDING_HELPERS_NAMEIDATA_PATH_FIELD_OFFSET) == selected &&
            *(const uint32_t *)(nd + PS5_BINDING_HELPERS_NAMEIDATA_SEGMENT_FIELD_OFFSET) ==
                ps5_iface_value(PS5_FW_KABI_CONSTANT_UIO_SYSSPACE) &&
            *(const int32_t *)(nd + PS5_BINDING_HELPERS_NAMEIDATA_DIRFD_FIELD_OFFSET) == -100 &&
            *(void **)(nd + PS5_BINDING_HELPERS_NAMEIDATA_THREAD_FIELD_OFFSET) == td,
            "NDINIT preserves independent path/segment/dirfd/thread inputs");
        flags = 1;
        error = PS5_IO_FN(uap, PS5_BINDING_LOADER_VN_OPEN_TEXT_OFFSET,
            int (*)(struct nameidata *, int *, int, struct file *))
            ((void *)nd, &flags, 0, NULL);
        diag |= ((uint64_t)error & 0xffu) << (24 + 8 * pass);     /* vn_open errno of pass 0 / pass 1 */
        ps5_io_errno(&checks, error, pass ? 20 : 0,
                      pass ? "vn_open rejects a child of a non-directory" :
                             "vn_open acquires the native null vnode");
        if (error == 0) {
            void *operations;
            struct { void *descriptor; struct vnode *vp; int flags, padding; } unlock;
            vp = *(struct vnode **)(nd +
                PS5_BINDING_INLINE_STRUCT_NAMEIDATA_NI_VP_FIELD_OFFSET);
            if (!iface_check(&checks, ps5_io_pointer((uintptr_t)vp),
                             "nameidata returns a live owned vnode"))
                break;
            diag = *(uint64_t *)(nd + PS5_BINDING_HELPERS_NAMEIDATA_FLAGS_FIELD_OFFSET) & 0xffffu;
            /* 10.60: vn_open has already released the pathname buffer (cn_flags observed 0xc144, HASBUF 0x400 clear) */
            iface_check(&checks,
                (*(uint64_t *)(nd + PS5_BINDING_HELPERS_NAMEIDATA_FLAGS_FIELD_OFFSET) &
                    ps5_iface_value(PS5_FW_PS5_CONST_NAMEI_HASBUF)) == 0,
                         "successful vn_open has released the pathname buffer");
            PS5_IO_FN(uap, PS5_IO_NDFREE,
                void (*)(struct nameidata *, uint32_t))((void *)nd, ps5_iface_value(PS5_FW_LOADER_NDF_ONLY_PNBUF));
            iface_check(&checks,
                (*(uint64_t *)(nd + PS5_BINDING_HELPERS_NAMEIDATA_FLAGS_FIELD_OFFSET) &
                    ps5_iface_value(PS5_FW_PS5_CONST_NAMEI_HASBUF)) == 0 &&
                *(struct vnode **)(nd +
                    PS5_BINDING_INLINE_STRUCT_NAMEIDATA_NI_VP_FIELD_OFFSET) == vp,
                "NDFREE releases pathname buffer but preserves owned vnode");
            diag |= ((uint64_t)*(const uint32_t *)((uint8_t *)vp + PS5_BINDING_INLINE_STRUCT_VNODE_V_TYPE_FIELD_OFFSET) & 0xffu) << 16;
            iface_check(&checks, *(const int32_t *)((uint8_t *)vp +
                PS5_BINDING_INLINE_STRUCT_VNODE_V_TYPE_FIELD_OFFSET) ==
                    (int32_t)ps5_iface_value(PS5_FW_PS5_CONST_VCHR),
                         "owned null fixture is a character vnode");
            error = PS5_IO_FN(uap, PS5_BINDING_LOADER_VN_RDWR_TEXT_OFFSET,
                int (*)(int, struct vnode *, void *, int, int64_t, int, int,
                        struct ucred *, struct ucred *, int64_t *, struct thread *))
                (0, vp, &byte, 1, 0, 1, 8, cred, NULL, &residual, td);
            if (ps5_io_errno(&checks, error, 0, "vn_rdwr reads native null-device EOF"))
                iface_check(&checks, residual == 1 && byte == 0x73,
                             "null-device EOF consumes no buffer bytes");
            operations = *(void **)((uint8_t *)vp +
                PS5_BINDING_HELPERS_VNODE_V_OP_FIELD_OFFSET);
            if (!iface_check(&checks, ps5_io_pointer((uintptr_t)operations),
                             "owned vnode operations pointer"))
                break;
            unlock.descriptor = (void *)(uintptr_t)(uap[3] +
                PS5_BINDING_HELPERS_VOP_UNLOCK_DESC_DATA_OFFSET);
            unlock.vp = vp;
            unlock.flags = unlock.padding = 0;
            error = PS5_IO_FN(uap, PS5_BINDING_HELPERS_VOP_UNLOCK_TEXT_OFFSET,
                int (*)(void *, void *))
                (operations, &unlock);
            ps5_io_errno(&checks, error, 0, "unlock owned vnode through native dispatch");
            error = PS5_IO_FN(uap, PS5_BINDING_LOADER_VN_CLOSE_TEXT_OFFSET,
                int (*)(struct vnode *, int, struct ucred *, struct thread *))
                (vp, 1, cred, td);
            vp = NULL;
            ps5_io_errno(&checks, error, 0, "close owned native vnode");
        } else {
            /* Failed lookups may still own a pathname or vnode: release both. */
            PS5_IO_FN(uap, PS5_IO_NDFREE,
                void (*)(struct nameidata *, uint32_t))((void *)nd, 0);
        }
        for (n = ps5_iface_value(PS5_FW_PS5_OFF_NAMEIDATA_GUARD_TAIL_START); n < 4096 && nd[n] == 0xa5; n++)
            ;
        iface_check(&checks, n == 4096 && *(uint64_t *)allocation == guard &&
            *(uint64_t *)(allocation + 8) == guard &&
            *(uint64_t *)(nd + 4096) == guard && *(uint64_t *)(nd + 4104) == guard,
            "nameidata operation crosses proven write footprint");
    }
    /* Full NDFREE uses the kernel's own locked vnode-release route if
     * inspection failed; never invent an unlocked vnode-close state. */
    if (vp != NULL)
        PS5_IO_FN(uap, PS5_IO_NDFREE,
            void (*)(struct nameidata *, uint32_t))((void *)nd, 0);
    PS5_IO_FN(uap, PS5_IO_FREE, void (*)(void *, struct malloc_type *))
        (allocation, (void *)(uintptr_t)(uap[3] + PS5_IO_SONAME));
    /* cn_flags after vn_open | v_type << 16 | pass-0 vn_open errno << 24 | pass-1 errno << 32 (low 48 bits reported) */
    if (checks.failed)
        iface_observe(td, diag);
    return ps5_io_result(checks);
}

static uint64_t ps5_iface_function_file_vfs(unsigned index, void *td,
                                            const uint64_t uap[6])
{
    unsigned operation;
    switch (index) {
    case PS5_CASE_FUNCTION_FILE_VFS_KIMPORTS_KERN_OPENAT_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_KERN_OPENAT_INDEX:
        operation = PS5_IO_FILE_OPEN; break;
    case PS5_CASE_FUNCTION_FILE_VFS_KIMPORTS_KERN_CLOSE_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_KERN_CLOSE_INDEX:
        operation = PS5_IO_FILE_CLOSE; break;
    case PS5_CASE_FUNCTION_FILE_VFS_KIMPORTS_FGET_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_FGET_INDEX:
        operation = PS5_IO_FILE_GET; break;
    case PS5_CASE_FUNCTION_FILE_VFS_KIMPORTS_FDROP_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_FDROP_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER__FDROP_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_REFCOUNT_RELEASE_INDEX:
        operation = PS5_IO_FILE_DROP; break;
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER__FNOOP_INDEX:
        return ps5_io_file_noop(td, uap);
    case PS5_CASE_FUNCTION_FILE_VFS_KIMPORTS_KERN_IOCTL_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_KERN_IOCTL_INDEX:
        return ps5_io_network(PS5_IO_OP_IOCTL, 0, td, uap);
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_NDINIT_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_NDINIT_ALL_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_NDFREE_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_NDFREE_PNBUF_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_VN_OPEN_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_VN_CLOSE_INDEX:
    case PS5_CASE_FUNCTION_FILE_VFS_LOADER_VN_RDWR_INDEX:
        return ps5_io_nameidata(td, uap);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    return ps5_io_file(operation, td, uap);
}
#endif
