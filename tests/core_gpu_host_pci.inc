/* core_gpu_host_pci.inc - tests of the virtio-PCI transport (core/dev/dev_vpci.c) as the GPU uses it.  A piece of tests/core_gpu_host.c (#included in place;
 * not compiled on its own).  The "Linux driver" is pci_probe()/drv_virtio_init() of core_gpu_host_driver.inc: pci_ops add/read/write/resource_alloc/irq_init
 * and modern virtio register access over lkl_dev_iomem_access() on BAR0. */

#define NATIVE_END 0x38u

static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* one DISPLAY_INFO request: the device answers it (whatever the answer is, a response type comes back) */
static u32 pci_request(void)
{
    struct vh h;

    mkh(&h, VC_DISPLAY_INFO, 0, 0, 0, 0);
    return vg_sync(&h, sizeof(h), NULL, 0, NULL, NULL);
}

static int g_isr_seen;
static int wf_isr(void)
{
    u8 v = 0;

    if (bar_rc(PCI_ISR, &v, 1, 0) != 0)
        return 0;
    g_isr_seen = v;
    return v != 0;
}

/* The device latches the ISR bit BEFORE it triggers the irq: a test that saw the bit must still wait for the trigger counter (the immediate read raced under TSAN's slowdown, ~1 % of runs). */
static long g_irq_base;
static int wf_irq_triggered(void)
{
    return __atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED) > g_irq_base;
}

static void test_pci_config(void)
{
    u8 img[256], img2[256];
    u32 v = 0, i, iter, seed = 12345;
    static const int sizes_bad[] = { 0, 3, 5, 8, 16, -1 };
    struct lkl_pci_dev *bogus = (struct lkl_pci_dev *)(void *)0x1230;
    u32 where;
    int caps[8], ncaps = 0, cap, pos_end[8];

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(g_pops == lkl_core_host_ops.pci_ops && g_pops->msi_init == NULL && g_pops->msi_teardown == NULL);
    for (i = 0; i < 256; i++)
        img[i] = (u8)cfg_r((int)i, 1);
    for (i = 0; i + 4 <= 256; i++)
        CHECK(cfg_r((int)i, 4) == le32(img + i));                                   /* every (unaligned too) dword read agrees with the bytes */
    for (i = 0; i + 2 <= 256; i += 2)
        CHECK(cfg_r((int)i, 2) == ((u32)img[i] | (u32)img[i + 1] << 8));
    /* beyond the modelled space: all ones, never an error; widths other than 1/2/4 are refused */
    CHECK(g_pops->read(g_pdev, 256, 4, &v) == 4 && v == 0xffffffffu);
    CHECK(g_pops->read(g_pdev, 4000, 1, &v) == 1 && v == 0xffu);
    CHECK(g_pops->read(g_pdev, 254, 4, &v) == 4 && (v >> 16) == 0xffffu && (v & 0xffffu) == ((u32)img[254] | (u32)img[255] << 8));
    for (i = 0; i < sizeof(sizes_bad) / sizeof(sizes_bad[0]); i++) {
        CHECK(g_pops->read(g_pdev, 0, sizes_bad[i], &v) < 0);
        CHECK(g_pops->write(g_pdev, 0x0c, sizes_bad[i], &v) < 0);
    }
    CHECK(g_pops->read(g_pdev, -4, 4, &v) < 0 && g_pops->write(g_pdev, -1, 1, &v) < 0);
    CHECK(g_pops->write(g_pdev, 300, 4, &v) == 4 && g_pops->write(g_pdev, 1 << 30, 1, &v) == 1);      /* beyond the space: ignored */
    CHECK(g_pops->read(g_pdev, 0, 4, NULL) < 0 && g_pops->write(g_pdev, 0, 4, NULL) < 0);
    /* identity: 1af4:1050, revision 1, class 0x038000 */
    CHECK(le32(img + 0) == 0x10501af4u && le32(img + 8) == 0x03800001u && le32(img + 0x2c) == 0x11001af4u);
    CHECK(img[0x34] == 0x40 && img[0x3d] == 1 && img[0x0e] == 0 && (img[0x06] & 0x10) != 0);
    /* read-only registers keep their value whatever is written */
    for (where = 0; where < 256; where += 4) {
        static const u32 writable[] = { 0x04, 0x0c, 0x10, 0x18, 0x1c, 0x3c };
        int w = 0;

        for (i = 0; i < sizeof(writable) / sizeof(writable[0]); i++)
            w |= writable[i] == where;
        if (!w) {
            u32 x = 0xffffffffu;

            CHECK(g_pops->write(g_pdev, (int)where, 4, &x) == 4);
        }
    }
    for (i = 0; i < 256; i++)
        img2[i] = (u8)cfg_r((int)i, 1);
    CHECK(memcmp(img, img2, 256) == 0);
    /* command: memory space, bus master (and INTx disable) stick, the rest does not; the status half is read-only */
    cfg_w(0x04, 2, 0xffff);
    CHECK(cfg_r(0x04, 2) == 0x0406u);
    cfg_w(0x04, 4, 0xffff0000u);                                                     /* writes the (zero) command half and the read-only status half */
    CHECK(cfg_r(0x04, 2) == 0 && cfg_r(0x06, 2) == 0x0010u);
    cfg_w(0x04, 2, 0xffff);
    cfg_w(0x04, 1, 0x00);
    CHECK(cfg_r(0x04, 2) == 0x0400u);
    cfg_w(0x04, 2, 0x0002);
    CHECK(cfg_r(0x04, 2) == 0x0002u);
    cfg_w(0x04, 2, 0);
    /* cache line size and interrupt line are writable bytes; the pin is not */
    cfg_w(0x0c, 1, 0x5a);
    CHECK(cfg_r(0x0c, 1) == 0x5au && cfg_r(0x0e, 1) == 0);
    cfg_w(0x3c, 1, 0xa7);
    CHECK(cfg_r(0x3c, 1) == 0xa7u && cfg_r(0x3d, 1) == 1);
    cfg_w(0x3d, 1, 0xff);
    CHECK(cfg_r(0x3d, 1) == 1);
    cfg_w(0x0c, 1, 0);
    cfg_w(0x3c, 1, 0);
    /* BAR sizing: the protocol decodes the sizes, restores the bases; unimplemented BARs and the ROM stay zero */
    {
        u32 fl;

        CHECK(bar_probe(0x10, 0, &fl) == 0x4000);
        CHECK(bar_probe(0x18, 1, &fl) == g_bar2_size && g_bar2_size == (1ull << 30));
        CHECK(bar_probe(0x18, 1, &fl) == g_bar2_size);                               /* repeatable */
        for (i = 0x14; i <= 0x30; i += 4) {                                          /* BAR1, BAR4, BAR5, the expansion ROM */
            u32 x = 0xffffffffu;

            if (i == 0x14 || i == 0x20 || i == 0x24 || i == 0x30)
                CHECK(g_pops->write(g_pdev, (int)i, 4, &x) == 4);
        }
        CHECK(cfg_r(0x14, 4) == 0 && cfg_r(0x20, 4) == 0 && cfg_r(0x24, 4) == 0 && cfg_r(0x30, 4) == 0);
    }
    /* a storm of BAR writes (any width, any offset inside the BAR registers) only ever changes the BAR registers, and they keep their flag/size shape */
    for (iter = 0; iter < 4000; iter++) {
        int size = 1 << (int)(seed % 3);
        u32 val;

        seed = seed * 1103515245u + 12345u;
        val = seed ^ (seed << 13);
        seed = seed * 1103515245u + 12345u;
        where = 0x10 + (seed >> 8) % 0x18;
        if (where + (u32)size > 0x28)
            where = 0x28 - (u32)size;
        CHECK(g_pops->write(g_pdev, (int)where, size, &val) == size);
        if ((iter & 63) == 0) {
            u32 b0 = cfg_r(0x10, 4), b2 = cfg_r(0x18, 4);

            CHECK((b0 & 0x3fffu) == 0 && (b2 & 0xfu) == 0xc && (b2 & 0x0fffffffu) == 0xc);          /* BAR2 is 256 MiB aligned */
            CHECK(cfg_r(0x14, 4) == 0 && cfg_r(0x20, 4) == 0 && cfg_r(0x24, 4) == 0);
        }
    }
    for (i = 0; i < 256; i++)
        img2[i] = (u8)cfg_r((int)i, 1);
    for (i = 0; i < 256; i++)
        if ((i < 0x10 || i >= 0x28) && i != 4)                                       /* (the probe had enabled memory space + bus master: byte 4) */
            CHECK(img[i] == img2[i]);
    /* the capability chain: aligned, in range, acyclic, non overlapping, each one a vendor capability of a known type */
    for (cap = img[0x34]; cap != 0; cap = img[cap + 1]) {
        CHECK(ncaps < 8 && cap >= 0x40 && cap + 16 <= 256 && (cap & 3) == 0);
        if (ncaps >= 8 || cap < 0x40 || cap + 16 > 256)
            break;
        CHECK(img[cap] == 0x09 && img[cap + 2] >= 16 && cap + img[cap + 2] <= 256);
        CHECK(img[cap + 3] == 1 || img[cap + 3] == 2 || img[cap + 3] == 3 || img[cap + 3] == 4 || img[cap + 3] == 8);
        CHECK(img[cap + 3] != 2 || img[cap + 2] == 20);                              /* notify cap: 20 bytes */
        CHECK(img[cap + 3] != 8 || (img[cap + 2] == 24 && img[cap + 4] == 2 && img[cap + 5] == 1 && le32(img + cap + 8) == 0));
        CHECK(img[cap + 3] == 8 || img[cap + 4] == 0);                              /* everything else lives in BAR0 */
        caps[ncaps] = cap;
        pos_end[ncaps] = cap + img[cap + 2];
        for (i = 0; (int)i < ncaps; i++)
            CHECK(cap >= pos_end[i] && caps[i] != cap);
        ncaps++;
    }
    CHECK(ncaps == 5);                                                               /* common, notify, isr, device, shared memory */
    /* resources: BAR0 is the iomem token, BAR2 the identity window; everything else (or a wrong size) is refused */
    CHECK(g_pops->resource_alloc(g_pdev, 0x4000, 0) != NULL && (unsigned long)g_pops->resource_alloc(g_pdev, 0x4000, 0) == g_bar0);
    CHECK((u64)(unsigned long)g_pops->resource_alloc(g_pdev, 1ul << 30, 2) == LKL_GPU_REGION_BASE);
    CHECK(g_pops->resource_alloc(g_pdev, 0x2000, 0) == NULL && g_pops->resource_alloc(g_pdev, 0x8000, 0) == NULL);
    CHECK(g_pops->resource_alloc(g_pdev, 1ul << 30, 0) == NULL && g_pops->resource_alloc(g_pdev, 0x4000, 2) == NULL);
    for (i = 1; i < 8; i++)
        if (i != 2)
            CHECK(g_pops->resource_alloc(g_pdev, 0x4000, (int)i) == NULL && g_pops->resource_alloc(g_pdev, 1ul << 30, (int)i) == NULL);
    CHECK(g_pops->resource_alloc(g_pdev, 0x4000, -1) == NULL);
    CHECK(g_pops->map_page(g_pdev, (void *)0x1234567, 4096) == 0x1234567ull);        /* identity DMA */
    g_pops->unmap_page(g_pdev, 0x1234567, 4096);
    /* a handle the device did not hand out, a wrong name, a bad irq */
    CHECK(g_pops->read(bogus, 0, 4, &v) < 0 && g_pops->write(bogus, 0x0c, 1, &v) < 0 && g_pops->resource_alloc(bogus, 0x4000, 0) == NULL);
    CHECK(g_pops->irq_init(bogus, 5) < 0 && g_pops->irq_init(NULL, 5) < 0);
    CHECK(g_pops->irq_init(g_pdev, 0) < 0 && g_pops->irq_init(g_pdev, -3) < 0);
    CHECK(g_pops->add("blk", g_ram, RAM_BYTES) == NULL && g_pops->add("", g_ram, RAM_BYTES) == NULL && g_pops->add(NULL, g_ram, RAM_BYTES) == NULL);
    CHECK(g_pops->add("gpux", g_ram, RAM_BYTES) == NULL && g_pops->add("gp", g_ram, RAM_BYTES) == NULL);
    g_pops->remove(bogus);                                                           /* not ours: ignored */
    /* add again: the function powers up as it was */
    cfg_w(0x04, 2, 6);
    CHECK(g_pops->add("gpu", g_ram, RAM_BYTES) == g_pdev);
    CHECK(cfg_r(0x04, 2) == 0 && cfg_r(0x10, 4) == (le32(img + 0x10)) && cfg_r(0x18, 4) == le32(img + 0x18) && cfg_r(0x1c, 4) == le32(img + 0x1c));
    gpu_down();
    check_baseline("pci_config");
}

/* the modern initialization sequence over BAR0, register by register, then a request, the ISR, notify */
static void test_pci_virtio(void)
{
    u32 f_lo, f_hi, v, t, i;
    u16 w16;
    u8 b;
    u64 q64;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(parse_pci() == 0);
    /* the register file, at the natural widths */
    CHECK(bar_rc(0x12, &w16, 2, 0) == 0 && w16 == 2);                /* num_queues */
    CHECK(bar_rc(0x10, &w16, 2, 0) == 0 && w16 == 0xffff);                           /* msix_config: NO_VECTOR */
    w16 = 3; CHECK(bar_rc(0x10, &w16, 2, 1) == 0);
    CHECK(bar_rc(0x10, &w16, 2, 0) == 0 && w16 == 0xffff);
    CHECK(bar_rc(0x15, &b, 1, 0) == 0 && b == 0);                                    /* config_generation */
    mmio_w(R_STATUS, 0);
    CHECK(bar_rc(0x14, &b, 1, 0) == 0 && b == 0);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    f_lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    f_hi = mmio_r(R_DEV_FEATURES);
    CHECK(f_lo == ((1u << 0) | (1u << 3) | (1u << 4) | (1u << 29)) && f_hi == 1u);   /* no ACCESS_PLATFORM: only VERSION_1 in the high word */
    CHECK(bar_rc(0x00, &v, 4, 0) == 0 && v == 1);                                    /* device_feature_select reads back */
    v = 2; CHECK(bar_rc(0x00, &v, 4, 1) != 0 && bar_rc(0x08, &v, 4, 1) != 0);         /* only words 0 and 1 exist */
    /* feature negotiation: VERSION_1 and EVENT_IDX are required, an unknown feature refuses FEATURES_OK */
    mmio_w(R_STATUS, 3);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, f_lo);
    CHECK(bar_rc(0x0c, &v, 4, 0) == 0 && v == f_lo);
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, 0);                                                       /* no VERSION_1 */
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) == 0);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DRV_FEATURES, f_hi);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, f_lo & ~(1u << 29));                                      /* no EVENT_IDX */
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) == 0);
    mmio_w(R_DRV_FEATURES, f_lo);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) != 0);
    /* queues: the size reads as the maximum before a write, an absent queue reads 0, notify_off is the index */
    for (i = 0; i < 2; i++) {
        w16 = (u16)i;
        CHECK(bar_rc(0x16, &w16, 2, 1) == 0 && bar_rc(0x16, &w16, 2, 0) == 0 && w16 == i);
        CHECK(bar_rc(0x18, &w16, 2, 0) == 0 && w16 == VQ_NUM);
        CHECK(bar_rc(0x1e, &w16, 2, 0) == 0 && w16 == i);
        CHECK(bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 0);
        CHECK(bar_rc(0x1a, &w16, 2, 0) == 0 && w16 == 0xffff);                       /* queue_msix_vector */
    }
    for (i = 2; i < 6; i++) {
        w16 = (u16)(i == 5 ? 0xffff : i);
        CHECK(bar_rc(0x16, &w16, 2, 1) == 0);
        CHECK(bar_rc(0x18, &w16, 2, 0) == 0 && w16 == 0);
        CHECK(bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 0);
        CHECK(bar_rc(0x1e, &w16, 2, 0) == 0 && w16 == 0);
        CHECK(bar_rc(0x20, &q64, 8, 0) == 0 && q64 == 0);
        w16 = 256; CHECK(bar_rc(0x18, &w16, 2, 1) != 0);                              /* writes to an absent queue are refused */
        w16 = 1; CHECK(bar_rc(0x1c, &w16, 2, 1) != 0);
        q64 = 0x1000; CHECK(bar_rc(0x20, &q64, 8, 1) != 0);
    }
    /* queue 0 and 1 were not disturbed: bring the device up for real */
    drv_virtio_init();
    for (i = 0; i < 2; i++) {
        w16 = (u16)i;
        CHECK(bar_rc(0x16, &w16, 2, 1) == 0 && bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 1 && bar_rc(0x18, &w16, 2, 0) == 0 && w16 == VQ_NUM);
        CHECK(bar_rc(0x20, &q64, 8, 0) == 0 && q64 == (u64)(uintptr_t)g_vq[i].desc);
        CHECK(bar_rc(0x28, &q64, 8, 0) == 0 && q64 == (u64)(uintptr_t)g_vq[i].avail);
        CHECK(bar_rc(0x30, &q64, 8, 0) == 0 && q64 == (u64)(uintptr_t)g_vq[i].used);
        CHECK(bar_rc(0x24, &v, 4, 0) == 0 && v == (u32)((uintptr_t)g_vq[i].desc >> 32));
    }
    /* an enabled queue's geometry is frozen; enabling again changes nothing */
    w16 = 0; CHECK(bar_rc(0x16, &w16, 2, 1) == 0);
    w16 = 128; CHECK(bar_rc(0x18, &w16, 2, 1) != 0);
    CHECK(bar_rc(0x18, &w16, 2, 0) == 0 && w16 == VQ_NUM);
    q64 = 0; CHECK(bar_rc(0x20, &q64, 8, 1) != 0);
    CHECK(bar_rc(0x20, &q64, 8, 0) == 0 && q64 == (u64)(uintptr_t)g_vq[0].desc);
    w16 = 1; CHECK(bar_rc(0x1c, &w16, 2, 1) == 0 && bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 1);
    /* a request completes; the ISR latches bit 0 and the read clears it */
    t = __atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED);
    g_irq_base = (long)t;
    CHECK(pci_request() != 0);
    CHECK(wait_for(wf_isr, 2000) && g_isr_seen == 1);
    CHECK(wait_for(wf_irq_triggered, 2000));                                         /* the irq bound by irq_init was triggered */
    b = 0xee; CHECK(bar_rc(PCI_ISR, &b, 1, 0) == 0 && b == 0);                       /* read cleared it */
    b = 0xee; CHECK(bar_rc(PCI_ISR, &b, 1, 0) == 0 && b == 0);
    for (i = 0; i < 3; i++) {                                                        /* a clean ISR stays clean until the next completion */
        CHECK(pci_request() != 0);
        CHECK(wait_for(wf_isr, 2000) && (g_isr_seen & ~3) == 0 && (g_isr_seen & 1));
    }
    /* ISR: one byte, read only */
    b = 7; CHECK(bar_rc(PCI_ISR, &b, 1, 1) != 0);
    CHECK(bar_rc(PCI_ISR, &w16, 2, 0) != 0 && bar_rc(PCI_ISR, &v, 4, 0) != 0 && bar_rc(PCI_ISR + 1, &b, 1, 0) != 0 && bar_rc(PCI_ISR + 0x800, &b, 1, 0) != 0);
    /* notify: a write at 0x3000 + 4q of any size kicks queue q; a queue that does not exist is refused */
    for (i = 0; i < 2; i++) {
        u64 z = 0;

        CHECK(bar_rc(PCI_NOTIFY + 4 * i, &z, 1, 1) == 0 && bar_rc(PCI_NOTIFY + 4 * i, &z, 2, 1) == 0 && bar_rc(PCI_NOTIFY + 4 * i, &z, 4, 1) == 0 &&
              bar_rc(PCI_NOTIFY + 4 * i, &z, 8, 1) == 0 && bar_rc(PCI_NOTIFY + 4 * i + 1, &z, 1, 1) == 0);
    }
    for (i = 2; i < 1024; i += 37) {
        w16 = 0;
        CHECK(bar_rc(PCI_NOTIFY + 4 * i, &w16, 2, 1) != 0);
    }
    CHECK(bar_rc(PCI_NOTIFY, &w16, 2, 0) == 0 && w16 == 0 && bar_rc(PCI_NOTIFY, &w16, 8, 0) != 0);
    /* the device config: any in-range access of 1/2/4/8 bytes; reads agree with each other */
    {
        u8 c[32];

        for (i = 0; i < 32; i++)
            CHECK(bar_rc(PCI_DEVCFG + i, &c[i], 1, 0) == 0);
        for (i = 0; i + 4 <= 32; i++) {
            CHECK(bar_rc(PCI_DEVCFG + i, &v, 4, 0) == 0 && v == le32(c + i));
        }
        CHECK(bar_rc(PCI_DEVCFG, &q64, 8, 0) == 0 && q64 == (le32(c) | (u64)le32(c + 4) << 32));
        CHECK(bar_rc(PCI_DEVCFG + 12, &v, 4, 0) == 0 && v == 1);                     /* num_capsets */
        CHECK(bar_rc(PCI_DEVCFG + 13, &v, 4, 0) == 0 && v == le32(c + 13));
        CHECK(bar_rc(PCI_DEVCFG + 16, &b, 1, 0) == 0 && b == 1);
        CHECK(bar_rc(PCI_DEVCFG + 32, &b, 1, 0) != 0 && bar_rc(PCI_DEVCFG + 0xfff, &b, 1, 0) != 0);
        CHECK(bar_rc(PCI_DEVCFG + 9, &q64, 8, 0) == 0 && q64 == ((u64)le32(c + 9) | (u64)le32(c + 13) << 32));
        CHECK(bar_rc(PCI_DEVCFG + 25, &q64, 8, 0) != 0);
        v = 0xffffffffu; CHECK(bar_rc(PCI_DEVCFG + 4, &v, 4, 1) == 0);               /* events_clear */
        v = 0; CHECK(bar_rc(PCI_DEVCFG + 13, &v, 4, 1) != 0 && bar_rc(PCI_DEVCFG + 16, &v, 1, 1) != 0);
        CHECK(bar_rc(PCI_DEVCFG + 16, &b, 1, 0) == 0 && b == 1);                    /* private ABI remains read-only */
        CHECK(bar_rc(PCI_DEVCFG + 24, &q64, 8, 0) == 0 && q64 == 0);                 /* no phase yet */
    }
    /* reset (device_status = 0): every queue is disabled again and the device negotiates anew */
    mmio_w(R_STATUS, 0);
    for (i = 0; i < 2; i++) {
        w16 = (u16)i;
        CHECK(bar_rc(0x16, &w16, 2, 1) == 0 && bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 0);
    }
    CHECK(bar_rc(PCI_ISR, &b, 1, 0) == 0 && b == 0);
    CHECK((mmio_r(R_STATUS) & 0xff) == 0);
    mmio_w(R_DRV_FEATURES_SEL, 0);
    CHECK(bar_rc(0x0c, &v, 4, 0) == 0 && v == 0);                                    /* the negotiated features were forgotten */
    drv_virtio_init();
    CHECK(pci_request() != 0);
    CHECK(wait_for(wf_isr, 2000));
    gpu_down();
    check_baseline("pci_virtio");
}

/* the shared memory region: BAR2 size, the capability, resource_alloc, for every shape of region */
static void test_pci_region(void)
{
    static const u64 regions[] = { 0, 16ull << 20, 3ull << 20, 4096, 8192, 1ull << 32, 5ull << 30, (1ull << 34) + 4096 };
    unsigned k;

    for (k = 0; k < sizeof(regions) / sizeof(regions[0]); k++) {
        struct gcfg gc = GC_DEFAULT;
        u64 want = regions[k] ? regions[k] : 1ull << 30, bar = 4096;
        u32 v, b3;

        srv_reset();
        gc.region = regions[k];
        CHECK(gpu_up(&gc) == 0);
        while (bar < want)
            bar <<= 1;
        CHECK(g_shm_found && g_shm_len == want && g_shm_off == 0);
        CHECK(g_bar2_size == bar);
        CHECK(g_bar2 == LKL_GPU_REGION_BASE);
        mmio_w(R_SHM_SEL, 1);
        CHECK((((u64)mmio_r(R_SHM_LEN_HI) << 32) | mmio_r(R_SHM_LEN_LO)) == want);
        CHECK((((u64)mmio_r(R_SHM_BASE_HI) << 32) | mmio_r(R_SHM_BASE_LO)) == LKL_GPU_REGION_BASE);
        /* the BAR registers hold a nonzero base aligned to the size */
        v = cfg_r(0x18, 4);
        b3 = cfg_r(0x1c, 4);
        CHECK(((((u64)b3 << 32) | (v & ~0xfu)) != 0) && (((((u64)b3 << 32) | (v & ~0xfu)) & (bar - 1)) == 0));
        CHECK(pci_request() != 0);
        gpu_down();
        check_baseline("pci_region");
    }
}

/* every register of the common cfg at every width; hostile values; the device is still usable afterwards */
static void test_pci_hostile(void)
{
    static const struct { u32 off; int w; } regs[] = {
        { 0x00, 4 }, { 0x04, 4 }, { 0x08, 4 }, { 0x0c, 4 }, { 0x10, 2 }, { 0x12, 2 }, { 0x14, 1 }, { 0x15, 1 }, { 0x16, 2 }, { 0x18, 2 }, { 0x1a, 2 },
        { 0x1c, 2 }, { 0x1e, 2 }, { 0x20, 4 }, { 0x24, 4 }, { 0x28, 4 }, { 0x2c, 4 }, { 0x30, 4 }, { 0x34, 4 },
    };
    static const u64 vals[] = { 0, 1, 2, 0xff, 0x100, 0xffff, 0x10000, 0xdeadbeefu, 0xffffffffu, 0x7fffffffu, 0x80000000u, 0xdeadbeefcafef00dull, 0xffffffffffffffffull,
                                0x0000700000000000ull, 0x4fffffffull, 0x1000ull };
    unsigned r, vi, w, k;
    u64 buf;
    u16 w16;
    u32 v;
    int rc;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    /* wrong widths are refused for reads and writes, and change nothing */
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 3);
    for (r = 0; r < sizeof(regs) / sizeof(regs[0]); r++)
        for (w = 1; w <= 8; w <<= 1) {
            int nat = regs[r].w, ok64 = regs[r].off == 0x20 || regs[r].off == 0x28 || regs[r].off == 0x30;

            if ((int)w == nat || (ok64 && w == 8))
                continue;
            buf = 0;
            CHECK(bar_rc(regs[r].off, &buf, (int)w, 0) != 0);
            buf = 0x0101010101010101ull;
            CHECK(bar_rc(regs[r].off, &buf, (int)w, 1) != 0);
        }
    CHECK((mmio_r(R_STATUS) & 0xff) == 3);
    CHECK(bar_rc(0x16, &w16, 2, 0) == 0);
    /* offsets that are not registers: the gap after the common cfg, the rest of BAR0, writes to the read-only registers */
    for (k = 0x38; k < 0x1000; k += 7) {
        buf = 0;
        CHECK(bar_rc(k, &buf, 1, 0) != 0 && bar_rc(k, &buf, 1, 1) != 0);
    }
    for (k = 0; k < 0x4000; k++) {
        int s;

        for (s = 1; s <= 8; s <<= 1) {
            buf = 0;
            if (k + (u32)s > 0x4000)
                break;
            (void)bar_rc(k, &buf, s, 0);                                              /* must not crash, whatever it answers */
        }
    }
    CHECK(bar_rc(0x4000, &buf, 1, 0) != 0 && bar_rc(0x3fff, &buf, 2, 0) != 0 && bar_rc(-4 & 0xffff, &buf, 1, 1) != 0);
    CHECK(bar_rc(0x04, &v, 4, 1) != 0 && bar_rc(0x12, &w16, 2, 1) != 0 && bar_rc(0x15, &w16, 1, 1) != 0 && bar_rc(0x1e, &w16, 2, 1) != 0);   /* read only */
    /* bad queue geometry: the enable is refused (it reads back 0), nothing crashes, a correct one works */
    drv_virtio_init();
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 3);
    w16 = 0; CHECK(bar_rc(0x16, &w16, 2, 1) == 0);
    {
        static const u16 sizes[] = { 0, 3, 255, 257, 512, 0xffff, 1, 1024 };
        static const u64 bad[] = { 0, 0xdeadbeef000ull, 0x4ff00000ull, 0x50000000ull + (16ull << 20) - 16, 0xffffffffffffffffull, 0x0000700000000000ull };

        for (k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
            int want = sizes[k] != 0 && (sizes[k] & (sizes[k] - 1)) == 0 && sizes[k] <= VQ_NUM;       /* a power of two within the maximum */

            mmio_w(R_STATUS, 0);
            mmio_w(R_STATUS, 3);
            w16 = 0; CHECK(bar_rc(0x16, &w16, 2, 1) == 0);
            w16 = sizes[k];
            CHECK(bar_rc(0x18, &w16, 2, 1) == 0);
            buf = (u64)(uintptr_t)g_vq[0].desc; CHECK(bar_rc(0x20, &buf, 8, 1) == 0);
            buf = (u64)(uintptr_t)g_vq[0].avail; CHECK(bar_rc(0x28, &buf, 8, 1) == 0);
            buf = (u64)(uintptr_t)g_vq[0].used; CHECK(bar_rc(0x30, &buf, 8, 1) == 0);
            w16 = 1; CHECK(bar_rc(0x1c, &w16, 2, 1) == 0);
            w16 = 0xdead; CHECK(bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == (u16)want);
        }
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            int which;

            for (which = 0; which < 3; which++) {
                u64 a[3] = { (u64)(uintptr_t)g_vq[0].desc, (u64)(uintptr_t)g_vq[0].avail, (u64)(uintptr_t)g_vq[0].used };
                static const u32 offs[3] = { 0x20, 0x28, 0x30 };
                int j;

                mmio_w(R_STATUS, 0);
                mmio_w(R_STATUS, 3);
                w16 = 0; CHECK(bar_rc(0x16, &w16, 2, 1) == 0);
                w16 = VQ_NUM; CHECK(bar_rc(0x18, &w16, 2, 1) == 0);
                a[which] = bad[k];
                for (j = 0; j < 3; j++) {
                    buf = a[j];
                    CHECK(bar_rc(offs[j], &buf, 8, 1) == 0);
                }
                w16 = 1; CHECK(bar_rc(0x1c, &w16, 2, 1) == 0);
                w16 = 0xdead; CHECK(bar_rc(0x1c, &w16, 2, 0) == 0 && w16 == 0);      /* refused: not ready */
                CHECK(bar_rc(PCI_NOTIFY, &w16, 2, 1) == 0);                          /* a kick of a queue that is not ready does nothing */
            }
        }
        w16 = 2; CHECK(bar_rc(0x1c, &w16, 2, 1) != 0);                               /* queue_enable is 0 or 1 */
    }
    /* the storm: every register, every width, hostile values (the invalid ring addresses never enable a queue) */
    for (r = 0; r < sizeof(regs) / sizeof(regs[0]); r++)
        for (w = 1; w <= 8; w <<= 1)
            for (vi = 0; vi < sizeof(vals) / sizeof(vals[0]); vi++) {
                buf = vals[vi];
                if (regs[r].off == 0x1c || regs[r].off == 0x14)
                    buf &= 0x1;                                                       /* enable/status 0 or 1: a reset or an inert write */
                rc = bar_rc(regs[r].off, &buf, (int)w, 1);
                (void)rc;
                buf = 0;
                (void)bar_rc(regs[r].off, &buf, (int)w, 0);
            }
    for (k = 0; k < 4096; k += 5) {
        buf = 0x0101010101010101ull * (k & 0xff);
        (void)bar_rc(PCI_NOTIFY + k, &buf, 1 + (int)(k % 3), 1);
        (void)bar_rc(PCI_DEVCFG + (k & 0x1f), &buf, 1 << (k % 4), 1);
    }
    /* and the device works: re-negotiate from scratch and run a request */
    mmio_w(R_STATUS, 0);
    drv_virtio_init();
    CHECK(pci_request() != 0);
    CHECK(wait_for(wf_isr, 2000));
    gpu_down();
    check_baseline("pci_hostile");
}

/* the irq binding, remove, the slot and the command line across lifetimes */
static void test_pci_lifecycle(void)
{
    int cycle;
    long t0, t1;
    struct lkl_dev_stats ds;

    for (cycle = 0; cycle < 3; cycle++) {
        const char *s;

        srv_reset();
        g_probe_no_irq = 1;
        CHECK(gpu_up(&GC_DEFAULT) == 0);
        g_probe_no_irq = 0;
        s = strstr(lkl_dev_virtio_devs, " lkl_pci=gpu");
        CHECK(s != NULL && s[12] == '\0' && strstr(s + 12, "lkl_pci") == NULL);       /* exactly one entry, nothing after it */
        lkl_dev_stats(&ds);
        CHECK(ds.ndevices == 1 && ds.nirq_src == 1);
        /* before irq_init a completion raises the source but triggers no kernel irq (there is no number yet) */
        t0 = __atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED);
        CHECK(pci_request() != 0);
        CHECK(wait_for(wf_isr, 2000));
        sleep_ms(30);
        CHECK(__atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED) == t0);
        CHECK(g_pops->irq_init(g_pdev, 77) == 0);
        CHECK(pci_request() != 0);
        CHECK(wait_for(wf_isr, 2000));
        sleep_ms(30);
        t1 = __atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED);
        CHECK(t1 > t0);                                                              /* after irq_init the completion triggers the bound irq */
        /* remove (the kernel shuts down): the irq is unbound, later completions trigger nothing */
        g_pops->remove(g_pdev);
        t0 = __atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED);
        CHECK(pci_request() != 0);
        CHECK(wait_for(wf_isr, 2000));
        sleep_ms(30);
        CHECK(__atomic_load_n(&g_irq_triggers, __ATOMIC_RELAXED) == t0);
        gpu_down();
        /* fini: the command line, the ops and the slot are gone, a stale handle is refused */
        CHECK(lkl_dev_virtio_devs[0] == '\0' && lkl_core_host_ops.pci_ops == NULL);
        CHECK(g_pops->read(g_pdev, 0, 4, &cycle) < 0 && g_pops->add("gpu", g_ram, RAM_BYTES) == NULL && g_pops->resource_alloc(g_pdev, 0x4000, 0) == NULL);
        lkl_dev_stats(&ds);
        CHECK(ds.ndevices == 0 && ds.nirq_src == 0);
        check_baseline("pci_lifecycle");
    }
}
