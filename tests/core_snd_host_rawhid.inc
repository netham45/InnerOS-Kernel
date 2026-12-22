/* core_snd_host_rawhid.inc - the raw HID device (core/dev/dev_rawhid.c, lkl_rawhid.h) on this file's virtio-mmio guest driver acting as
 * kernel/drivers/virtio/virtio_rawhid.c: plug messages, input order over slots, output round trip, queue overflow, unplug with reports queued,
 * replug with a new generation, four slots, guest reset, halt and bad arguments.  A piece of tests/core_snd_host.c (#included in place; uses
 * the helpers of core_snd_host_input.inc). */

#include "lkl_rawhid.h"

#define RH_ID 0x4c4b4801u
#define RH_Q_EVT 0
#define RH_Q_OUT 1
#define RH_PLUG_FIXED (8 + LKL_RAWHID_NAME_MAX + 4)
#define RH_MSG_MAX (8 + RH_PLUG_FIXED + LKL_RAWHID_RDESC_MAX)

struct rhm { u8 type, slot, rtype; u16 gen, len; u8 *p; u32 used; };

static void rh_up(void)
{
    g_ram_off = 0;
    g_scratch = ram_alloc(SCRATCH_BYTES, 4096);
    g_scratch_off = 0;
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    CHECK(lkl_dev_rawhid_add() == 0);
    g_added = 1;
}

/* The guest driver binds (again): status 0 ... DRIVER_OK with fresh rings. */
static void rh_drv_init(void)
{
    u32 lo, hi;

    g_mmio = in_mmio_nth(0);
    CHECK(mmio_r(R_MAGIC) == 0x74726976 && mmio_r(R_VERSION) == 2 && mmio_r(R_DEVICE_ID) == RH_ID);
    mmio_w(R_STATUS, 0);
    mmio_w(R_STATUS, 1);
    mmio_w(R_STATUS, 3);
    mmio_w(R_DEV_FEATURES_SEL, 0);
    lo = mmio_r(R_DEV_FEATURES);
    mmio_w(R_DEV_FEATURES_SEL, 1);
    hi = mmio_r(R_DEV_FEATURES);
    CHECK(hi == 1);                                                               /* VERSION_1, no device features */
    mmio_w(R_DRV_FEATURES_SEL, 0);
    mmio_w(R_DRV_FEATURES, lo);
    mmio_w(R_DRV_FEATURES_SEL, 1);
    mmio_w(R_DRV_FEATURES, hi);
    mmio_w(R_STATUS, 11);
    CHECK((mmio_r(R_STATUS) & 8) != 0);
    vq_setup(RH_Q_EVT);
    vq_setup(RH_Q_OUT);
    mmio_w(R_STATUS, 15);
}

static void rh_bufs(struct sreq *r, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        r[i] = sreq_post(RH_Q_EVT, NULL, 0, RH_MSG_MAX, 1, 1);
        CHECK(r[i].head >= 0);
    }
}

static int rh_got(const struct sreq *r, struct rhm *m, int ms)
{
    if (sreq_wait(r, &m->used, ms) != 0 || m->used < 8)
        return 0;
    m->type = r->in[0];
    m->slot = r->in[1];
    memcpy(&m->gen, r->in + 2, 2);
    memcpy(&m->len, r->in + 4, 2);
    m->rtype = r->in[6];
    m->p = r->in + 8;
    return m->used == 8u + m->len;
}

static void rh_info(struct lkl_rawhid_info *in, u16 product, const char *name, u32 rdesc_len)
{
    u32 i;

    memset(in, 0, sizeof(*in));
    in->bus = 5;
    in->vendor = 0x057e;
    in->product = product;
    in->version = 0x0100;
    snprintf(in->name, sizeof(in->name), "%s", name);
    in->rdesc_len = rdesc_len;
    for (i = 0; i < rdesc_len; i++)
        in->rdesc[i] = (u8)(i * 7 + product);
}

/* A PLUG message describes `in` with generation `gen`. */
static int rh_is_plug(const struct rhm *m, u32 slot, u16 gen, const struct lkl_rawhid_info *in)
{
    u16 v[4];
    u32 rl;

    if (m->type != 1 || m->slot != slot || m->gen != gen || m->len != RH_PLUG_FIXED + in->rdesc_len)
        return 0;
    memcpy(v, m->p, 8);
    memcpy(&rl, m->p + 8 + LKL_RAWHID_NAME_MAX, 4);
    return v[0] == in->bus && v[1] == in->vendor && v[2] == in->product && v[3] == in->version &&
           strncmp((const char *)m->p + 8, in->name, LKL_RAWHID_NAME_MAX) == 0 && rl == in->rdesc_len &&
           memcmp(m->p + RH_PLUG_FIXED, in->rdesc, in->rdesc_len) == 0;
}

static int rh_is_input(const struct rhm *m, u32 slot, u16 gen, const u8 *rep, u32 len)
{
    return m->type == 3 && m->slot == slot && m->gen == gen && m->len == len && memcmp(m->p, rep, len) == 0;
}

/* The guest writes one output message (split over `so` readable descriptors) and the device completes it. */
static void rh_out_raw(const void *msg, u32 len, int so)
{
    struct sreq s = sreq_post(RH_Q_OUT, msg, len, 0, so, 0);
    u32 used = 99;

    CHECK(s.head >= 0 && sreq_wait(&s, &used, 2000) == 0 && used == 0);
}

static void rh_out(u8 slot, u16 gen, u8 rtype, const u8 *rep, u32 len)
{
    u8 m[8 + 700];

    m[0] = 4;
    m[1] = slot;
    memcpy(m + 2, &gen, 2);
    m[4] = (u8)len;
    m[5] = (u8)(len >> 8);
    m[6] = rtype;
    m[7] = 0;
    memcpy(m + 8, rep, len);
    rh_out_raw(m, 8 + len, 1);
}

static int rh_next(u32 *slot, u8 *rtype, u8 *data, u32 *len)
{
    return lkl_dev_rawhid_next_output(slot, rtype, data, len);
}

static void test_rawhid_args(void)
{
    static struct lkl_rawhid_info in;
    u8 rep[LKL_RAWHID_REPORT_MAX + 1] = { 0x30 }, data[LKL_RAWHID_REPORT_MAX];
    u32 slot, len;
    u8 rtype;

    rh_info(&in, 0x2019, "N64 Controller", 100);
    CHECK(lkl_dev_rawhid_plug(0, &in) == LKL_ENXIO);                              /* no device */
    CHECK(lkl_dev_rawhid_unplug(0) == LKL_ENXIO);
    CHECK(lkl_dev_rawhid_input(0, rep, 1) == LKL_ENXIO);
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_ENXIO);
    rh_up();
    CHECK(lkl_dev_rawhid_add() == LKL_EBUSY);
    CHECK(lkl_dev_rawhid_plug(LKL_RAWHID_SLOTS, &in) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_plug(0, NULL) == LKL_EINVAL);
    in.rdesc_len = 0;
    CHECK(lkl_dev_rawhid_plug(0, &in) == LKL_EINVAL);
    in.rdesc_len = LKL_RAWHID_RDESC_MAX + 1;
    CHECK(lkl_dev_rawhid_plug(0, &in) == LKL_EINVAL);
    in.rdesc_len = 100;
    memset(in.name, 'x', sizeof(in.name));                                        /* no NUL */
    CHECK(lkl_dev_rawhid_plug(0, &in) == LKL_EINVAL);
    rh_info(&in, 0x2019, "N64 Controller", 100);
    CHECK(lkl_dev_rawhid_input(0, rep, 1) == LKL_ENXIO);                          /* not plugged */
    CHECK(lkl_dev_rawhid_unplug(0) == 0);                                         /* unplugging an empty slot is nothing */
    CHECK(lkl_dev_rawhid_unplug(LKL_RAWHID_SLOTS) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_plug(0, &in) == 0);
    CHECK(lkl_dev_rawhid_plug(0, &in) == LKL_EBUSY);
    CHECK(lkl_dev_rawhid_input(LKL_RAWHID_SLOTS, rep, 1) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_input(0, NULL, 1) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_input(0, rep, 0) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_input(0, rep, LKL_RAWHID_REPORT_MAX + 1) == LKL_EINVAL);
    CHECK(lkl_dev_rawhid_input(0, rep, LKL_RAWHID_REPORT_MAX) == 0);
    CHECK(rh_next(NULL, &rtype, data, &len) == LKL_EINVAL && rh_next(&slot, NULL, data, &len) == LKL_EINVAL &&
          rh_next(&slot, &rtype, NULL, &len) == LKL_EINVAL && rh_next(&slot, &rtype, data, NULL) == LKL_EINVAL);
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    in_down();
    CHECK(lkl_dev_rawhid_input(0, rep, 1) == LKL_ENXIO);                          /* gone with lkl_dev_fini */
    check_baseline("rawhid_args");
}

/* Plug, inputs of two slots in the order they were posted, a buffer too small for a message, the plug descriptor's bytes. */
static void test_rawhid_plug_input(void)
{
    static struct lkl_rawhid_info a, b;
    struct sreq r[16];
    struct rhm m;
    u8 rep[8];
    int i;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", LKL_RAWHID_RDESC_MAX);
    rh_info(&b, 0x2009, "Pro Controller", 1);
    CHECK(lkl_dev_rawhid_plug(0, &a) == 0);
    CHECK(lkl_dev_rawhid_plug(2, &b) == 0);
    for (i = 0; i < 6; i++) {                                                     /* queued before the guest has buffers */
        memset(rep, i, sizeof(rep));
        rep[0] = 0x30;
        CHECK(lkl_dev_rawhid_input(i % 2 ? 2 : 0, rep, (u32)(1 + i)) == 0);
    }
    {   /* a buffer that cannot hold the plug message is handed back unused; the message waits */
        struct sreq small = sreq_post(RH_Q_EVT, NULL, 0, 64, 1, 1);
        u32 used = 99;

        CHECK(small.head >= 0 && sreq_wait(&small, &used, 2000) == 0 && used == 0);
    }
    rh_bufs(r, 8);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 0, 1, &a));
    CHECK(rh_got(&r[1], &m, 2000) && rh_is_plug(&m, 2, 1, &b));
    for (i = 0; i < 6; i++) {
        memset(rep, i, sizeof(rep));
        rep[0] = 0x30;
        CHECK(rh_got(&r[2 + i], &m, 2000) && rh_is_input(&m, i % 2 ? 2 : 0, 1, rep, (u32)(1 + i)));
    }
    sleep_ms(5);
    rh_bufs(r + 8, 1);
    sleep_ms(5);
    CHECK(!vq_done(RH_Q_EVT, r[8].head));                                         /* nothing else waits */
    rep[0] = 0x21;
    CHECK(lkl_dev_rawhid_input(2, rep, 3) == 0);
    CHECK(rh_got(&r[8], &m, 2000) && rh_is_input(&m, 2, 1, rep, 3));
    in_down();
    check_baseline("rawhid_plug_input");
}

/* Guest outputs reach lkl_dev_rawhid_next_output whole and in order; malformed or stale messages never do. */
static void test_rawhid_output(void)
{
    static struct lkl_rawhid_info a, b;
    struct sreq r[4];
    struct rhm m;
    u8 rep[LKL_RAWHID_REPORT_MAX], data[LKL_RAWHID_REPORT_MAX];
    u32 slot, len, i;
    u8 rtype;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", 60);
    rh_info(&b, 0x2009, "Pro Controller", 60);
    CHECK(lkl_dev_rawhid_plug(1, &a) == 0 && lkl_dev_rawhid_plug(3, &b) == 0);
    rh_bufs(r, 2);
    CHECK(rh_got(&r[0], &m, 2000) && rh_got(&r[1], &m, 2000));
    for (i = 0; i < sizeof(rep); i++)
        rep[i] = (u8)(i * 13 + 1);
    rh_out(1, 1, LKL_RAWHID_OUTPUT, rep, 49);
    rh_out(3, 1, LKL_RAWHID_FEATURE, rep + 5, 2);
    rh_out(1, 1, LKL_RAWHID_OUTPUT, rep, LKL_RAWHID_REPORT_MAX);
    {   /* the same message split over three readable descriptors */
        u8 msg[8 + 30] = { 4, 3, 1, 0, 30, 0, LKL_RAWHID_OUTPUT, 0 };

        memcpy(msg + 8, rep + 9, 30);
        rh_out_raw(msg, sizeof(msg), 3);
    }
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 1 && rtype == LKL_RAWHID_OUTPUT && len == 49 && memcmp(data, rep, 49) == 0);
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 3 && rtype == LKL_RAWHID_FEATURE && len == 2 && memcmp(data, rep + 5, 2) == 0);
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 1 && len == LKL_RAWHID_REPORT_MAX && memcmp(data, rep, len) == 0);
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 3 && len == 30 && memcmp(data, rep + 9, 30) == 0);
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    /* dropped: a stale generation, an unplugged slot, a bad slot, no data, too long, longer than the buffer, an input type, another message, a short header */
    rh_out(1, 3, LKL_RAWHID_OUTPUT, rep, 4);
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 4);
    rh_out(LKL_RAWHID_SLOTS, 1, LKL_RAWHID_OUTPUT, rep, 4);
    rh_out(1, 1, LKL_RAWHID_OUTPUT, rep, 0);
    {
        u8 big[8 + LKL_RAWHID_REPORT_MAX + 1] = { 4, 1, 1, 0, (LKL_RAWHID_REPORT_MAX + 1) & 0xff, (LKL_RAWHID_REPORT_MAX + 1) >> 8, LKL_RAWHID_OUTPUT, 0 };
        u8 lie[8 + 4] = { 4, 1, 1, 0, 200, 0, LKL_RAWHID_OUTPUT, 0 };
        u8 other[8 + 4] = { 3, 1, 1, 0, 4, 0, LKL_RAWHID_OUTPUT, 0 };

        rh_out_raw(big, sizeof(big), 1);
        rh_out_raw(lie, sizeof(lie), 1);
        rh_out_raw(other, sizeof(other), 1);
        rh_out_raw(lie, 5, 1);
    }
    rh_out(1, 1, 0, rep, 4);
    rh_out(1, 1, 3, rep, 4);
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    {   /* a full output queue drops what the guest writes next */
        for (i = 0; i < 40; i++) {
            rep[0] = (u8)i;
            rh_out(1, 1, LKL_RAWHID_OUTPUT, rep, 3);
        }
        for (i = 0; i < 32; i++)
            CHECK(rh_next(&slot, &rtype, data, &len) == 0 && data[0] == i && len == 3);
        CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    }
    in_down();
    check_baseline("rawhid_output");
}

/* Inputs beyond a slot's 32 are refused (ENOSPC) without touching the other slots; room comes back as the guest reads. */
static void test_rawhid_overflow(void)
{
    static struct lkl_rawhid_info a;
    struct sreq r[64];
    struct rhm m;
    u8 rep[4] = { 0x30 };
    int i;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", 40);
    CHECK(lkl_dev_rawhid_plug(0, &a) == 0 && lkl_dev_rawhid_plug(1, &a) == 0);
    for (i = 0; i < 40; i++) {
        rep[1] = (u8)i;
        CHECK(lkl_dev_rawhid_input(0, rep, 4) == (i < 32 ? 0 : LKL_ENOSPC));
    }
    rep[1] = 200;
    CHECK(lkl_dev_rawhid_input(1, rep, 4) == 0);
    rh_bufs(r, 2 + 33);
    CHECK(rh_got(&r[0], &m, 2000) && m.type == 1 && m.slot == 0);
    CHECK(rh_got(&r[1], &m, 2000) && m.type == 1 && m.slot == 1);
    for (i = 0; i < 32; i++) {
        rep[1] = (u8)i;
        CHECK(rh_got(&r[2 + i], &m, 2000) && rh_is_input(&m, 0, 1, rep, 4));
    }
    rep[1] = 200;
    CHECK(rh_got(&r[34], &m, 2000) && rh_is_input(&m, 1, 1, rep, 4));
    rep[1] = 77;
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    rh_bufs(r, 1);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_input(&m, 0, 1, rep, 4));
    in_down();
    check_baseline("rawhid_overflow");
}

/* Unplug while inputs and outputs are queued drops them; a plug + unplug the guest never saw is nothing; a replug is a new generation whose
 * device gets neither the old inputs nor the old device's outputs. */
static void test_rawhid_unplug_replug(void)
{
    static struct lkl_rawhid_info a, b;
    struct sreq r[16];
    struct rhm m;
    u8 rep[4] = { 0x30, 1, 2, 3 }, data[LKL_RAWHID_REPORT_MAX];
    u32 slot, len;
    u8 rtype;
    int i;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", 50);
    rh_info(&b, 0x2009, "Pro Controller", 70);
    CHECK(lkl_dev_rawhid_plug(0, &a) == 0 && lkl_dev_rawhid_plug(1, &b) == 0);
    rh_bufs(r, 2);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 0, 1, &a));
    CHECK(rh_got(&r[1], &m, 2000) && rh_is_plug(&m, 1, 1, &b));
    for (i = 0; i < 5; i++)
        CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 2);
    rh_out(1, 1, LKL_RAWHID_OUTPUT, rep, 3);
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 4);
    CHECK(lkl_dev_rawhid_unplug(0) == 0);
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == LKL_ENXIO);
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 1 && len == 3);      /* slot 1's output stays, slot 0's are gone */
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 2);                                      /* written to the unplugged device */
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    CHECK(lkl_dev_rawhid_plug(2, &a) == 0 && lkl_dev_rawhid_input(2, rep, 4) == 0 && lkl_dev_rawhid_unplug(2) == 0);    /* never seen by the guest */
    rh_bufs(r, 2);
    CHECK(rh_got(&r[0], &m, 2000) && m.type == 2 && m.slot == 0 && m.gen == 2 && m.len == 0);
    sleep_ms(10);
    CHECK(!vq_done(RH_Q_EVT, r[1].head));                                         /* no input of the old device, nothing for slot 2 */
    /* replug slot 0 with another controller, then an output of the old generation: dropped; the new one's: delivered */
    CHECK(lkl_dev_rawhid_plug(0, &b) == 0);
    CHECK(rh_got(&r[1], &m, 2000) && rh_is_plug(&m, 0, 3, &b));
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 2);
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    rh_out(0, 3, LKL_RAWHID_OUTPUT, rep, 2);
    CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == 0 && len == 2);
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    rh_bufs(r, 1);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_input(&m, 0, 3, rep, 4));
    /* unplug + replug before the guest looked: one PLUG of the newest generation, then only the new device's input */
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    CHECK(lkl_dev_rawhid_unplug(0) == 0 && lkl_dev_rawhid_plug(0, &a) == 0);
    rep[1] = 9;
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    rh_bufs(r, 3);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 0, 5, &a));
    CHECK(rh_got(&r[1], &m, 2000) && rh_is_input(&m, 0, 5, rep, 4));
    sleep_ms(10);
    CHECK(!vq_done(RH_Q_EVT, r[2].head));
    in_down();
    check_baseline("rawhid_unplug_replug");
}

/* Four controllers at once, each with its own descriptor and reports. */
static void test_rawhid_four(void)
{
    static struct lkl_rawhid_info in[LKL_RAWHID_SLOTS];
    struct sreq r[16];
    struct rhm m;
    u8 rep[8], data[LKL_RAWHID_REPORT_MAX];
    u32 s, slot, len;
    u8 rtype;

    rh_up();
    rh_drv_init();
    for (s = 0; s < LKL_RAWHID_SLOTS; s++) {
        char name[32];

        snprintf(name, sizeof(name), "Controller %u", s);
        rh_info(&in[s], (u16)(0x2000 + s), name, 30 + s);
        CHECK(lkl_dev_rawhid_plug(s, &in[s]) == 0);
    }
    rh_bufs(r, 2 * LKL_RAWHID_SLOTS);
    for (s = 0; s < LKL_RAWHID_SLOTS; s++)
        CHECK(rh_got(&r[s], &m, 2000) && rh_is_plug(&m, s, 1, &in[s]));
    for (s = 0; s < LKL_RAWHID_SLOTS; s++) {
        memset(rep, (int)s, sizeof(rep));
        CHECK(lkl_dev_rawhid_input(LKL_RAWHID_SLOTS - 1 - s, rep, 8) == 0);
    }
    for (s = 0; s < LKL_RAWHID_SLOTS; s++) {
        memset(rep, (int)s, sizeof(rep));
        CHECK(rh_got(&r[LKL_RAWHID_SLOTS + s], &m, 2000) && rh_is_input(&m, LKL_RAWHID_SLOTS - 1 - s, 1, rep, 8));
        rh_out((u8)s, 1, LKL_RAWHID_OUTPUT, rep, 1 + s);
    }
    for (s = 0; s < LKL_RAWHID_SLOTS; s++)
        CHECK(rh_next(&slot, &rtype, data, &len) == 0 && slot == s && len == 1 + s && data[0] == s);
    in_down();
    check_baseline("rawhid_four");
}

/* A guest reset forgets its buffers and the outputs it wrote; every plugged slot is announced to the new driver, queued inputs follow.
 * Under halt nothing is completed, and the teardown still goes through. */
static void test_rawhid_reset_halt(void)
{
    static struct lkl_rawhid_info a, b;
    struct sreq old[2], r[4];
    struct rhm m;
    u8 rep[4] = { 0x30, 5, 6, 7 }, data[LKL_RAWHID_REPORT_MAX];
    u32 slot, len;
    u8 rtype;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", 50);
    rh_info(&b, 0x2009, "Pro Controller", 70);
    CHECK(lkl_dev_rawhid_plug(0, &a) == 0 && lkl_dev_rawhid_plug(3, &b) == 0 && lkl_dev_rawhid_unplug(3) == 0);
    rh_bufs(r, 1);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 0, 1, &a));
    rh_out(0, 1, LKL_RAWHID_OUTPUT, rep, 2);
    rh_bufs(old, 2);
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    CHECK(rh_got(&old[0], &m, 2000) && rh_is_input(&m, 0, 1, rep, 4));
    rh_drv_init();                                                                /* status = 0: a new driver */
    CHECK(rh_next(&slot, &rtype, data, &len) == LKL_EAGAIN);
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    rh_bufs(r, 3);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 0, 1, &a));
    CHECK(rh_got(&r[1], &m, 2000) && rh_is_input(&m, 0, 1, rep, 4));
    sleep_ms(10);
    CHECK(!vq_done(RH_Q_EVT, r[2].head));                                         /* slot 3 is unplugged: nothing to announce */
    lkl_host_dead_nounwind(7);
    CHECK(lkl_dev_rawhid_input(0, rep, 4) == 0);
    sleep_ms(20);
    CHECK(!vq_done(RH_Q_EVT, r[2].head));
    in_down();
    lkl_host_dead_clear();
    check_baseline("rawhid_reset_halt");
}

/* The host reads outputs on one thread while the guest writes them on another: every output arrives once, whole, in order. */
struct rh_conc { int stop; u32 got; int bad; };
static void *rh_reader(void *p)
{
    struct rh_conc *c = p;
    u8 data[LKL_RAWHID_REPORT_MAX];
    u32 slot, len;
    u8 rtype;

    for (;;) {
        if (rh_next(&slot, &rtype, data, &len) == 0) {
            if (slot != 2 || rtype != LKL_RAWHID_OUTPUT || len != 64 || data[0] != (u8)c->got || data[63] != (u8)c->got)
                c->bad++;
            __atomic_add_fetch(&c->got, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        if (__atomic_load_n(&c->stop, __ATOMIC_SEQ_CST))      /* every output was completed before stop: the queue is empty */
            break;
        usleep(50);
    }
    return NULL;
}

static void test_rawhid_concurrent(void)
{
    static struct lkl_rawhid_info a;
    struct rh_conc c = { 0, 0, 0 };
    pthread_t t;
    struct sreq r[4];
    struct rhm m;
    u8 rep[64];
    u32 i;

    rh_up();
    rh_drv_init();
    rh_info(&a, 0x2019, "N64 Controller", 50);
    CHECK(lkl_dev_rawhid_plug(2, &a) == 0);
    rh_bufs(r, 1);
    CHECK(rh_got(&r[0], &m, 2000) && rh_is_plug(&m, 2, 1, &a));
    pthread_create(&t, NULL, rh_reader, &c);
    for (i = 0; i < 2000; i++) {
        while (i - __atomic_load_n(&c.got, __ATOMIC_SEQ_CST) >= 16)              /* stay below the queue: dropping is tested elsewhere */
            usleep(20);
        memset(rep, (int)(u8)i, sizeof(rep));
        rh_out(2, 1, LKL_RAWHID_OUTPUT, rep, sizeof(rep));
    }
    __atomic_store_n(&c.stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(t, NULL);
    CHECK(c.got == 2000 && c.bad == 0);
    in_down();
    check_baseline("rawhid_concurrent");
}
