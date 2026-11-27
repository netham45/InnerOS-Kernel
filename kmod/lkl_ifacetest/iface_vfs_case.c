/* Real native namei/vnode contracts. The CLI waits interruptibly on an owned
 * supervisor job; a VFS operation already executing is never falsely unwound.
 * Only existing read-only objects are opened, and every acquired vnode closes
 * before the job retires. Native panic is an assertion-only dependency: its
 * NDINIT precondition is checked on both the success and error paths, never
 * deliberately violated. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/capsicum.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "iface_control.h"
#include "iface_isolation.h"
#include "iface_vfs_case.h"

static const char *const vfs_ids[] = {
    "loader.NDFREE_PNBUF", "loader.NDINIT", "loader.NDINIT_ALL",
    "loader.NDFREE", "loader.NDF_ONLY_PNBUF", "loader.uma_zfree",
    "loader.vn_close", "loader.vn_open", "loader.vn_rdwr",
    "loader.VOP_GETATTR", "loader.VOP_UNLOCK", "loader.VREG", "loader.panic",
    "inline.sizeof.nameidata", "inline.sizeof.vattr",
    "inline.struct.nameidata.ni_vp", "inline.struct.vattr.va_size",
    "inline.struct.vnode.v_type"
};

int
iface_vfs_case_handles(const char *id)
{
    size_t n;

    for (n = 0; n < nitems(vfs_ids); n++)
        if (strcmp(id, vfs_ids[n]) == 0)
            return (1);
    return (0);
}

static void
vfs_init(struct iface_context *ctx, struct nameidata *nd, const char *path)
{
#if __FreeBSD_version >= 1400000
    NDINIT(nd, LOOKUP, FOLLOW, UIO_SYSSPACE, path);
    iface_check(ctx, nd->ni_rightsneeded != NULL &&
        nd->ni_rightsneeded == &cap_no_rights &&
        cap_rights_is_empty(nd->ni_rightsneeded),
        "NDINIT assertion condition/rightsp contract did not hold");
#else
    cap_rights_t empty;

    cap_rights_init(&empty);
    NDINIT(nd, LOOKUP, FOLLOW, UIO_SYSSPACE, path, ctx->td);
    IFACE_SHARED_VFS_RIGHTS(ctx, cap_rights_is_valid(&nd->ni_rightsneeded),
        memcmp(&nd->ni_rightsneeded, &empty, sizeof(empty)) == 0);
#endif
}

static void
vfs_free_name(struct nameidata *nd)
{
#if __FreeBSD_version >= 1400000
    NDFREE_PNBUF(nd);
#else
    NDFREE(nd, NDF_ONLY_PNBUF);
#endif
}

static void
vfs_unlock(struct vnode *vp)
{
#if __FreeBSD_version >= 1400000
    VOP_UNLOCK(vp);
#else
    VOP_UNLOCK(vp, 0);
#endif
}

static int
vfs_owned(struct iface_context *ctx)
{
    const uint64_t guard = UINT64_C(0x694643765346536e);
    struct {
        uint64_t before;
        struct nameidata value;
        uint64_t after;
    } nd;
    struct {
        uint64_t before;
        struct vattr value;
        uint64_t after;
    } va;
    struct vnode *vp = NULL;
    u_int critnest = curthread->td_critnest;
    unsigned char byte = 0;
    ssize_t resid = 1;
    int error, flags;
    bool locked = false;

    bzero(&nd, sizeof(nd));
    bzero(&va, sizeof(va));
    nd.before = nd.after = va.before = va.after = guard;
    error = iface_case_checkpoint(ctx, IFACE_CASE_SETUP);
    if (error != 0)
        goto out;
    vfs_init(ctx, &nd.value, "/boot/kernel/kernel");
    flags = FREAD;
    error = vn_open(&nd.value, &flags, 0, NULL);
    ctx->result->observed_errno = error;
    if (!iface_check(ctx, error == 0,
        "native VFS fixture could not open the live kernel image"))
        goto out;
    vp = nd.value.ni_vp;
    locked = true;
    vfs_free_name(&nd.value);
    iface_check(ctx, vp != NULL && vp->v_type == VREG,
        "native nameidata did not return a regular vnode");
    vfs_unlock(vp);
    locked = false;
    error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0)
        goto close;
    error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
    if (!iface_check(ctx, error == 0, "native VFS fixture relock failed"))
        goto close;
    locked = true;
    error = VOP_GETATTR(vp, &va.value, ctx->td->td_ucred);
    iface_check(ctx, error == 0 && va.value.va_size > 0,
        "native VOP_GETATTR did not populate the regular file size");
    if (error == 0) {
        error = vn_rdwr(UIO_READ, vp, &byte, 1, 0, UIO_SYSSPACE,
            IO_NODELOCKED, ctx->td->td_ucred, NOCRED, &resid, ctx->td);
        iface_check(ctx, error == 0 && resid == 0,
            "native vn_rdwr did not read a kernel image byte");
    }
close:
    if (locked) {
        vfs_unlock(vp);
        locked = false;
    }
    error = vn_close(vp, FREAD, ctx->td->td_ucred, ctx->td);
    vp = NULL;
    iface_check(ctx, error == 0, "native vnode close failed");
    if (iface_case_cancelled(ctx)) {
        error = ECANCELED;
        goto out;
    }
    /* /dev/null is a character device: a child lookup is deterministically
     * ENOTDIR, without creating or assuming an absent filesystem pathname. */
    vfs_init(ctx, &nd.value, "/dev/null/lkl-ifacetest-child");
    flags = FREAD;
    error = vn_open(&nd.value, &flags, 0, NULL);
    iface_check(ctx, error == ENOTDIR,
        "native NDINIT/vn_open error path did not reject a non-directory");
    if (error == 0) {
        vp = nd.value.ni_vp;
        vfs_free_name(&nd.value);
        vfs_unlock(vp);
        (void)vn_close(vp, FREAD, ctx->td->td_ucred, ctx->td);
        vp = NULL;
    }
    error = iface_case_checkpoint(ctx, IFACE_CASE_FINISH);
out:
    iface_check(ctx, nd.before == guard && nd.after == guard &&
        va.before == guard && va.after == guard,
        "native nameidata/vattr operation crossed its production object size");
    iface_check(ctx, curthread->td_critnest == critnest,
        "native VFS case leaked critical nesting");
    if (error != 0)
        ctx->result->observed_errno = error;
    if (ctx->result->detail[0] == '\0')
        strlcpy(ctx->result->detail,
#if __FreeBSD_version >= 1400000
            "native VFS success/ENOTDIR; NDINIT nonnull-rights assertion holds; panic never triggered",
#else
            "native 11 VFS success/ENOTDIR; value-rights NDINIT_ALL; no native nonnull-pointer assertion",
#endif
            sizeof(ctx->result->detail));
    return (error);
}

int
iface_run_vfs_case(const char *id, struct iface_context *ctx)
{
    if (!iface_vfs_case_handles(id))
        return (ENOENT);
    return (iface_isolation_run_owned(ctx, vfs_owned));
}
