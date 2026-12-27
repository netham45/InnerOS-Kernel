/* core_gpu_host_driver.inc - the guest side (a virtio-PCI "Linux driver": pci_ops probe + modern register access, descriptor chains, request helpers, bring-up/tear-down).  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 3: the guest side: a modern virtio-PCI driver for the device, descriptor chains of any shape, request helpers
 * ============================================================================================================================================================ */

static struct lkl_kimports ki2;                    /* what the device and the window see (the host layer keeps the mock page table of `ki`) */
static struct lkl_kabi kabi2;                      /* a private copy for the device: the tests edit it while host threads read `kabi` */
#ifndef RAM_BYTES
#define RAM_BYTES (16ul << 20)
#endif
static unsigned char *g_ram;
static unsigned long g_ram_off;
static int g_irq_number;
static long g_irq_triggers;
int lkl_get_free_irq(const char *u) { (void)u; return __atomic_load_n(&g_irq_fail, __ATOMIC_SEQ_CST) ? -1 : ++g_irq_number; }
void lkl_put_irq(int i, const char *u) { (void)i; (void)u; }
int lkl_is_running(void) { return __atomic_load_n(&g_running, __ATOMIC_SEQ_CST); }
int lkl_trigger_irq(int irq) { (void)irq; __atomic_add_fetch(&g_irq_triggers, 1, __ATOMIC_RELAXED); return 0; }

static void *ram_alloc(unsigned long n, unsigned long align)
{
    g_ram_off = (g_ram_off + align - 1) & ~(align - 1);
    if (g_ram_off + n > RAM_BYTES)
        abort();
    g_ram_off += n;
    return g_ram + g_ram_off - n;
}

/* a wrapping scratch arena for request buffers (a request is complete long before the arena wraps; pending fenced ones are few) */
#define SCRATCH_BYTES (6ul << 20)
static unsigned char *g_scratch;
static unsigned long g_scratch_off;
static void *scratch(unsigned long n)
{
    void *p;

    g_scratch_off = (g_scratch_off + 63) & ~63ul;
    if (g_scratch_off + n > SCRATCH_BYTES)
        g_scratch_off = 0;
    p = g_scratch + g_scratch_off;
    g_scratch_off += n;
    return p;
}

/* Register names: the virtio-mmio offsets this harness was written against.  The GPU is a modern virtio-PCI function (core/dev/dev_vpci.c), so mmio_rc()
 * maps every name onto the PCI register it stands for: the common cfg (features, status, queue select/size/enable/addresses), the ISR (INT_STATUS: the read
 * clears it, INT_ACK is therefore a no-op), the notify area (QUEUE_NOTIFY = a write to 0x3000 + 4 * queue), the device cfg (CONFIG) and the shared memory
 * capability (SHM_*: what the Linux driver derives from the SHARED_MEMORY_CFG capability and BAR2).  The PCI side is probed like Linux does it (pci_probe). */
#define R_DEV_FEATURES 0x010
#define R_DEV_FEATURES_SEL 0x014
#define R_DRV_FEATURES 0x020
#define R_DRV_FEATURES_SEL 0x024
#define R_QUEUE_SEL 0x030
#define R_QUEUE_NUM_MAX 0x034
#define R_QUEUE_NUM 0x038
#define R_QUEUE_READY 0x044
#define R_QUEUE_NOTIFY 0x050
#define R_INT_STATUS 0x060
#define R_INT_ACK 0x064
#define R_STATUS 0x070
#define R_DESC_LO 0x080
#define R_DESC_HI 0x084
#define R_AVAIL_LO 0x090
#define R_AVAIL_HI 0x094
#define R_USED_LO 0x0a0
#define R_USED_HI 0x0a4
#define R_SHM_SEL 0x0ac
#define R_SHM_LEN_LO 0x0b0
#define R_SHM_LEN_HI 0x0b4
#define R_SHM_BASE_LO 0x0b8
#define R_SHM_BASE_HI 0x0bc
#define R_CONFIG 0x100

/* the PCI function the "Linux driver" found (pci_probe) */
static struct lkl_dev_pci_ops *g_pops;
static struct lkl_pci_dev *g_pdev;
static unsigned long g_bar0;                      /* BAR0: the iomem token resource_alloc returned */
static u64 g_bar2;                                /* BAR2: the window base resource_alloc returned */
static u64 g_bar0_size, g_bar2_size;
static int g_shm_found;
static u64 g_shm_off, g_shm_len;                  /* the SHARED_MEMORY_CFG capability (id 1) */
static u32 g_shm_sel;
static u32 g_notify_mult;
static u32 g_cap_common[4], g_cap_isr[4], g_cap_dev[4], g_cap_notify[4];     /* bar, offset, length, present */
#define PCI_COMMON 0x0000u
#define PCI_ISR 0x1000u
#define PCI_DEVCFG 0x2000u
#define PCI_NOTIFY 0x3000u

static int bar_rc(u32 off, void *v, int size, int write)
{
    return lkl_dev_iomem_access((const volatile void *)(g_bar0 + off), v, size, write);
}

static int mmio_rc(u32 off, void *v, int size, int write)
{
    u64 tmp = 0;
    u32 boff;
    int w = 4, rc;

    if (off >= R_CONFIG)
        return bar_rc(PCI_DEVCFG + (off - R_CONFIG), v, size, write);
    if (size != 4)
        return -1;                                 /* these registers are 32 bit in the mmio view */
    switch (off) {
    case R_DEV_FEATURES_SEL: boff = 0x00; break;
    case R_DEV_FEATURES: boff = 0x04; break;
    case R_DRV_FEATURES_SEL: boff = 0x08; break;
    case R_DRV_FEATURES: boff = 0x0c; break;
    case R_QUEUE_SEL: boff = 0x16; w = 2; break;
    case R_QUEUE_NUM_MAX: if (write) return -1; boff = 0x18; w = 2; break;      /* queue_size reads the maximum until the driver writes a size */
    case R_QUEUE_NUM: boff = 0x18; w = 2; break;
    case R_QUEUE_READY: boff = 0x1c; w = 2; break;
    case R_QUEUE_NOTIFY:
        if (!write)
            return -1;
        boff = PCI_NOTIFY + g_notify_mult * *(u32 *)v;
        w = 2;
        break;
    case R_INT_STATUS: if (write) return -1; boff = PCI_ISR; w = 1; break;
    case R_INT_ACK: return write ? 0 : -1;
    case R_STATUS: boff = 0x14; w = 1; break;
    case R_DESC_LO: boff = 0x20; break;
    case R_DESC_HI: boff = 0x24; break;
    case R_AVAIL_LO: boff = 0x28; break;
    case R_AVAIL_HI: boff = 0x2c; break;
    case R_USED_LO: boff = 0x30; break;
    case R_USED_HI: boff = 0x34; break;
    case R_SHM_SEL:
        if (!write)
            return -1;
        g_shm_sel = *(u32 *)v;
        return 0;
    case R_SHM_LEN_LO: case R_SHM_LEN_HI: case R_SHM_BASE_LO: case R_SHM_BASE_HI: {
        u64 len = ~0ull, base = 0;

        if (write)
            return -1;
        if (g_shm_found && g_shm_sel == 1) {
            len = g_shm_len;
            base = g_bar2 + g_shm_off;
        }
        *(u32 *)v = off == R_SHM_LEN_LO ? (u32)len : off == R_SHM_LEN_HI ? (u32)(len >> 32) : off == R_SHM_BASE_LO ? (u32)base : (u32)(base >> 32);
        return 0;
    }
    default:
        return -1;
    }
    if (write) {
        tmp = *(u32 *)v;
        return bar_rc(boff, &tmp, w, 1);
    }
    rc = bar_rc(boff, &tmp, w, 0);
    if (rc == 0)
        *(u32 *)v = (u32)tmp;
    return rc;
}
static u32 mmio_r(u32 off)
{
    u32 v = 0xdeadbeef;

    if (mmio_rc(off, &v, 4, 0) != 0)
        CHECK(!"mmio read failed");
    return v;
}
static void mmio_w(u32 off, u32 v)
{
    if (mmio_rc(off, &v, 4, 1) != 0)
        CHECK(!"mmio write failed");
}

struct vdesc { u64 addr; u32 len; u16 flags, next; };
#define VQ_NUM 1024
struct vq {
    struct vdesc *desc;
    u16 *avail;                                   /* flags, idx, ring[], used_event */
    u8 *used;                                     /* flags(2), idx(2), ring[]{id,len}, avail_event */
    u16 avail_idx, last_used;
    u8 busy[VQ_NUM];
    u16 chain_n[VQ_NUM];
    int done[VQ_NUM];
    u32 done_len[VQ_NUM];
    u32 turn[VQ_NUM];                             /* completed requests of the head: tells a request from a later one on the same head */
    int order[4096], norder;                      /* heads in completion order */
};
static struct vq g_vq[2];

static void vq_setup(int q)
{
    struct vq *v = &g_vq[q];

    memset(v, 0, sizeof(*v));
    v->desc = ram_alloc(VQ_NUM * sizeof(struct vdesc), 64);
    v->avail = ram_alloc(6 + 2 * VQ_NUM, 64);
    v->used = ram_alloc(6 + 8 * VQ_NUM, 64);
    memset(v->desc, 0, VQ_NUM * sizeof(struct vdesc));
    memset(v->avail, 0, 6 + 2 * VQ_NUM);
    memset(v->used, 0, 6 + 8 * VQ_NUM);
    mmio_w(R_QUEUE_SEL, (u32)q);
    CHECK(mmio_r(R_QUEUE_NUM_MAX) == VQ_NUM);
    mmio_w(R_QUEUE_NUM, VQ_NUM);
    mmio_w(R_DESC_LO, (u32)(uintptr_t)v->desc);
    mmio_w(R_DESC_HI, (u32)((uintptr_t)v->desc >> 32));
    mmio_w(R_AVAIL_LO, (u32)(uintptr_t)v->avail);
    mmio_w(R_AVAIL_HI, (u32)((uintptr_t)v->avail >> 32));
    mmio_w(R_USED_LO, (u32)(uintptr_t)v->used);
    mmio_w(R_USED_HI, (u32)((uintptr_t)v->used >> 32));
    mmio_w(R_QUEUE_READY, 1);
    CHECK(mmio_r(R_QUEUE_READY) == 1);
}

struct seg { void *p; u32 len; int write; };

/* Post one chain; returns its head or -1 when the descriptors are exhausted. */
static int vq_post(int q, const struct seg *s, int n)
{
    struct vq *v = &g_vq[q];
    int idx[VQ_NUM], i, k = 0;

    for (i = 0; i < VQ_NUM && k < n; i++)
        if (!v->busy[i])
            idx[k++] = i;
    if (k < n || n == 0)
        return -1;
    for (i = 0; i < n; i++) {
        v->busy[idx[i]] = 1;
        v->desc[idx[i]].addr = (u64)(uintptr_t)s[i].p;
        v->desc[idx[i]].len = s[i].len;
        v->desc[idx[i]].flags = (u16)((s[i].write ? 2 : 0) | (i + 1 < n ? 1 : 0));
        v->desc[idx[i]].next = (u16)(i + 1 < n ? idx[i + 1] : 0);
    }
    v->chain_n[idx[0]] = (u16)n;
    v->done[idx[0]] = 0;
    v->avail[2 + (v->avail_idx % VQ_NUM)] = (u16)idx[0];
    v->avail_idx++;
    __atomic_store_n(&v->avail[1], v->avail_idx, __ATOMIC_RELEASE);
    mmio_w(R_QUEUE_NOTIFY, (u32)q);
    return idx[0];
}

/* Collect used entries; returns the number of newly completed requests. */
static int vq_reap(int q)
{
    struct vq *v = &g_vq[q];
    u16 uidx = __atomic_load_n((u16 *)(v->used + 2), __ATOMIC_ACQUIRE);
    int n = 0;

    while (v->last_used != uidx) {
        u32 *e = (u32 *)(v->used + 4 + 8 * (v->last_used % VQ_NUM));
        u32 id = e[0], len = e[1];
        u16 d = (u16)id;
        int i, cn = v->chain_n[id];

        v->done[id] = 1;
        v->turn[id]++;
        v->done_len[id] = len;
        if (v->norder < 4096)
            v->order[v->norder++] = (int)id;
        for (i = 0; i < cn; i++) {                /* free the chain */
            v->busy[d] = 0;
            d = v->desc[d].next;
        }
        v->last_used++;
        n++;
    }
    return n;
}

static int vq_wait(int q, int head, u32 *len, int timeout_ms)
{
    long long deadline = now_ns() + (long long)timeout_ms * 1000000ll;

    for (;;) {
        vq_reap(q);
        if (g_vq[q].done[head]) {
            g_vq[q].done[head] = 0;
            if (len)
                *len = g_vq[q].done_len[head];
            return 0;
        }
        if (now_ns() > deadline)
            return -1;
        usleep(150);
    }
}

static int vq_done(int q, int head)
{
    vq_reap(q);
    return g_vq[q].done[head];
}

/* ---- virtio-gpu requests --------------------------------------------------------------------------------------------------------------------------- */
struct vh { u32 type, flags; u64 fence; u32 ctx; u8 ring, pad[3]; } __attribute__((packed));
_Static_assert(sizeof(struct vh) == 24, "vh");

#define VC_DISPLAY_INFO 0x0100
#define VC_CREATE_2D 0x0101
#define VC_UNREF 0x0102
#define VC_SET_SCANOUT 0x0103
#define VC_TRANSFER_2D 0x0105
#define VC_CAPSET_INFO 0x0108
#define VC_CAPSET 0x0109
#define VC_EDID 0x010a
#define VC_UUID 0x010b
#define VC_BLOB 0x010c
#define VC_CTX_CREATE 0x0200
#define VC_CTX_DESTROY 0x0201
#define VC_ATTACH 0x0202
#define VC_DETACH 0x0203
#define VC_SUBMIT 0x0207
#define VC_MAP 0x0208
#define VC_UNMAP 0x0209
#define VC_SET_LIMITS 0x0f00
#define VC_SIZE_3D 0x0f01
#define VC_STORAGE_3D 0x0f02
#define VC_POOL_GIVE 0x0f03
#define VC_POOL_TAKE 0x0f04
#define VC_BACKING_NONE 0x0f05
#define VC_PROOFS 0x0f06
#define VC_CTX_CLOSING 0x0f07
#define VC_MOVE 0x0f08
#define VR_LKL_SIZE 0x1180
#define VR_LKL_POOL_CHUNK 0x1182
#define VR_LKL_PROOFS 0x1181
#define VR_OK 0x1100
#define VR_DISPLAY 0x1101
#define VR_CAPSET_INFO 0x1102
#define VR_CAPSET 0x1103
#define VR_MAP_INFO 0x1106
#define VR_UNSPEC 0x1200
#define VR_OOM 0x1201
#define VR_BAD_RES 0x1203
#define VR_BAD_CTX 0x1204
#define VR_BAD_PARAM 0x1205
#define VF_FENCE 1u
#define VF_RING 2u

struct vreq { int head; u8 *resp; u32 resp_cap; int q; u32 turn; };

/* Post a request: the out bytes (cmd + extra) split into `so` descriptors, a response area of `cap` bytes split into `si` descriptors (0 = none). */
static struct vreq vg_post_q(int q, const void *cmd, u32 cmdlen, const void *extra, u32 extralen, u32 cap, int so, int si)
{
    struct vreq r = { -1, NULL, cap, q, 0 };
    u32 total = cmdlen + extralen, off = 0, i;
    u8 *out = scratch(total + 8);
    struct seg segs[300];
    int n = 0, k;

    memcpy(out, cmd, cmdlen);
    if (extralen)
        memcpy(out + cmdlen, extra, extralen);
    if (so < 1)
        so = 1;
    if ((u32)so > total)
        so = (int)total;
    for (k = 0; k < so && total; k++) {
        u32 len = k == so - 1 ? total - off : total / (u32)so;

        segs[n].p = out + off;
        segs[n].len = len;
        segs[n].write = 0;
        off += len;
        n++;
    }
    if (cap) {
        u8 *in = scratch(cap + 8);

        memset(in, 0xa5, cap);
        r.resp = in;
        if (si < 1)
            si = 1;
        if ((u32)si > cap)
            si = (int)cap;
        off = 0;
        for (k = 0; k < si; k++) {
            u32 len = k == si - 1 ? cap - off : cap / (u32)si;

            segs[n].p = in + off;
            segs[n].len = len;
            segs[n].write = 1;
            off += len;
            n++;
        }
    }
    (void)i;
    r.head = vq_post(q, segs, n);
    if (r.head >= 0)
        r.turn = g_vq[q].turn[r.head];
    return r;
}
static struct vreq vg_post(const void *cmd, u32 cmdlen, const void *extra, u32 extralen, u32 cap)
{
    return vg_post_q(0, cmd, cmdlen, extra, extralen, cap, 1, 1);
}
static int vg_wait(const struct vreq *r, u32 *used, int timeout_ms)
{
    return r->head < 0 ? -1 : vq_wait(r->q, r->head, used, timeout_ms);
}
static u32 resp_type(const struct vreq *r) { u32 t; memcpy(&t, r->resp, 4); return t; }
static void resp_hdr(const struct vreq *r, struct vh *h) { memcpy(h, r->resp, sizeof(*h)); }

/* The server holds `n` exported scanout images.  A release is queued by the job that drops the image and sent by the worker's loop after it, so it may come just behind the job's answer. */
static int scanout_live_is(int n)
{
    for (int i = 0; i < 2000 && __atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) != n; i++)
        usleep(500);
    return __atomic_load_n(&S.scanout_live, __ATOMIC_SEQ_CST) == n;
}

static void mkh(struct vh *h, u32 type, u32 flags, u64 fence, u32 ctx, u32 ring)
{
    memset(h, 0, sizeof(*h));
    h->type = type;
    h->flags = flags;
    h->fence = fence;
    h->ctx = ctx;
    h->ring = (u8)ring;
}

/* A synchronous request: returns the response type (0 = no completion / no response area). */
static u32 vg_sync(const void *cmd, u32 cmdlen, const void *extra, u32 extralen, u32 *used_out, struct vreq *rq_out)
{
    struct vreq r = vg_post(cmd, cmdlen, extra, extralen, 512);
    u32 used = 0, t;

    if (vg_wait(&r, &used, 8000) != 0)
        return 0;
    t = resp_type(&r);
    if (used_out)
        *used_out = used;
    if (rq_out)
        *rq_out = r;
    return t;
}

static u32 c_simple(u32 type, u32 ctx, u32 a, u32 b)
{
    struct { struct vh h; u32 a, b; } c;

    mkh(&c.h, type, 0, 0, ctx, 0);
    c.a = a;
    c.b = b;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}

static struct vreq c_ctx_create_post(u32 ctx, u32 init)
{
    struct vgc { struct vh h; u32 nlen, init; char name[64]; } c;

    memset(&c, 0, sizeof(c));
    mkh(&c.h, VC_CTX_CREATE, 0, 0, ctx, 0);
    c.nlen = 4;
    c.init = init;
    memcpy(c.name, "test", 4);
    return vg_post(&c, sizeof(c), NULL, 0, 24);
}
static u32 c_ctx_create(u32 ctx, u32 init)
{
    struct vreq q = c_ctx_create_post(ctx, init);
    u32 used;

    return vg_wait(&q, &used, 8000) == 0 ? resp_type(&q) : 0;
}
static u32 c_ctx_destroy(u32 ctx)
{
    struct vh h;

    mkh(&h, VC_CTX_DESTROY, 0, 0, ctx, 0);
    return vg_sync(&h, sizeof(h), NULL, 0, NULL, NULL);
}
static struct vreq c_submit_post(u32 ctx, u32 ring, u32 flags, u64 fence, const void *data, u32 size, u32 claimed, int so)
{
    struct { struct vh h; u32 size, pad; } c;

    mkh(&c.h, VC_SUBMIT, flags, fence, ctx, ring);
    c.size = claimed;
    c.pad = 0;
    return vg_post_q(0, &c, sizeof(c), data, size, 64, so, 1);
}
static struct vh g_last_hdr;       /* the response header of the last c_submit(): the reason of an error answer is in pad[0] (why this command) and pad[1] (why the context is gone), dev_gpu_why.h */
static u32 c_submit(u32 ctx, u32 ring, u32 flags, const void *data, u32 size)
{
    struct vreq r = c_submit_post(ctx, ring, flags, 0, data, size, size, 1);
    u32 used;

    memset(&g_last_hdr, 0, sizeof(g_last_hdr));
    if (vg_wait(&r, &used, 8000) != 0)
        return 0;
    resp_hdr(&r, &g_last_hdr);
    return resp_type(&r);
}
static u32 c_blob(u32 ctx, u32 res, u32 mem, u32 flags, u64 blob_id, u64 size, u32 nr)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;

    mkh(&c.h, VC_BLOB, 0, 0, ctx, 0);
    c.res = res; c.mem = mem; c.flags = flags; c.nr = nr; c.blob_id = blob_id; c.size = size;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}
static u32 c_map(u32 res, u64 off, u32 *map_info)
{
    struct { struct vh h; u32 res, pad; u64 off; } c;
    struct vreq r;
    u32 t;

    mkh(&c.h, VC_MAP, 0, 0, 0, 0);
    c.res = res; c.pad = 0; c.off = off;
    t = vg_sync(&c, sizeof(c), NULL, 0, NULL, &r);
    if (t == VR_MAP_INFO && map_info)
        memcpy(map_info, r.resp + sizeof(struct vh), 4);
    return t;
}
static u32 c_res(u32 type, u32 ctx, u32 res)
{
    return c_simple(type, ctx, res, 0);
}

/* ---- guest memory (docs/PS5_GPU_GUEST_MEMORY.md): what the guest kernel sends ---- */
struct ment { u64 addr; u32 len, pad; } __attribute__((packed));
struct c3d { struct vh h; u32 res, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, pad; } __attribute__((packed));

/* c_res without waiting for the answer. */
static struct vreq c_res_post(u32 type, u32 ctx, u32 res)
{
    struct { struct vh h; u32 a, b; } c;

    mkh(&c.h, type, 0, 0, ctx, 0);
    c.a = res;
    c.b = 0;
    return vg_post(&c, sizeof(c), NULL, 0, 24);
}

static u32 c_set_limits(u64 heap, u64 gl)
{
    struct { struct vh h; u64 heap, gl; } c;

    mkh(&c.h, VC_SET_LIMITS, 0, 0, 0, 0);
    c.heap = heap;
    c.gl = gl;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}
static void c3d_init(struct c3d *c, u32 type, u32 res, u32 w, u32 h)
{
    memset(c, 0, sizeof(*c));
    mkh(&c->h, type, 0, 0, 0, 0);
    c->res = res; c->target = 2; c->format = 1; c->bind = 2; c->width = w; c->height = h; c->depth = 1; c->array_size = 1;
}
static u32 c_size_3d(u32 w, u32 h, u64 *bytes, u32 *align)
{
    struct c3d c;
    struct vreq r;
    u32 t;

    c3d_init(&c, VC_SIZE_3D, 0, w, h);
    t = vg_sync(&c, sizeof(c), NULL, 0, NULL, &r);
    if (t == VR_LKL_SIZE) {
        memcpy(bytes, r.resp + sizeof(struct vh), 8);
        memcpy(align, r.resp + sizeof(struct vh) + 8, 4);
    }
    return t;
}
static u32 c_storage_3d(u32 res, u32 w, u32 h, const struct ment *e, u32 n)
{
    struct { struct c3d c; u32 nr, pad; } c;

    c3d_init(&c.c, VC_STORAGE_3D, res, w, h);
    c.nr = n;
    c.pad = 0;
    return vg_sync(&c, sizeof(c), e, n * (u32)sizeof(*e), NULL, NULL);
}
static u32 c_blob_pages(u32 ctx, u32 res, u32 flags, u64 blob_id, u64 size, const struct ment *e, u32 n, u32 *srv_id)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct vreq r;
    u32 t;

    mkh(&c.h, VC_BLOB, 0, 0, ctx, 0);
    c.res = res; c.mem = 2; c.flags = flags | (srv_id != NULL ? 0x80000000u : 0); c.nr = n; c.blob_id = blob_id; c.size = size;
    t = vg_sync(&c, sizeof(c), e, n * (u32)sizeof(*e), NULL, &r);
    if (t == VR_OK && srv_id != NULL)
        memcpy(srv_id, r.resp + sizeof(struct vh), 4);
    return t;
}
/* LKL_PROOFS: the ids proved since the last read (at most `max` copied); the count, or -1 when the answer is not VR_LKL_PROOFS. */
static int c_proofs(u32 *ids, u32 max)
{
    struct vh c;
    struct vreq r;
    u32 n;

    mkh(&c, VC_PROOFS, 0, 0, 0, 0);
    if (vg_sync(&c, sizeof(c), NULL, 0, NULL, &r) != VR_LKL_PROOFS)
        return -1;
    memcpy(&n, r.resp + sizeof(struct vh), 4);
    if (n > 64)
        return -1;
    memcpy(ids, r.resp + sizeof(struct vh) + 8, (n < max ? n : max) * 4u);
    return (int)n;
}
static u32 c_backing_none(u32 res)
{
    struct { struct vh h; u32 res, pad; } c;

    mkh(&c.h, VC_BACKING_NONE, 0, 0, 0, 0);
    c.res = res;
    c.pad = 0;
    return vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL);
}
static u32 c_pool(u32 type, u32 chunk, const struct ment *e, u32 n)
{
    struct { struct vh h; u32 chunk, nr; } c;

    mkh(&c.h, type, 0, 0, 0, 0);
    c.chunk = chunk;
    c.nr = n;
    return vg_sync(&c, sizeof(c), e, n * (u32)sizeof(*e), NULL, NULL);
}
/* chunk ~0: one the server has empty beyond `spare`; *given = which came back */
static u32 c_pool_take(u32 chunk, u32 spare, u32 *given)
{
    struct { struct vh h; u32 chunk, spare; } c;
    struct vreq r;
    u32 t;

    mkh(&c.h, VC_POOL_TAKE, 0, 0, 0, 0);
    c.chunk = chunk;
    c.spare = spare;
    t = vg_sync(&c, sizeof(c), NULL, 0, NULL, &r);
    if (t == VR_LKL_POOL_CHUNK)
        memcpy(given, r.resp + sizeof(struct vh), 4);
    return t;
}

static struct lkl_gpu_stats gs(void)
{
    struct lkl_gpu_stats s;

    lkl_dev_gpu_stats(&s);
    return s;
}
static int g_wait_off;
static u64 g_wait_min;
static int wf_stat64(void) { struct lkl_gpu_stats s = gs(); u64 v; memcpy(&v, (char *)&s + g_wait_off, 8); return v >= g_wait_min; }
#define WAIT_STAT(field, min, ms) (g_wait_off = (int)offsetof(struct lkl_gpu_stats, field), g_wait_min = (min), wait_for(wf_stat64, (ms)))
static int g_wait_off32;
static u32 g_wait_val32;
static int wf_stat32(void) { struct lkl_gpu_stats s = gs(); u32 v; memcpy(&v, (char *)&s + g_wait_off32, 4); return v == g_wait_val32; }
#define WAIT_STAT32(field, val, ms) (g_wait_off32 = (int)offsetof(struct lkl_gpu_stats, field), g_wait_val32 = (val), wait_for(wf_stat32, (ms)))

/* ---- the device under test ---------------------------------------------------------------------------------------------------------------------------- */
struct gcfg { u32 max_ctx; u64 region; u32 io_ms; u32 flags; int server; u32 sc_w, sc_h, sc_hz; int wl; };
static char g_dir[64];
#define T_RES_MAX 32768u                            /* GPU_RES_MAX of core/dev/dev_gpu.h */
/* Each virgl scanout device adds one short-lived kproc reader.  host_tls.c
 * keeps its released td-hash records pooled until host_fini; this covers
 * their high-water mark across the full suite, not device allocations.
 * g_dev_live, native fds, mappings and final MOCK_LIVE()==0 stay exact. */
#if defined(__SANITIZE_ADDRESS__)
#define MOCK_SLACK 1024             /* ASan keeps freed thread objects back, so new threads have new addresses and the core's address index (host_tls.c cur_slot) grows; MOCK_LIVE()==0 at the end is still exact */
#elif defined(__SANITIZE_THREAD__)
#define MOCK_SLACK 128              /* the same with the thread checker's own allocator: 40 more over the whole suite, then flat (test_leak_growth stays exact) */
#else
#define MOCK_SLACK 32
#endif
static int g_baseline_fds, g_baseline_mock;
static int g_added;

/* The GPU is a PCI function now: the command line names it (" lkl_pci=gpu") and carries no virtio_mmio.device entry for it. */
static int parse_pci(void)
{
    return strstr(lkl_dev_virtio_devs, " lkl_pci=gpu") != NULL && strstr(lkl_dev_virtio_devs, "virtio_mmio.device=") == NULL ? 0 : -1;
}

static u32 cfg_r(int where, int size)
{
    u32 v = 0xdeadbeef;
    int r = g_pops->read(g_pdev, where, size, &v);

    CHECK(r == size);
    return v;
}
static void cfg_w(int where, int size, u32 v)
{
    CHECK(g_pops->write(g_pdev, where, size, &v) == size);
}

/* __pci_read_base: write all ones, read the mask, restore.  Returns the decoded size (0 = no BAR); *flags gets the low bits. */
static u64 bar_probe(int where, int is64, u32 *flags)
{
    u32 lo = cfg_r(where, 4), hi = is64 ? cfg_r(where + 4, 4) : 0, slo, shi = 0;
    u64 mask;

    cfg_w(where, 4, 0xffffffffu);
    slo = cfg_r(where, 4);
    cfg_w(where, 4, lo);
    if (is64) {
        cfg_w(where + 4, 4, 0xffffffffu);
        shi = cfg_r(where + 4, 4);
        cfg_w(where + 4, 4, hi);
    }
    CHECK(cfg_r(where, 4) == lo && (!is64 || cfg_r(where + 4, 4) == hi));
    *flags = slo & 0xfu;
    mask = ((u64)shi << 32) | (slo & ~0xfu);
    if (!is64)
        mask |= 0xffffffff00000000ull;
    return (~mask) + 1;
}

/* What the Linux side does with the device (arch/lkl/drivers/pci.c + virtio_pci_modern_dev.c): add, identify, size the BARs, walk the vendor capabilities, take
 * the resources resource_alloc() hands out, bind the irq.  Returns 0 when the function is as the transport promises. */
static int g_probe_no_irq;                        /* test hook: probe without binding the irq (pci_ops->irq_init) */
static int pci_probe(void)
{
    u32 fl, id, cap, ttl = 48, notify_len = 0;
    u32 bar0_lo, bar2_lo;

    memset(g_cap_common, 0, sizeof(g_cap_common)); memset(g_cap_isr, 0, sizeof(g_cap_isr)); memset(g_cap_dev, 0, sizeof(g_cap_dev)); memset(g_cap_notify, 0, sizeof(g_cap_notify));
    g_shm_found = 0; g_shm_off = g_shm_len = 0; g_shm_sel = 0; g_notify_mult = 0;
    g_pops = lkl_core_host_ops.pci_ops;
    CHECK(g_pops != NULL);
    if (g_pops == NULL)
        return -1;
    g_pdev = g_pops->add("gpu", g_ram, RAM_BYTES);
    CHECK(g_pdev != NULL);
    if (g_pdev == NULL)
        return -1;
    id = cfg_r(0, 4);
    CHECK(id == 0x10501af4u);                                    /* virtio-gpu-pci: 1af4:1050 */
    CHECK(cfg_r(0x08, 4) == 0x03800001u);                        /* revision 1, class 0x0380 (display, other) */
    CHECK(cfg_r(0x2c, 4) == 0x11001af4u);                        /* subsystem 1af4:1100 */
    CHECK((cfg_r(0x0e, 1) & 0x7f) == 0 && cfg_r(0x3d, 1) == 1);  /* header type 0, INTA */
    CHECK((cfg_r(0x06, 2) & 0x10) != 0 && cfg_r(0x04, 2) == 0);  /* capability list, nothing enabled yet */
    bar0_lo = cfg_r(0x10, 4);
    bar2_lo = cfg_r(0x18, 4);
    CHECK(bar0_lo != 0 && (bar0_lo & 0xf) == 0);                 /* nonzero firmware base, 32-bit non-prefetchable memory */
    CHECK(bar2_lo != 0 && (bar2_lo & 0xf) == 0xc);               /* nonzero base, 64-bit prefetchable */
    g_bar0_size = bar_probe(0x10, 0, &fl);
    CHECK(g_bar0_size == 0x4000 && (fl & 1) == 0 && (fl & 6) == 0 && (fl & 8) == 0);
    g_bar2_size = bar_probe(0x18, 1, &fl);
    CHECK((fl & 1) == 0 && (fl & 6) == 4 && (fl & 8) == 8);
    cfg_w(0x04, 2, 0x0006);                                      /* pci_enable_device + pci_set_master */
    CHECK((cfg_r(0x04, 2) & 6) == 6);
    /* virtio_pci_find_capability */
    for (cap = cfg_r(0x34, 1) & ~3u; cap != 0 && ttl--; cap = cfg_r((int)cap + 1, 1) & ~3u) {
        u32 type, bar, off, len;

        if (cfg_r((int)cap, 1) != 0x09)
            continue;
        type = cfg_r((int)cap + 3, 1);
        bar = cfg_r((int)cap + 4, 1);
        off = cfg_r((int)cap + 8, 4);
        len = cfg_r((int)cap + 12, 4);
        CHECK(cfg_r((int)cap + 2, 1) >= 16);
        if (type == 1) { g_cap_common[0] = bar; g_cap_common[1] = off; g_cap_common[2] = len; g_cap_common[3] = 1; }
        else if (type == 2) {
            g_cap_notify[0] = bar; g_cap_notify[1] = off; g_cap_notify[2] = len; g_cap_notify[3] = 1;
            CHECK(cfg_r((int)cap + 2, 1) >= 20);
            g_notify_mult = cfg_r((int)cap + 16, 4);
            notify_len = len;
        } else if (type == 3) { g_cap_isr[0] = bar; g_cap_isr[1] = off; g_cap_isr[2] = len; g_cap_isr[3] = 1; }
        else if (type == 4) { g_cap_dev[0] = bar; g_cap_dev[1] = off; g_cap_dev[2] = len; g_cap_dev[3] = 1; }
        else if (type == 8 && cfg_r((int)cap + 5, 1) == 1) {
            CHECK(cfg_r((int)cap + 2, 1) >= 24);
            g_shm_found = 1;
            g_shm_off = off | (u64)cfg_r((int)cap + 16, 4) << 32;
            g_shm_len = len | (u64)cfg_r((int)cap + 20, 4) << 32;
            CHECK(bar == 2);
        }
    }
    CHECK(ttl != 0);
    CHECK(g_cap_common[3] && g_cap_common[0] == 0 && g_cap_common[1] == PCI_COMMON && g_cap_common[2] >= 56);
    CHECK(g_cap_isr[3] && g_cap_isr[0] == 0 && g_cap_isr[1] == PCI_ISR && g_cap_isr[2] >= 1);
    CHECK(g_cap_dev[3] && g_cap_dev[0] == 0 && g_cap_dev[1] == PCI_DEVCFG && g_cap_dev[2] == 48);
    CHECK(g_cap_notify[3] && g_cap_notify[0] == 0 && g_cap_notify[1] == PCI_NOTIFY && g_notify_mult == 4 && notify_len >= 4 * 2);
    CHECK(g_shm_found && g_shm_off == 0 && g_shm_len > 0 && g_bar2_size >= g_shm_len && (g_bar2_size & (g_bar2_size - 1)) == 0);
    {
        void *r0 = g_pops->resource_alloc(g_pdev, (unsigned long)g_bar0_size, 0);
        void *r2 = g_pops->resource_alloc(g_pdev, (unsigned long)g_bar2_size, 2);

        CHECK(r0 != NULL && lkl_dev_ioremap((long)(unsigned long)r0, 0x4000) != NULL);
        CHECK((u64)(unsigned long)r2 == LKL_GPU_REGION_BASE);
        g_bar0 = (unsigned long)r0;
        g_bar2 = (u64)(unsigned long)r2;
    }
    if (!g_probe_no_irq)
        CHECK(g_pops->irq_init(g_pdev, lkl_get_free_irq("pci")) == 0);
    return 0;
}

/* the virtio part of the bring-up (reset, negotiate, both queues, DRIVER_OK) over the BAR0 registers; repeatable */
static void drv_virtio_init(void)
{
    u32 f_lo, f_hi;

    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 1);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    f_lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    f_hi = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, f_lo);
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, f_hi);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) != 0);
    vq_setup(0);
    vq_setup(1);
    mmio_w(R_STATUS, 15);
}

static void drv_init(void)
{
    CHECK(pci_probe() == 0);
    drv_virtio_init();
}

/* Bring the device up: the server is started first when cfg->server.  Returns the lkl_dev_gpu_add result; the driver is initialised when it is 0. */
static int gpu_up(const struct gcfg *gc)
{
    struct lkl_gpu_cfg cfg;
    int err, id = -1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.flags = gc->flags;
    cfg.dirfd = g_dirfd;
    cfg.max_contexts = gc->max_ctx;
    cfg.region_bytes = gc->region;
    cfg.io_timeout_ms = gc->io_ms;
    cfg.scanout_w = gc->sc_w;
    cfg.scanout_h = gc->sc_h;
    cfg.scanout_hz = gc->sc_hz;
    if (gc->wl) {
        cfg.wl_dirfd = g_dirfd;
        snprintf(cfg.wl_name, sizeof(cfg.wl_name), "wl.sock");
    }
    snprintf(cfg.socket_name, sizeof(cfg.socket_name), "vtest.sock");
    g_ram_off = 0;
    g_scratch = ram_alloc(SCRATCH_BYTES, 4096);
    g_scratch_off = 0;
    srv_free_log();
    if (gc->server && !S.running)
        CHECK(srv_start(g_dir) == 0);
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    err = lkl_dev_gpu_add(&cfg, &id);
    g_added = err == 0;
    if (err == 0 && cfg.region_bytes != 0)
        lkl_win_budget_raise(cfg.region_bytes);         /* what BOOT (core/entry/boot.c) does after lkl_dev_gpu_add */
    if (err == 0) {
        CHECK(id == 0 && parse_pci() == 0);
        drv_init();
        if ((gc->flags & LKL_GPU_F_VIRGL) != 0 && gc->server && c_set_limits(1ull << 30, 1ull << 30) != VR_OK)
            err = -1;                                   /* the guest's probe (docs/PS5_GPU_GUEST_MEMORY.md, boot ordering): virgl exists only after SET_LIMITS, whose capset fetch runs the virgl gate */
    }
    return err;
}

static void gpu_down(void)
{
    lkl_dev_fini();
    g_added = 0;
    memset(g_vq, 0, sizeof(g_vq));
}

static int g_leak_checks;

/* exact accounting of everything the dev layer allocates through the host operations table (dev_alloc, queue mutexes): all of it must be freed after every stop */
static void *(*real_mem_alloc)(unsigned long);
static void (*real_mem_free)(void *);
static struct lkl_mutex *(*real_mutex_alloc)(int);
static void (*real_mutex_free)(struct lkl_mutex *);
static long g_dev_live;
static unsigned long g_dev_alloc_max;            /* the largest single allocation of the dev layer since the test last cleared it */
static int g_fail_wl_tx_alloc;
static void *w_mem_alloc(unsigned long n)
{
    void *p;
    unsigned long m = __atomic_load_n(&g_dev_alloc_max, __ATOMIC_RELAXED);

    while (n > m && !__atomic_compare_exchange_n(&g_dev_alloc_max, &m, n, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;

    if (n == 4096u + 3u * sizeof(u32) + sizeof(int) &&
        __atomic_exchange_n(&g_fail_wl_tx_alloc, 0, __ATOMIC_SEQ_CST))
        return NULL;
    p = real_mem_alloc(n);
    if (p != NULL)
        __atomic_add_fetch(&g_dev_live, 1, __ATOMIC_SEQ_CST);
    return p;
}
static void w_mem_free(void *p)
{
    if (p != NULL)
        __atomic_sub_fetch(&g_dev_live, 1, __ATOMIC_SEQ_CST);
    real_mem_free(p);
}
static struct lkl_mutex *w_mutex_alloc(int r)
{
    struct lkl_mutex *m = real_mutex_alloc(r);

    if (m != NULL)
        __atomic_add_fetch(&g_dev_live, 1, __ATOMIC_SEQ_CST);
    return m;
}
static void w_mutex_free(struct lkl_mutex *m)
{
    if (m != NULL)
        __atomic_sub_fetch(&g_dev_live, 1, __ATOMIC_SEQ_CST);
    real_mutex_free(m);
}
/* After everything is down: no descriptor, mapping, file reference, window slot, mbuf or allocation outlives the test. */
static void check_baseline(const char *what)
{
    struct lkl_win_stats ws;
    int fds;

    (void)what;
    CHECK(__atomic_load_n(&gpu_job_leaks, __ATOMIC_SEQ_CST) == 0);          /* no request was ever recycled uncompleted */
    CHECK(__atomic_load_n(&lkl_host_gpu_guest_bytes, __ATOMIC_SEQ_CST) == 0);   /* the device teardown got the server's proof for every guest page it was given */
    __atomic_store_n(&lkl_host_gpu_guest_bytes, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_job_leaks, 0, __ATOMIC_SEQ_CST);
    srv_stop();
    srv_kill_all();
    srv_release_keepalive();
    lkl_win_stats_get(&ws);
    CHECK(ws.slots_live == 0 && ws.bytes_live == 0);
    CHECK(__atomic_load_n(&shm_maps_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(__atomic_load_n(&files_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(__atomic_load_n(&mbufs_live, __ATOMIC_SEQ_CST) == 0);
    CHECK(kq_regs_live() == 0);
    sleep_ms(10);
    fds = fd_count();
    if (fds != g_baseline_fds)
        fprintf(stderr, "fd leak in %s: %d -> %d\n", what, g_baseline_fds, fds);
    CHECK(fds == g_baseline_fds);
    /* the host layer pools its per-thread records: a few more than at the baseline are fine, growth per cycle is a leak (test_leak_growth is exact) */
    if (MOCK_LIVE() > g_baseline_mock + MOCK_SLACK)
        fprintf(stderr, "allocation leak in %s: %d -> %ld\n", what, g_baseline_mock, MOCK_LIVE());
    CHECK(MOCK_LIVE() <= g_baseline_mock + MOCK_SLACK);
    if (__atomic_load_n(&g_dev_live, __ATOMIC_SEQ_CST) != 0)
        fprintf(stderr, "dev allocation leak in %s: %ld\n", what, __atomic_load_n(&g_dev_live, __ATOMIC_SEQ_CST));
    CHECK(__atomic_load_n(&g_dev_live, __ATOMIC_SEQ_CST) == 0);
    g_leak_checks++;
}

/* END_OF_PART_3 */
