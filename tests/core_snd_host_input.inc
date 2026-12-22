/* core_snd_host_input.inc - virtio-input (core/dev/dev_input.c, plan 3.20) on this file's virtio-mmio guest driver: config space queries, event delivery into posted buffers, order under
 * concurrent producers, queue overflow, reset, statusq.  A piece of tests/core_snd_host.c (#included in place; not compiled on its own). */

#define QI_EVT 0
#define QI_STATUS 1
#define IN_ID 18
#include "lkl_mw.h"

struct ievt { u16 type, code; int32_t value; };

/* The n-th virtio-mmio device of the command line (0 = the first added). */
static unsigned long in_mmio_nth(int n)
{
    const char *s = lkl_dev_virtio_devs;

    for (;; n--) {
        s = strstr(s, "virtio_mmio.device=");
        if (s == NULL)
            return 0;
        if (n == 0)
            break;
        s += 10;
    }
    s = strstr(s, "@0x");
    return s == NULL ? 0 : strtoul(s + 3, NULL, 16);
}

static void in_drv_init(unsigned long mmio)
{
    u32 lo, hi;

    g_mmio = mmio;
    CHECK(mmio_r(R_MAGIC) == 0x74726976 && mmio_r(R_VERSION) == 2 && mmio_r(R_DEVICE_ID) == IN_ID);
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 1);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    hi = mmio_r(R_DEV_FEATURES);
    CHECK(lo == (1u << 29) && hi == 1);                                           /* EVENT_IDX (transport) and VERSION_1 only */
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, lo);
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, hi);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) != 0);
    {
        int q;

        for (q = 0; q < 2; q++) {
            memset(&g_vq[q], 0, sizeof(g_vq[q]));
            g_vq[q].desc = ram_alloc(VQ_NUM * sizeof(struct vdesc), 64);
            g_vq[q].avail = ram_alloc(6 + 2 * VQ_NUM, 64);
            g_vq[q].used = ram_alloc(6 + 8 * VQ_NUM, 64);
            memset(g_vq[q].desc, 0, VQ_NUM * sizeof(struct vdesc));
            memset(g_vq[q].avail, 0, 6 + 2 * VQ_NUM);
            memset(g_vq[q].used, 0, 6 + 8 * VQ_NUM);
            mmio_w(R_QUEUE_SEL, (u32)q);
            CHECK(mmio_r(R_QUEUE_NUM_MAX) == VQ_NUM);
            mmio_w(R_QUEUE_NUM, VQ_NUM);
            mmio_w(R_DESC_LO, (u32)(uintptr_t)g_vq[q].desc);
            mmio_w(R_DESC_HI, (u32)((uintptr_t)g_vq[q].desc >> 32));
            mmio_w(R_AVAIL_LO, (u32)(uintptr_t)g_vq[q].avail);
            mmio_w(R_AVAIL_HI, (u32)((uintptr_t)g_vq[q].avail >> 32));
            mmio_w(R_USED_LO, (u32)(uintptr_t)g_vq[q].used);
            mmio_w(R_USED_HI, (u32)((uintptr_t)g_vq[q].used >> 32));
            mmio_w(R_QUEUE_READY, 1);
        }
    }
    mmio_w(R_STATUS, 15);
}

/* both devices up: the keyboard is mmio device 0, the tablet 1 */
static void in_up(void)
{
    int id = -1;

    g_ram_off = 0;
    g_scratch = ram_alloc(SCRATCH_BYTES, 4096);
    g_scratch_off = 0;
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    CHECK(lkl_dev_input_add(LKL_INPUT_KEYBOARD, &id) == 0 && id == 0);
    CHECK(lkl_dev_input_add(LKL_INPUT_TABLET, &id) == 0 && id == 1);
    g_added = 1;
}

static void in_down(void)
{
    lkl_dev_fini();
    g_added = 0;
    memset(g_vq, 0, sizeof(g_vq));
}

/* config space query: select, subsel -> (size, bytes) */
static u32 in_query(u8 select, u8 sub, u8 *out)
{
    u8 b[2] = { select, sub }, size = 0;
    u32 i;

    CHECK(mmio_rc(R_CONFIG + 0, &b[0], 1, 1) == 0 && mmio_rc(R_CONFIG + 1, &b[1], 1, 1) == 0);
    CHECK(mmio_rc(R_CONFIG + 2, &size, 1, 0) == 0);
    for (i = 0; i < size; i++)
        CHECK(mmio_rc(R_CONFIG + 8 + i, &out[i], 1, 0) == 0);
    return size;
}

static int bit(const u8 *bm, u32 nbytes, u32 n)
{
    return (n >> 3) < nbytes && (bm[n >> 3] >> (n & 7) & 1);
}

/* Post `n` empty event buffers (8 bytes, device-writable) on the event queue. */
static void in_bufs(struct sreq *r, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        r[i] = sreq_post(QI_EVT, NULL, 0, 8, 1, 1);
        CHECK(r[i].head >= 0);
    }
}

static int in_got(const struct sreq *r, struct ievt *e, int ms)
{
    u32 used = 0;

    if (sreq_wait(r, &used, ms) != 0 || used != 8)
        return 0;
    memcpy(e, r->in, 8);
    return 1;
}

static void test_input_config(void)
{
    u8 u[128];
    u32 n;
    unsigned i;

    in_up();
    in_drv_init(in_mmio_nth(0));
    n = in_query(1, 0, u);                                                        /* ID_NAME */
    CHECK(n == strlen("InnerOS Keyboard") && memcmp(u, "InnerOS Keyboard", n) == 0);
    CHECK(in_query(2, 0, u) == 0);                                                /* no serial */
    CHECK(in_query(3, 0, u) == 8 && u[0] == 6 && u[2] == 0xf4 && u[3] == 0x1a && u[4] == 1);   /* BUS_VIRTUAL, vendor 0x1af4 */
    CHECK(in_query(0x10, 0, u) == 0);                                             /* no properties */
    n = in_query(0x11, 1, u);                                                     /* EV_BITS EV_KEY */
    CHECK(n == 32 && !bit(u, n, 0) && bit(u, n, 1) && bit(u, n, 30) && bit(u, n, 125) && bit(u, n, 248) && !bit(u, n, 249));
    for (i = 1; i <= 248; i++)
        CHECK(bit(u, n, i));
    n = in_query(0x11, 0x11, u);                                                  /* EV_LED */
    CHECK(n == 1 && u[0] == 7);
    CHECK(in_query(0x11, 3, u) == 0 && in_query(0x11, 2, u) == 0);                /* no EV_ABS / EV_REL on the keyboard */
    CHECK(in_query(0x12, 0, u) == 0);                                             /* no abs info */
    CHECK(in_query(0x99, 0, u) == 0);                                             /* unknown select */
    {   /* a select/subsel write is answered at once, and a read of the answer is stable */
        u8 a[128], b[128];

        n = in_query(1, 0, a);
        CHECK(n == strlen("InnerOS Keyboard") && n == in_query(1, 0, b) && memcmp(a, b, n) == 0);
    }
    in_drv_init(in_mmio_nth(1));
    n = in_query(1, 0, u);
    CHECK(n == strlen("InnerOS Tablet") && memcmp(u, "InnerOS Tablet", n) == 0);
    CHECK(in_query(3, 0, u) == 8 && u[4] == 3);
    n = in_query(0x11, 1, u);                                                     /* buttons: BTN_LEFT .. BTN_BACK */
    CHECK(n == 0x116 / 8 + 1 && bit(u, n, 0x110) && bit(u, n, 0x111) && bit(u, n, 0x112) && bit(u, n, 0x113) && bit(u, n, 0x114) && bit(u, n, 0x115) && bit(u, n, 0x116) && !bit(u, n, 30));
    n = in_query(0x11, 2, u);
    CHECK(n == 2 && bit(u, n, 6) && bit(u, n, 8) && !bit(u, n, 0) && !bit(u, n, 7));  /* REL_HWHEEL, REL_WHEEL */
    n = in_query(0x11, 3, u);
    CHECK(n == 1 && u[0] == 3);                                                   /* ABS_X, ABS_Y */
    n = in_query(0x12, 0, u);
    {
        u32 mn, mx;

        memcpy(&mn, u, 4);
        memcpy(&mx, u + 4, 4);
        CHECK(n == 20 && mn == 0 && mx == LKL_INPUT_ABS_MAX);
    }
    CHECK(in_query(0x12, 1, u) == 20 && in_query(0x12, 2, u) == 0);
    CHECK(in_query(0x11, 0x11, u) == 0);                                          /* no LEDs on the tablet */
    {   /* a config write beyond the select/subsel pair does not trigger a lookup; out-of-range accesses fail */
        u8 v = 1;
        u32 w = 0;

        CHECK(mmio_rc(R_CONFIG + 136, &v, 1, 0) != 0 && mmio_rc(R_CONFIG + 200, &w, 4, 0) != 0);
    }
    in_down();
    check_baseline("input_config");
}

static void test_input_events(void)
{
    struct sreq r[8];
    struct ievt e;
    struct lkl_input_event b[3] = { { 1, 30, 1 }, { 3, 0, 1234 }, { 0, 0, 0 } };
    in_up();
    in_drv_init(in_mmio_nth(0));
    CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, b, 3) == 0);                     /* no buffers yet: queued */
    sleep_ms(12);                                                                 /* longer than LKL_MW_LATE_NS (5 ms) */
    in_bufs(r, 2);
    CHECK(in_got(&r[0], &e, 2000) && e.type == 1 && e.code == 30 && e.value == 1);
    CHECK(in_got(&r[1], &e, 2000) && e.type == 3 && e.code == 0 && e.value == 1234);
    in_bufs(r + 2, 3);                                                            /* the third event, then buffers stay held */
    CHECK(in_got(&r[2], &e, 2000) && e.type == 0 && e.code == 0 && e.value == 0);
    {   /* the three events waited >= 12 ms for guest buffers: the "input.queue" latency site (core/dev/dev_input.c) saw them, each one late */
        struct lkl_mw_stat st[LKL_MW_SITES];
        unsigned ns = lkl_mw_snapshot(st, LKL_MW_SITES), k;

        for (k = 0; k < ns && strcmp(st[k].name, "input.queue") != 0; k++)
            ;
        CHECK(k < ns && st[k].waits >= 3 && st[k].timeouts >= 3 && st[k].missed == 0);
    }
    sleep_ms(10);
    CHECK(!vq_done(QI_EVT, r[3].head) && !vq_done(QI_EVT, r[4].head));
    {
        struct lkl_input_event k = { 1, 30, 0 };

        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &k, 1) == 0);
        CHECK(in_got(&r[3], &e, 2000) && e.type == 1 && e.value == 0);              /* delivered into the oldest posted buffer */
        CHECK(!vq_done(QI_EVT, r[4].head));
        CHECK(lkl_dev_input_post(LKL_INPUT_TABLET, &k, 1) == 0);                    /* the tablet is another device: its events wait for its own driver */
        sleep_ms(5);
        CHECK(!vq_done(QI_EVT, r[4].head));                                         /* and never reach the keyboard's buffers */
    }
    CHECK(lkl_dev_input_post(LKL_INPUT_GAMEPAD_4 + 1, b, 1) == LKL_ENXIO && lkl_dev_input_post(LKL_INPUT_KEYBOARD, NULL, 1) == LKL_EINVAL && lkl_dev_input_post(LKL_INPUT_KEYBOARD, b, 0) == LKL_EINVAL);
    {   /* a buffer that cannot hold an event is handed back unused and the event waits for the next one */
        struct sreq small;
        u32 used = 99;
        struct lkl_input_event k = { 1, 31, 1 };

        small = sreq_post(QI_EVT, NULL, 0, 4, 1, 1);
        CHECK(small.head >= 0);
        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &k, 1) == 0);
        CHECK(in_got(&r[4], &e, 2000) && e.code == 31);                             /* r[4] was older: it takes the event */
        CHECK(sreq_wait(&small, &used, 200) != 0);                                  /* the small buffer is next in line: it is returned once an event needs it */
        k.code = 32;
        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &k, 1) == 0);
        CHECK(sreq_wait(&small, &used, 2000) == 0 && used == 0);
        in_bufs(r + 5, 1);
        CHECK(in_got(&r[5], &e, 2000) && e.code == 32);                             /* the event the small buffer could not take */
    }
    /* statusq: completed at once, ignored */
    {
        struct sreq s = sreq_post(QI_STATUS, "\x11\x00\x01\x00\x01\x00\x00\x00", 8, 0, 1, 0);
        u32 used = 99;

        CHECK(s.head >= 0 && sreq_wait(&s, &used, 2000) == 0 && used == 0);
    }
    in_down();
    check_baseline("input_events");
}

static void in_rumble(u16 generation, u16 strong, u16 weak)
{
    struct ievt cmd = { 0x15, generation, (int32_t)((u32)weak << 16 | strong) };
    struct sreq s = sreq_post(QI_STATUS, &cmd, sizeof(cmd), 0, 1, 0);
    u32 used = 99;

    CHECK(s.head >= 0 && sreq_wait(&s, &used, 2000) == 0 && used == 0);
}

static void test_input_gamepads(void)
{
    struct lkl_input_rumble rumble[LKL_INPUT_GAMEPADS];
    struct lkl_input_event event = { 1, 0x130, 1 };
    struct sreq guest[4];
    struct ievt e;
    unsigned i, j;

    in_up();
    CHECK(lkl_dev_pad_present(LKL_INPUT_MOUSE, 1, NULL) == LKL_EINVAL);
    CHECK(lkl_dev_pad_present(LKL_INPUT_GAMEPAD, 1, NULL) == LKL_ENXIO);
    /* per slot: the model the presenter names, or nothing / "" for a controller it cannot tell */
    static const char *const given[LKL_INPUT_GAMEPADS] = { "DualSense Wireless Controller", "DualShock 4 Wireless Controller", NULL, "" };
    static const char *const shown[LKL_INPUT_GAMEPADS] = { "DualSense Wireless Controller", "DualShock 4 Wireless Controller", "InnerOS Controller", "InnerOS Controller" };
    CHECK(lkl_dev_pad_rumble(rumble) == LKL_ENXIO);
    for (i = 0; i < LKL_INPUT_GAMEPADS; i++) {
        int id = -1;
        u32 kind = lkl_input_gamepad_kind(i);

        CHECK(lkl_dev_input_add(kind, &id) == 0 && id == (int)i + 2);
        CHECK(lkl_dev_input_post(kind, &event, 1) == LKL_ENXIO);
        CHECK(lkl_dev_pad_present(kind, 1, given[i]) == 0);
        event.code = 0x130 + i;
        CHECK(lkl_dev_input_post(kind, &event, 1) == 0);
    }
    for (i = 0; i < LKL_INPUT_GAMEPADS; i++) {
        u8 buf[128];
        unsigned len;

        in_drv_init(in_mmio_nth(i + 2));
        len = in_query(1, 0, buf);
        CHECK(len == strlen(shown[i]) && memcmp(buf, shown[i], len) == 0);
        CHECK(in_query(3, 0, buf) == 8 && buf[4] == 7);     /* not the product the pad had under its old name */
        CHECK(in_query(0x80, 0, buf) == 1);
        len = in_query(0x11, 0x15, buf);
        CHECK(len == 11 && bit(buf, len, 0x50));
        in_bufs(guest, 2);
        CHECK(in_got(guest, &e, 2000) && e.type == 0xffff && e.code == 1 && e.value == 1);
        CHECK(in_got(guest + 1, &e, 2000) && e.type == 1 && e.code == 0x130 + i && e.value == 1);
        in_rumble(1, (u16)(100 + i), (u16)(60000 + i));
        CHECK(lkl_dev_pad_rumble(rumble) == 0);
        for (j = 0; j < LKL_INPUT_GAMEPADS; j++) {
            CHECK(rumble[j].strong == (j <= i ? 100 + j : 0));
            CHECK(rumble[j].weak == (j <= i ? 60000 + j : 0));
        }
    }

    /* Pad four is still selected. Unplug while an event is pending: old
     * data is discarded, the other three devices and their FF are intact. */
    CHECK(lkl_dev_input_post(LKL_INPUT_GAMEPAD_4, &event, 1) == 0);
    CHECK(lkl_dev_pad_present(LKL_INPUT_GAMEPAD_4, 0, NULL) == 0);
    CHECK(lkl_dev_input_post(LKL_INPUT_GAMEPAD_4, &event, 1) == LKL_ENXIO);
    CHECK(lkl_dev_pad_rumble(rumble) == 0 && rumble[0].strong == 100 &&
          rumble[3].strong == 0 && rumble[3].weak == 0);
    in_bufs(guest + 2, 2);
    CHECK(in_got(guest + 2, &e, 2000) && e.type == 0xffff && e.code == 2 && e.value == 0);
    CHECK(!vq_done(QI_EVT, guest[3].head));
    CHECK(lkl_dev_pad_present(LKL_INPUT_GAMEPAD_4, 1, "DualSense Edge Wireless Controller") == 0);
    {   /* the replacement's name, not the unplugged controller's */
        u8 buf[128];
        unsigned len = in_query(1, 0, buf);

        CHECK(len == strlen("DualSense Edge Wireless Controller") && memcmp(buf, "DualSense Edge Wireless Controller", len) == 0);
    }
    CHECK(in_got(guest + 3, &e, 2000) && e.type == 0xffff && e.code == 3 && e.value == 1);
    in_rumble(1, 900, 901);  /* stale Linux file/effect cannot vibrate the replacement */
    CHECK(lkl_dev_pad_rumble(rumble) == 0 && rumble[3].strong == 0 && rumble[3].weak == 0);
    in_rumble(3, 900, 901);
    CHECK(lkl_dev_pad_rumble(rumble) == 0 && rumble[3].strong == 900 && rumble[3].weak == 901);
    in_rumble(3, 0, 0);
    CHECK(lkl_dev_pad_rumble(rumble) == 0 && rumble[3].strong == 0 && rumble[3].weak == 0);
    in_down();
    check_baseline("input_gamepads");
}

#if LKL_TARGET_GPU_CTX_TRACE
/* -DLKL_TARGET_GPU_CTX_TRACE=1: the input window line says what the device did: events the host posted, events delivered into guest buffers, guest buffers received, buffers held and events queued now. */
static int in_log_has(const char *needle)
{
    lkl_u64 cur = 0;
    static char buf[1 << 16];
    lkl_u32 lost = 0, n;
    size_t have = 0, nl = strlen(needle);

    while ((n = lkl_host_log_read(&cur, buf + have, (lkl_u32)(sizeof(buf) - 1 - have), &lost)) != 0) {
        have += n;
        buf[have] = 0;
        if (strstr(buf, needle) != NULL)
            return 1;
        if (have > nl) {
            memmove(buf, buf + have - nl, nl);
            have = nl;
        }
    }
    return 0;
}

static void test_input_window(void)
{
    struct sreq r[3];
    struct ievt e;
    struct lkl_input_event b[2] = { { 1, 30, 1 }, { 0, 0, 0 } };

    in_up();
    in_drv_init(in_mmio_nth(0));
    in_bufs(r, 3);
    CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, b, 2) == 0);
    CHECK(in_got(&r[0], &e, 2000) && in_got(&r[1], &e, 2000));
    dev_input_trace_window();
    CHECK(in_log_has("ps5: input window kind=0 posted=2 delivered=2 dropped=0 bufs_in=3 held=1 queued=0\n"));
    in_down();
    check_baseline("input_window");
}
#endif

struct in_prod { int n; int base; };
static int g_in_posted, g_in_consumed;                                          /* batches, for flow control: dropping on overflow is tested elsewhere */
static void *in_producer(void *p)
{
    struct in_prod *a = p;
    int i;

    for (i = 0; i < a->n; i++) {
        struct lkl_input_event b[2] = { { 1, 30, a->base + i }, { 0, 0, 0 } };

        while (__atomic_load_n(&g_in_posted, __ATOMIC_SEQ_CST) - __atomic_load_n(&g_in_consumed, __ATOMIC_SEQ_CST) > 100)
            usleep(100);
        __atomic_add_fetch(&g_in_posted, 1, __ATOMIC_SEQ_CST);
        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, b, 2) == 0);
    }
    return NULL;
}

/* Two producers while the guest keeps posting buffers: every batch arrives whole and each producer's events arrive in order. */
static void test_input_order(void)
{
    enum { N = 400 };
    pthread_t t1, t2;
    struct in_prod p1 = { N, 0 }, p2 = { N, 100000 };
    struct sreq r[64];
    struct ievt e;
    int got = 0, last1 = -1, last2 = -1, expect_syn = 0;

    g_in_posted = g_in_consumed = 0;
    in_up();
    in_drv_init(in_mmio_nth(0));
    in_bufs(r, 64);
    pthread_create(&t1, NULL, in_producer, &p1);
    pthread_create(&t2, NULL, in_producer, &p2);
    while (got < 4 * N) {                                                         /* two events per batch, 2 * N batches */
        int slot = got % 64;

        if (!in_got(&r[slot], &e, 5000))
            break;
        if (expect_syn) {
            CHECK(e.type == 0 && e.code == 0);                                    /* the batch is not split by another producer's events */
            expect_syn = 0;
            __atomic_add_fetch(&g_in_consumed, 1, __ATOMIC_SEQ_CST);
        } else {
            CHECK(e.type == 1 && e.code == 30);
            if (e.value >= 100000) {
                CHECK(e.value == 100000 + last2 + 1);
                last2 = e.value - 100000;
            } else {
                CHECK(e.value == last1 + 1);
                last1 = e.value;
            }
            expect_syn = 1;
        }
        r[slot] = sreq_post(QI_EVT, NULL, 0, 8, 1, 1);                            /* the guest re-posts the buffer it consumed */
        CHECK(r[slot].head >= 0);
        got++;
    }
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    CHECK(got == 4 * N && last1 == N - 1 && last2 == N - 1);
    in_down();
    check_baseline("input_order");
}

/* A guest that never reads: the queue holds 512 events, the next batch is dropped whole, the first batch after room appears starts with SYN_DROPPED. */
static void test_input_overflow(void)
{
    struct sreq r[64];
    struct ievt e;
    int i, ok = 0, k;

    in_up();
    in_drv_init(in_mmio_nth(0));
    for (i = 0; i < 700; i++) {
        struct lkl_input_event b = { 1, 30, i };

        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &b, 1) == 0);                /* dropping is not an error of the call */
    }
    for (k = 0; k < 8; k++) {                                                     /* drain: 512 events in 8 rounds of 64 buffers */
        in_bufs(r, 64);
        for (i = 0; i < 64; i++) {
            CHECK(in_got(&r[i], &e, 2000) && e.type == 1 && e.value == k * 64 + i);
            ok++;
        }
    }
    CHECK(ok == 512);
    {
        struct lkl_input_event b = { 1, 31, 7 };
        struct sreq q[2];

        in_bufs(q, 2);
        sleep_ms(5);
        CHECK(!vq_done(QI_EVT, q[0].head));                                       /* the dropped events are gone, nothing is pending */
        CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &b, 1) == 0);
        CHECK(in_got(&q[0], &e, 2000) && e.type == 0 && e.code == 3 && e.value == 0);   /* SYN_DROPPED */
        CHECK(in_got(&q[1], &e, 2000) && e.type == 1 && e.code == 31 && e.value == 7);
    }
    in_down();
    check_baseline("input_overflow");
}

/* A device reset voids the posted buffers; the driver's new queue gets the events. */
static void test_input_reset(void)
{
    struct sreq old[3], fresh[2];
    struct ievt e;
    struct lkl_input_event b = { 1, 30, 1 };

    in_up();
    in_drv_init(in_mmio_nth(0));
    in_bufs(old, 3);
    sleep_ms(5);
    in_drv_init(in_mmio_nth(0));                                                  /* status = 0 ... full re-initialisation with fresh rings */
    in_bufs(fresh, 2);
    CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &b, 1) == 0);
    CHECK(in_got(&fresh[0], &e, 2000) && e.value == 1);
    sleep_ms(10);
    CHECK(!vq_done(QI_EVT, fresh[1].head));
    in_down();
    check_baseline("input_reset");
    (void)old;
}

static void test_input_add(void)
{
    int id = -1;

    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    CHECK(lkl_dev_input_add(LKL_INPUT_GAMEPAD_4 + 1, &id) == LKL_EINVAL);
    CHECK(lkl_dev_input_add(LKL_INPUT_TABLET, &id) == 0 && id == 0);
    CHECK(lkl_dev_input_add(LKL_INPUT_TABLET, &id) == LKL_EBUSY);
    CHECK(lkl_dev_input_post(LKL_INPUT_KEYBOARD, &(struct lkl_input_event){ 0, 0, 0 }, 1) == LKL_ENXIO);
    lkl_dev_fini();
    check_baseline("input_add");
}
