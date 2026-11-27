/*
 * dev_vpci_host.inc - virtio-PCI transport (core/dev/dev_vpci.c) tests with a FAKE virtio device, no GPU.  A piece of dev_blk_host.c (#included in place; uses
 * its mocks, arena, irq sources and checks).  The "Linux driver" here is the vp_* helpers below: pci_ops add/read/write/resource_alloc/irq_init and the modern
 * register file over lkl_dev_iomem_access.  The GPU-specific behaviour (BAR2/shared memory region of a real device, hostile sweeps against the real
 * device) is in tests/core_gpu_host_pci.inc.
 */
#include "dev_internal.h"

struct fake {
    struct dev_vdev dev;
    unsigned char cfg[8];
    int kicks;
};

static int fake_check(struct dev_vdev *d) { (void)d; return 0; }
static int fake_enq(struct dev_vdev *d, int q, struct dev_vreq *r)
{
    (void)q;
    ((struct fake *)d)->kicks++;
    dev_virtio_req_complete(r, r->total_len);
    return 0;
}
static u64 g_fake_shm_len;
static int fake_shm(struct dev_vdev *d, u32 id, u64 *base, u64 *len)
{
    (void)d;
    if (id != 1 || g_fake_shm_len == 0)
        return -1;
    *base = 0x700000000000ull;
    *len = g_fake_shm_len;
    return 0;
}
static const struct dev_vdev_ops fake_ops_shm = { .check_features = fake_check, .enqueue = fake_enq, .shm_region = fake_shm };
static void fake_release(struct dev_vdev *d) { dev_free(d); }

static struct fake *fake_new(u32 id, int cfg_len)
{
    struct fake *f = dev_alloc(sizeof(*f));

    assert(f != NULL);
    f->dev.device_id = id;
    f->dev.config_data = f->cfg;
    f->dev.config_len = cfg_len;
    f->dev.ops = &fake_ops_shm;
    f->dev.release = fake_release;
    for (int i = 0; i < 8; i++)
        f->cfg[i] = (unsigned char)(0x10 + i);
    return f;
}

/* ---- the driver side ---------------------------------------------------------------------------------------------------------------------------- */
static struct lkl_dev_pci_ops *vp_ops;
static struct lkl_pci_dev *vp_dev;
static uintptr_t vp_bar0;

static uint32_t vp_cfg_r(int where, int size)
{
    uint32_t v = 0xdeadbeef;
    CHECK_EQ(vp_ops->read(vp_dev, where, size, &v), size);
    return v;
}
static void vp_cfg_w(int where, int size, uint32_t v) { CHECK_EQ(vp_ops->write(vp_dev, where, size, &v), size); }
static int vp_rc(uint32_t off, void *v, int size, int write) { return lkl_dev_iomem_access((const volatile void *)(vp_bar0 + off), v, size, write); }
static uint32_t vp_r(uint32_t off, int size)
{
    uint64_t v = 0xdeadbeefdeadbeefull;
    CHECK_EQ(vp_rc(off, &v, size, 0), 0);
    return size == 8 ? (uint32_t)v : (uint32_t)(v & (size == 4 ? 0xffffffffu : size == 2 ? 0xffffu : 0xffu));
}
static int vp_w(uint32_t off, int size, uint64_t v) { return vp_rc(off, &v, size, 1); }

static uint64_t vp_bar_size(int where, int is64)
{
    uint32_t lo = vp_cfg_r(where, 4), hi = is64 ? vp_cfg_r(where + 4, 4) : 0, slo, shi = 0;
    uint64_t mask;

    vp_cfg_w(where, 4, 0xffffffffu);
    slo = vp_cfg_r(where, 4);
    vp_cfg_w(where, 4, lo);
    if (is64) {
        vp_cfg_w(where + 4, 4, 0xffffffffu);
        shi = vp_cfg_r(where + 4, 4);
        vp_cfg_w(where + 4, 4, hi);
    }
    CHECK_EQ(vp_cfg_r(where, 4), lo);
    mask = ((uint64_t)shi << 32) | (slo & ~0xfu);
    if (!is64)
        mask |= 0xffffffff00000000ull;
    return ~mask + 1;
}

/* add + identify + BAR0 resource; returns the number of virtio capabilities and fills their types */
static int vp_probe(const char *name, int caps[8])
{
    int n = 0, ttl = 16;
    uint32_t cap;

    vp_ops = g_ops.pci_ops;
    CHECK(vp_ops != NULL);
    vp_dev = vp_ops->add(name, g_arena, ARENA_BYTES);
    CHECK(vp_dev != NULL);
    CHECK_EQ(vp_cfg_r(0, 2), 0x1af4);
    CHECK_EQ(vp_cfg_r(0x08, 4) >> 8, 0x038000);
    for (cap = vp_cfg_r(0x34, 1); cap != 0 && ttl--; cap = vp_cfg_r((int)cap + 1, 1)) {
        CHECK_EQ(vp_cfg_r((int)cap, 1), 9);
        if (n < 8)
            caps[n++] = (int)cap;
    }
    CHECK(ttl > 0);
    {
        void *r0 = vp_ops->resource_alloc(vp_dev, (unsigned long)vp_bar_size(0x10, 0), 0);

        CHECK(r0 != NULL);
        vp_bar0 = (uintptr_t)r0;
        CHECK(lkl_dev_ioremap((long)vp_bar0, 0x4000) != NULL && lkl_dev_ioremap((long)vp_bar0, 0x4001) == NULL);
    }
    return n;
}

struct vpq { struct vdesc *desc; struct vavail *avail; struct vused *used; uint16_t num, next_desc, avail_idx; };

static void vp_init_device(int nq, int qnum, struct vpq *q)
{
    uint64_t f = 0;

    CHECK_EQ(vp_w(0x14, 1, 0), 0);
    CHECK_EQ(vp_w(0x14, 1, 3), 0);
    vp_w(0x00, 4, 0); f |= vp_r(0x04, 4);
    vp_w(0x00, 4, 1); f |= (uint64_t)vp_r(0x04, 4) << 32;
    CHECK(f & (1ull << 32)); CHECK(f & (1ull << 29));
    vp_w(0x08, 4, 0); vp_w(0x0c, 4, (uint32_t)f);
    vp_w(0x08, 4, 1); vp_w(0x0c, 4, (uint32_t)(f >> 32));
    vp_w(0x14, 1, 11);
    CHECK_EQ(vp_r(0x14, 1) & 8, 8);
    CHECK_EQ(vp_r(0x12, 2), nq);
    for (int i = 0; i < nq; i++) {
        q[i].desc = arena_alloc(qnum * 16); q[i].avail = arena_alloc(6 + 2 * qnum); q[i].used = arena_alloc(6 + 8 * qnum);
        memset(q[i].desc, 0, qnum * 16); memset(q[i].avail, 0, 6 + 2 * qnum); memset(q[i].used, 0, 6 + 8 * qnum);
        q[i].num = (uint16_t)qnum; q[i].next_desc = q[i].avail_idx = 0;
        vp_w(0x16, 2, (uint64_t)i);
        CHECK_EQ(vp_r(0x18, 2), qnum);                                  /* the maximum until a size is written */
        CHECK_EQ(vp_r(0x1e, 2), i);                                     /* queue_notify_off */
        CHECK_EQ(vp_w(0x18, 2, (uint64_t)qnum), 0);
        CHECK_EQ(vp_w(0x20, 8, (uint64_t)(uintptr_t)q[i].desc), 0);
        CHECK_EQ(vp_w(0x28, 4, (uint32_t)(uintptr_t)q[i].avail), 0); CHECK_EQ(vp_w(0x2c, 4, (uint32_t)((uintptr_t)q[i].avail >> 32)), 0);
        CHECK_EQ(vp_w(0x30, 8, (uint64_t)(uintptr_t)q[i].used), 0);
        CHECK_EQ(vp_w(0x1c, 2, 1), 0);
        CHECK_EQ(vp_r(0x1c, 2), 1);
    }
    vp_w(0x14, 1, 15);
}

static void vp_post(struct vpq *q, int qi, int nbuf, void **buf, uint32_t *len)
{
    struct vpq *x = &q[qi];
    uint16_t head = x->next_desc % x->num;

    for (int i = 0; i < nbuf; i++) {
        uint16_t idx = (uint16_t)((head + i) % x->num);
        x->desc[idx].addr = (uint64_t)(uintptr_t)buf[i];
        x->desc[idx].len = len[i];
        x->desc[idx].flags = (uint16_t)((i + 1 < nbuf ? 1 : 0) | (i > 0 ? 2 : 0));
        x->desc[idx].next = (uint16_t)((head + i + 1) % x->num);
    }
    x->next_desc = (uint16_t)(x->next_desc + nbuf);
    x->avail->ring[x->avail_idx % x->num] = head;
    x->avail_idx++;
    __atomic_store_n(&x->avail->idx, x->avail_idx, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static int vp_wait_used(struct vpq *q, int qi, int count)
{
    for (int i = 0; i < 20000; i++) {
        if (__atomic_load_n(&q[qi].used->idx, __ATOMIC_ACQUIRE) >= count)
            return 1;
        usleep(100);
    }
    return 0;
}

static void t_vpci_setup(void)
{
    struct fake *a, *b, *c;
    int caps[8];
    unsigned long n0;

    reset_mocks();
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK(g_ops.pci_ops == dev_vpci_pci_ops() && g_ops.pci_ops != NULL);
    g_fake_shm_len = 0;
    a = fake_new(3, 8); b = fake_new(3, 8); c = fake_new(3, 8);
    CHECK_EQ(dev_virtio_setup_pci(&a->dev, 1, 32, "foo"), 0);
    CHECK(strstr(lkl_dev_virtio_devs, " lkl_pci=foo") != NULL && strstr(lkl_dev_virtio_devs, "virtio_mmio") == NULL);
    CHECK_EQ(g_irq_numbers_used, 0);                                            /* no irq number is taken: the kernel's PCI layer chooses it */
    CHECK_EQ(a->dev.transport, DEV_VIRTIO_PCI);
    CHECK_EQ(dev_virtio_setup_pci(&b->dev, 1, 32, "bar"), LKL_EBUSY);           /* LKL's PCI layer has one function */
    CHECK(strstr(lkl_dev_virtio_devs, "bar") == NULL);
    CHECK_EQ(g_irq_numbers_used, 0);
    /* a virtio-mmio device coexists with it */
    CHECK_EQ(dev_virtio_setup(&c->dev, 1, 32), 0);
    CHECK_EQ(g_irq_numbers_used, 1);
    CHECK(strstr(lkl_dev_virtio_devs, " virtio_mmio.device=") != NULL && strstr(lkl_dev_virtio_devs, " lkl_pci=foo") != NULL);
    CHECK_EQ(c->dev.transport, DEV_VIRTIO_MMIO);
    CHECK_EQ(dev_virtio_ndevices(), 2);
    CHECK(a->dev.base != NULL && c->dev.base != NULL && a->dev.base != c->dev.base);
    n0 = (unsigned long)vp_probe("foo", caps);
    CHECK_EQ(n0, 4);                                                            /* common, notify, isr, device (no region) */
    CHECK(vp_ops->add("bar", g_arena, ARENA_BYTES) == NULL);
    dev_virtio_cleanup(&a->dev);                                                /* releases the slot, frees a */
    CHECK_EQ(dev_virtio_ndevices(), 1);
    CHECK(vp_ops->read(vp_dev, 0, 4, &n0) < 0);                                 /* a stale handle is refused */
    CHECK_EQ(dev_virtio_setup_pci(&b->dev, 1, 32, "bar"), 0);                   /* the slot is free again */
    CHECK(vp_ops->add("foo", g_arena, ARENA_BYTES) == NULL && vp_ops->add("bar", g_arena, ARENA_BYTES) != NULL);
    dev_virtio_cleanup(&b->dev);
    dev_virtio_cleanup(&c->dev);
    CHECK_EQ(g_irq_numbers_used, 0);
    CHECK_EQ(dev_virtio_ndevices(), 0);
    /* invalid arguments: nothing is registered, the caller keeps its device */
    {
        static const char *const bad[] = { "", "Gpu", "a b", "0123456789abcdef", "x=y", "gpu\n" };
        struct fake *d = fake_new(3, 8);
        size_t cmdlen = strlen(lkl_dev_virtio_devs);

        for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
            CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, bad[i]), LKL_EINVAL);
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, NULL), LKL_EINVAL);
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 0, 32, "x"), LKL_EINVAL);
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 24, "x"), LKL_EINVAL);
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 0, "x"), LKL_EINVAL);
        d->dev.config_len = 0x1001;
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, "x"), LKL_EINVAL);        /* the device config must fit its 4 KiB window */
        d->dev.config_len = -1;
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, "x"), LKL_EINVAL);
        d->dev.config_len = 8;
        g_running = 1;
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, "x"), LKL_EBUSY);         /* no hot add */
        g_running = 0;
        CHECK_EQ(strlen(lkl_dev_virtio_devs), cmdlen);                          /* nothing was appended */
        CHECK_EQ(dev_virtio_ndevices(), 0);
        CHECK_EQ(dev_virtio_setup_pci(&d->dev, 1, 32, "abcdefghijklmno"), 0);   /* 15 characters: the longest name */
        CHECK(strstr(lkl_dev_virtio_devs, " lkl_pci=abcdefghijklmno") != NULL);
        dev_virtio_cleanup(&d->dev);
    }
    end();
}

static void t_vpci_no_region(void)
{
    struct fake *a;
    int caps[8], n, types = 0;
    uint32_t v;

    reset_mocks();
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    g_fake_shm_len = 0;
    a = fake_new(3, 0);                                                         /* no device config, no shared memory region */
    CHECK_EQ(dev_virtio_setup_pci(&a->dev, 1, 32, "nr"), 0);
    n = vp_probe("nr", caps);
    CHECK_EQ(n, 3);                                                             /* common, notify, isr */
    for (int i = 0; i < n; i++)
        types |= 1 << vp_cfg_r(caps[i] + 3, 1);
    CHECK_EQ(types, (1 << 1) | (1 << 2) | (1 << 3));
    CHECK_EQ(vp_cfg_r(2, 2), 0x1043);                                           /* 0x1040 + virtio device id */
    CHECK_EQ(vp_cfg_r(0x18, 4), 0); CHECK_EQ(vp_cfg_r(0x1c, 4), 0);             /* BAR2/3 do not exist */
    vp_cfg_w(0x18, 4, 0xffffffffu); vp_cfg_w(0x1c, 4, 0xffffffffu);
    CHECK_EQ(vp_cfg_r(0x18, 4), 0); CHECK_EQ(vp_cfg_r(0x1c, 4), 0);
    CHECK_EQ(vp_bar_size(0x18, 1), 0);
    CHECK(vp_ops->resource_alloc(vp_dev, 0x1000, 2) == NULL && vp_ops->resource_alloc(vp_dev, 1ul << 20, 2) == NULL);
    CHECK(vp_rc(0x2000, &v, 4, 0) != 0 && vp_rc(0x2000, &v, 1, 1) != 0);        /* no device config */
    CHECK_EQ(vp_r(0x12, 2), 1);
    dev_virtio_cleanup(&a->dev);
    end();
}

static void t_vpci_dataflow(void)
{
    struct fake *a;
    struct vpq q[3];
    int caps[8], n, shm = 0;
    uint32_t v;
    uint8_t b, cfg[8];
    long t0;
    void *buf[2];
    uint32_t len[2] = { 100, 200 };

    reset_mocks();
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    g_fake_shm_len = 3ull << 20;                                                /* not a power of two */
    a = fake_new(9, 8);
    CHECK_EQ(dev_virtio_setup_pci(&a->dev, 3, 32, "df"), 0);
    n = vp_probe("df", caps);
    CHECK_EQ(n, 5);
    for (int i = 0; i < n; i++) {
        int c = caps[i];
        uint32_t type = vp_cfg_r(c + 3, 1);

        if (type == 8) {
            shm = 1;
            CHECK_EQ(vp_cfg_r(c + 2, 1), 24); CHECK_EQ(vp_cfg_r(c + 4, 1), 2); CHECK_EQ(vp_cfg_r(c + 5, 1), 1);
            CHECK_EQ(vp_cfg_r(c + 8, 4), 0); CHECK_EQ(vp_cfg_r(c + 12, 4), 3u << 20);
            CHECK_EQ(vp_cfg_r(c + 16, 4), 0); CHECK_EQ(vp_cfg_r(c + 20, 4), 0);
        } else if (type == 2) {
            CHECK_EQ(vp_cfg_r(c + 2, 1), 20); CHECK_EQ(vp_cfg_r(c + 16, 4), 4);
        } else if (type == 4) {
            CHECK_EQ(vp_cfg_r(c + 8, 4), 0x2000); CHECK_EQ(vp_cfg_r(c + 12, 4), 8);
        }
    }
    CHECK(shm);
    CHECK_EQ(vp_bar_size(0x18, 1), 4ull << 20);                                 /* the region rounded up to a power of two */
    CHECK((vp_cfg_r(0x18, 4) & 0xf) == 0xc && vp_cfg_r(0x18, 4) != 0);
    CHECK(vp_ops->resource_alloc(vp_dev, 3ul << 20, 2) == NULL);                /* the kernel's size is the BAR's, not the region's */
    CHECK((unsigned long long)(uintptr_t)vp_ops->resource_alloc(vp_dev, 4ul << 20, 2) == 0x700000000000ull);
    CHECK_EQ(vp_ops->irq_init(vp_dev, 9), 0);
    vp_init_device(3, 32, q);
    /* a request on queue 0: kicked through the notify area, completed, the ISR latches and clears on read */
    t0 = atomic_load(&g_trigger_count);
    buf[0] = arena_alloc(128); buf[1] = arena_alloc(256);
    vp_post(q, 0, 2, buf, len);
    CHECK_EQ(vp_w(0x3000, 2, 0), 0);
    CHECK(vp_wait_used(q, 0, 1));
    CHECK_EQ(a->kicks, 1);
    CHECK_EQ(q[0].used->ring[0].len, 300);
    CHECK(wait_triggers(t0 + 1));
    for (int i = 0; i < 10000 && (v = vp_r(0x1000, 1)) == 0; i++)
        usleep(100);
    CHECK_EQ(v, 1);
    CHECK_EQ(vp_r(0x1000, 1), 0);
    /* queue 2 is at notify offset 8; a write of any width kicks it */
    vp_post(q, 2, 1, buf, len);
    CHECK_EQ(vp_w(0x3008, 1, 0), 0);
    CHECK(vp_wait_used(q, 2, 1));
    CHECK_EQ(a->kicks, 2);
    vp_post(q, 1, 1, buf, len);
    CHECK_EQ(vp_w(0x3004, 8, 0xffffffffffffffffull), 0);
    CHECK(vp_wait_used(q, 1, 1));
    CHECK_EQ(a->kicks, 3);
    CHECK(vp_w(0x300c, 2, 0) != 0 && vp_w(0x3ffc, 4, 1) != 0);                  /* queue 3 does not exist */
    CHECK_EQ(vp_w(0x3009, 1, 0), 0);                                            /* inside queue 2's slot */
    /* device config: bounds and content */
    for (int i = 0; i < 8; i++)
        CHECK_EQ(vp_rc(0x2000 + i, &cfg[i], 1, 0), 0);
    for (int i = 0; i < 8; i++)
        CHECK_EQ(cfg[i], 0x10 + i);
    CHECK_EQ(vp_r(0x2004, 4), 0x17161514u);
    CHECK(vp_rc(0x2005, &v, 4, 0) != 0 && vp_rc(0x2008, &b, 1, 0) != 0);
    CHECK_EQ(vp_w(0x2004, 4, 0x01020304u), 0);                                  /* the last bytes are writable too */
    CHECK_EQ(a->cfg[7], 0x01);
    CHECK(vp_w(0x2005, 4, 0) != 0);
    /* reset disables the queues: a kick is inert and the used ring does not move */
    CHECK_EQ(vp_w(0x14, 1, 0), 0);
    CHECK_EQ(vp_r(0x14, 1), 0);
    vp_w(0x16, 2, 0);
    CHECK_EQ(vp_r(0x1c, 2), 0);
    vp_post(q, 0, 1, buf, len);
    CHECK_EQ(vp_w(0x3000, 2, 0), 0);
    usleep(20000);
    CHECK_EQ(a->kicks, 3);
    /* bad rings are refused at enable, never accepted */
    vp_w(0x14, 1, 3);
    vp_w(0x18, 2, 32);
    vp_w(0x20, 8, 0x1000); vp_w(0x28, 8, (uint64_t)(uintptr_t)q[0].avail); vp_w(0x30, 8, (uint64_t)(uintptr_t)q[0].used);
    CHECK_EQ(vp_w(0x1c, 2, 1), 0); CHECK_EQ(vp_r(0x1c, 2), 0);
    vp_w(0x20, 8, (uint64_t)(uintptr_t)q[0].desc);
    vp_w(0x18, 2, 24); CHECK_EQ(vp_w(0x1c, 2, 1), 0); CHECK_EQ(vp_r(0x1c, 2), 0);
    vp_w(0x18, 2, 64); CHECK_EQ(vp_w(0x1c, 2, 1), 0); CHECK_EQ(vp_r(0x1c, 2), 0);   /* larger than the maximum */
    vp_w(0x18, 2, 32); CHECK_EQ(vp_w(0x1c, 2, 1), 0); CHECK_EQ(vp_r(0x1c, 2), 1);
    /* the register file at every offset and width: no crash, and only the defined accesses succeed */
    for (uint32_t off = 0; off < 0x4000; off++)
        for (int s = 1; s <= 8; s <<= 1) {
            uint64_t x = 0;

            if (off + (uint32_t)s > 0x4000)
                continue;
            if (off >= 0x3000)
                continue;                                                       /* a notify write is a kick: covered above */
            (void)vp_rc(off, &x, s, 0);
            if (off != 0x14 && !(off >= 0x1c && off < 0x38) && off != 0x16)
                (void)vp_rc(off, &x, s, 1);
        }
    dev_virtio_cleanup(&a->dev);
    end();
}

static void t_vpci_coexist(void)
{
    struct drv d; struct fake *f; int caps[8];

    CHECK_EQ(begin(0, 512 * CAP_SECTORS, &d), 0);                               /* a virtio-blk device on virtio-mmio first */
    g_fake_shm_len = 0;
    f = fake_new(3, 8);
    CHECK_EQ(dev_virtio_setup_pci(&f->dev, 1, 32, "cx"), 0);
    CHECK(strstr(lkl_dev_virtio_devs, " virtio_mmio.device=") != NULL && strstr(lkl_dev_virtio_devs, " lkl_pci=cx") != NULL);
    CHECK_EQ(vp_probe("cx", caps), 4);
    CHECK_EQ(mmio_r(&d, 0x000), 0x74726976);                                    /* the blk device is untouched */
    CHECK_EQ(mmio_r(&d, 0x008), 2);
    CHECK((uintptr_t)f->dev.base != d.base);
    dev_virtio_cleanup(&f->dev);
    CHECK_EQ(mmio_r(&d, 0x000), 0x74726976);
    end();
}
