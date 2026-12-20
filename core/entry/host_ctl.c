/*
 * host_ctl.c - the host view ops (LKL_CTL_HOST_MEM / PHYS_* / PROC_* / ACTIVE_*, ops 0x100-0x17f) over the host backend (core/include/lkl_host_backend.h).
 *
 * Two doors, one body: the control syscall (core/entry/ctl.c: copy functions of the call's flavour) and the guest's `host_ctl` host op (kernel pointers, cf = KERNEL: no
 * bounce at all).  Every op validates its arg struct (size, flags == 0), calls the backend member, and copies results to the caller AFTER the member returned: no
 * backend lock is held across a caller copy.  Nothing here allocates; bounce buffers are small stack arrays.
 *
 * The physical alias (docs/HOST_VIEW.md "phys mmap"): Linux address LKL_HOST_PHYS_ALIAS_BASE + pa resolves to host physical `pa` in the projection (window.c / the PS5
 * projector ask lkl_win_phys_hook).  Only a backend with phys_read can be mapped; execute is refused by the caller of the hook.
 */
#include <stddef.h>
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_host_backend.h"
#include "lkl_target.h"

#if LKL_CORE_TEST
static const struct lkl_host_backend *test_backend;
void lkl_host_backend_test_set(const struct lkl_host_backend *be) { test_backend = be; }
#endif

const struct lkl_host_backend *lkl_host_backend(void)
{
    const struct lkl_host_backend *be;

#if LKL_CORE_TEST
    if (test_backend != NULL)
        return test_backend;
#endif
    be = lkl_core_imports.host_backend;      /* FreeBSD: the loader's table; PS5: the stage's ps5_tables_build points it at lkl_ps5_host_backend */
    if (be != NULL && (be->size < sizeof(*be) || be->version != LKL_HOST_BACKEND_VERSION))
        return NULL;                    /* a provider built against another interface: never call into it */
    return be;
}

/* ---- argument handling -------------------------------------------------------------------------------------------------------------------------------- */

struct hctx {
    unsigned cf;
    lkl_host_copy_fn cin, cout;
};

static int h_in(const struct hctx *h, void *kdst, const void *src, unsigned long n)
{
    if (src == NULL)
        return h->cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (h->cf == LKL_CALL_KERNEL) {
        lkl_copy(kdst, src, n);
        return 0;
    }
    return h->cin(kdst, src, n);
}

static int h_out(const struct hctx *h, void *dst, const void *ksrc, unsigned long n)
{
    if (dst == NULL)
        return h->cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (h->cf == LKL_CALL_KERNEL) {
        lkl_copy(dst, ksrc, n);
        return 0;
    }
    return h->cout(dst, ksrc, n);
}

/* Copy in an arg struct whose first member is `u32 size`, then require flags (the second word) == 0. */
static int h_args(const struct hctx *h, void *arg, void *kbuf, unsigned long sz)
{
    lkl_u32 have;
    int e = h_in(h, &have, arg, sizeof(have));

    if (e)
        return e;
    if (have < sz)
        return LKL_EINVAL;
    e = h_in(h, kbuf, arg, sz);
    if (e)
        return e;
    return ((lkl_u32 *)kbuf)[1] != 0 ? LKL_EINVAL : 0;
}

static void h_zero(void *p, unsigned long n)
{
    unsigned char *b = p;

    while (n--)
        *b++ = 0;
}

/* ---- the ops ----------------------------------------------------------------------------------------------------------------------------------------- */

static int op_mem(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_mem_args a;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (be->mem_info == NULL)
        return LKL_ENOSYS;
    h_zero(&a.info, sizeof(a.info));
    e = be->mem_info(&a.info);
    if (e)
        return e;
    if (a.info.npools > LKL_HOST_POOL_MAX)
        a.info.npools = LKL_HOST_POOL_MAX;
    return h_out(h, arg, &a, sizeof(a));
}

static int op_phys_info(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_phys_info_args a;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (be->phys_info == NULL || be->phys_read == NULL)
        return LKL_ENOSYS;
    e = be->phys_info(&a.phys_max, &a.dmap_base);
    if (e)
        return e;
    a.alias_base = LKL_HOST_PHYS_ALIAS_BASE;
    a.alias_len = LKL_HOST_PHYS_ALIAS_LEN;
    a.caps = LKL_HOST_PHYS_C_READ | (be->phys_write != NULL ? LKL_HOST_PHYS_C_WRITE : 0u);
    a.pad = 0;
    return h_out(h, arg, &a, sizeof(a));
}

#define PHYS_BOUNCE 1024u              /* user-flavoured calls move at most this per backend call (stack) */

static int op_phys(const struct hctx *h, const struct lkl_host_backend *be, void *arg, int write)
{
    struct lkl_ctl_host_phys_args a;
    int e = h_args(h, arg, &a, sizeof(a));
    lkl_u64 done = 0;

    if (e)
        return e;
    if (a.len == 0 || a.len > LKL_HOST_PHYS_CHUNK || a.buf == 0)
        return LKL_EINVAL;
    if (write ? be->phys_write == NULL : be->phys_read == NULL)
        return LKL_ENOSYS;
    if (a.pa + a.len < a.pa)
        return LKL_EINVAL;             /* wraps the 64-bit space */
    if (h->cf == LKL_CALL_KERNEL)      /* kernel pointers: the caller's buffer is the bounce */
        return write ? be->phys_write(a.pa, (const void *)(unsigned long)a.buf, a.len)
                     : be->phys_read(a.pa, (void *)(unsigned long)a.buf, a.len);
    while (done < a.len) {
        lkl_u8 bounce[PHYS_BOUNCE];
        lkl_u32 n = a.len - (lkl_u32)done < PHYS_BOUNCE ? a.len - (lkl_u32)done : PHYS_BOUNCE;

        if (write) {
            e = h_in(h, bounce, (const void *)(unsigned long)(a.buf + done), n);
            if (e == 0)
                e = be->phys_write(a.pa + done, bounce, n);
        } else {
            e = be->phys_read(a.pa + done, bounce, n);
            if (e == 0)
                e = h_out(h, (void *)(unsigned long)(a.buf + done), bounce, n);
        }
        if (e)
            return e;
        done += n;
    }
    return 0;
}

/* Can the mmap alias enter every 4 KiB page of the range?  The projection enters host memory through its host page descriptor (lkl_win_page), so a page the host has no live descriptor for
 * (BIOS ROM, device memory, reserved holes) would crash the mapper on first touch: the guest asks here at mmap time and refuses the mapping instead, and a reader falls back to pread (which
 * only needs the direct map).  The backend decides what a live descriptor is (phys_page_ok). */
static int op_phys_mappable(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_phys_map_args a;
    lkl_u32 i;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (a.npages == 0 || a.npages > LKL_HOST_PHYS_MAP_PAGES || (a.pa & 0xfffull) != 0 || a.pa + ((lkl_u64)a.npages << 12) < a.pa)
        return LKL_EINVAL;
    if (be->phys_read == NULL || be->phys_page_ok == NULL)
        return LKL_ENOSYS;
    for (i = 0; i < a.npages; i++) {
        e = be->phys_page_ok(a.pa + ((lkl_u64)i << 12));
        if (e)
            return e;
    }
    return 0;
}

#define LIST_CHUNK 128u

static int op_proc_list(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_proc_list_args a;
    int e = h_args(h, arg, &a, sizeof(a));
    lkl_u32 stored = 0, total = 0;

    if (e)
        return e;
    if (be->proc_list == NULL)
        return LKL_ENOSYS;
    if (a.max != 0 && a.buf == 0)
        return LKL_EINVAL;
    if (h->cf == LKL_CALL_KERNEL) {
        e = be->proc_list(a.skip, (lkl_u32 *)(unsigned long)a.buf, a.max, &total);
        if (e)
            return e;
        stored = total > a.skip ? total - a.skip : 0;
        a.count = stored < a.max ? stored : a.max;
        a.total = total;
        return h_out(h, arg, &a, sizeof(a));
    }
    do {
        lkl_u32 chunk[LIST_CHUNK];
        lkl_u32 want = a.max - stored < LIST_CHUNK ? a.max - stored : LIST_CHUNK;

        e = be->proc_list(a.skip + stored, chunk, want, &total);
        if (e)
            return e;
        {
            lkl_u32 have = total > a.skip + stored ? total - (a.skip + stored) : 0;

            if (have > want)
                have = want;
            if (have != 0) {
                e = h_out(h, (void *)(unsigned long)(a.buf + (lkl_u64)stored * 4), chunk, (unsigned long)have * 4);
                if (e)
                    return e;
            }
            stored += have;
            if (have < want)
                break;
        }
    } while (stored < a.max);
    a.count = stored;
    a.total = total;
    return h_out(h, arg, &a, sizeof(a));
}

static int op_proc_info(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_proc_info_args a;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (be->proc_info == NULL)
        return LKL_ENOSYS;
    h_zero(&a.info, sizeof(a.info));
    e = be->proc_info(a.pid, &a.info);
    if (e)
        return e;
    if (a.info.nmem > LKL_HOST_PROC_MEMT_MAX)
        a.info.nmem = LKL_HOST_PROC_MEMT_MAX;
    if (a.info.nextra > LKL_HOST_PROC_EXTRA_MAX)
        a.info.nextra = LKL_HOST_PROC_EXTRA_MAX;
    a.info.name[LKL_HOST_NAME_MAX - 1] = 0;
    return h_out(h, arg, &a, sizeof(a));
}

#define MAPS_CHUNK 8u

static int op_proc_maps(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_proc_maps_args a;
    int e = h_args(h, arg, &a, sizeof(a));
    lkl_u32 stored = 0, total = 0;
    lkl_u64 gen = 0;

    if (e)
        return e;
    if (be->proc_maps == NULL)
        return LKL_ENOSYS;
    if (a.max != 0 && a.buf == 0)
        return LKL_EINVAL;
    if (h->cf == LKL_CALL_KERNEL) {
        lkl_u32 n = 0;

        e = be->proc_maps(a.pid, a.skip, (struct lkl_host_map_entry *)(unsigned long)a.buf, a.max, &n, &total, &gen);
        if (e)
            return e;
        a.count = n < a.max ? n : a.max;
        a.total = total;
        a.gen = gen;
        return h_out(h, arg, &a, sizeof(a));
    }
    do {
        struct lkl_host_map_entry chunk[MAPS_CHUNK];
        lkl_u32 want = a.max - stored < MAPS_CHUNK ? a.max - stored : MAPS_CHUNK, n = 0;
        lkl_u64 g = 0;

        e = be->proc_maps(a.pid, a.skip + stored, chunk, want, &n, &total, &g);
        if (e)
            return e;
        if (stored != 0 && g != gen)
            return LKL_EAGAIN;          /* the map changed between this call's own chunks: the caller retries */
        gen = g;
        if (n > want)
            n = want;
        if (n != 0) {
            e = h_out(h, (void *)(unsigned long)(a.buf + (lkl_u64)stored * sizeof(chunk[0])), chunk, (unsigned long)n * sizeof(chunk[0]));
            if (e)
                return e;
        }
        stored += n;
        if (n < want)
            break;
    } while (stored < a.max);
    a.count = stored;
    a.total = total;
    a.gen = gen;
    return h_out(h, arg, &a, sizeof(a));
}

static int op_active_get(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_active_args a;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (be->active_get == NULL)
        return LKL_ENOSYS;
    h_zero(a.name, sizeof(a.name));
    e = be->active_get(&a.pid, a.name);
    if (e)
        return e;
    a.name[LKL_HOST_NAME_MAX - 1] = 0;
    return h_out(h, arg, &a, sizeof(a));
}

static int op_active_set(const struct hctx *h, const struct lkl_host_backend *be, void *arg)
{
    struct lkl_ctl_host_active_args a;
    int e = h_args(h, arg, &a, sizeof(a));

    if (e)
        return e;
    if (be->active_set == NULL)
        return LKL_ENOSYS;
    return be->active_set(a.pid);
}

int lkl_host_ctl(unsigned op, void *arg, unsigned cf, lkl_host_copy_fn copy_in, lkl_host_copy_fn copy_out)
{
    const struct lkl_host_backend *be = lkl_host_backend();
    struct hctx h = { cf, copy_in, copy_out };

    if (cf != LKL_CALL_KERNEL && (copy_in == NULL || copy_out == NULL))
        return LKL_ENXIO;
    if (op > LKL_CTL_HOST_PROC_LAST || op < LKL_CTL_HOST_BASE)
        return LKL_ENOSYS;              /* the HostFs range is routed by its owner */
    if (be == NULL)
        return LKL_ENOSYS;
    switch (op) {
    case LKL_CTL_HOST_MEM:        return op_mem(&h, be, arg);
    case LKL_CTL_HOST_PHYS_INFO:  return op_phys_info(&h, be, arg);
    case LKL_CTL_HOST_PHYS_READ:  return op_phys(&h, be, arg, 0);
    case LKL_CTL_HOST_PHYS_WRITE: return op_phys(&h, be, arg, 1);
    case LKL_CTL_HOST_PHYS_MAPPABLE: return op_phys_mappable(&h, be, arg);
    case LKL_CTL_HOST_PROC_LIST:  return op_proc_list(&h, be, arg);
    case LKL_CTL_HOST_PROC_INFO:  return op_proc_info(&h, be, arg);
    case LKL_CTL_HOST_PROC_MAPS:  return op_proc_maps(&h, be, arg);
    case LKL_CTL_HOST_ACTIVE_GET: return op_active_get(&h, be, arg);
    case LKL_CTL_HOST_ACTIVE_SET: return op_active_set(&h, be, arg);
    default:                      return LKL_ENOSYS;
    }
}

/* ---- the guest's door ---------------------------------------------------------------------------------------------------------------------------------- */

static int host_op_ctl(unsigned int op, void *arg)
{
    int e = lkl_host_ctl(op, arg, LKL_CALL_KERNEL, NULL, NULL);

    return e > 0 ? -e : e;              /* the guest's convention: a negative errno */
}

/* The projection's question for a Linux-visible address: is it host physical memory, and which. */
static int phys_hook(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa)
{
    const struct lkl_host_backend *be;

    if (!lkl_win_is_phys(addr))
        return -1;
    be = lkl_host_backend();
    if (be == NULL || be->phys_read == NULL || (prot & 4u) != 0)
        return -1;                      /* no physical view, or an execute mapping */
    *pa = addr - LKL_HOST_PHYS_ALIAS_BASE;
    return 0;
}

void lkl_host_view_install(void)
{
    lkl_core_host_ops.host_ctl = host_op_ctl;
    lkl_win_phys_hook = phys_hook;
}
