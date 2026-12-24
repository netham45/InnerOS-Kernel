/* core_snd_host_driver.inc - the guest side (a virtio-mmio driver for virtio-snd: four queues, descriptor chains of any shape, request helpers, bring-up/tear-down).  A piece of
 * tests/core_snd_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 3: the guest side
 * ============================================================================================================================================================ */

static struct lkl_kimports ki2;                    /* what the device sees (the host layer keeps the mock page table of `ki`) */
static struct lkl_kabi kabi2;                      /* a private copy for the device: the tests edit it while host threads read `kabi` */
#define RAM_BYTES (80ul << 20)
static unsigned char *g_ram;
static unsigned long g_ram_off;
static unsigned long g_mmio;                      /* mmio base of the sound device */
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

/* a wrapping scratch arena for control request buffers (a request is complete long before the arena wraps) */
#define SCRATCH_BYTES (4ul << 20)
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

/* a bump arena for tx data: a pending buffer is read by the device until it completes, so nothing here is ever recycled before the test ends */
#define TXARENA_BYTES (40ul << 20)
static unsigned char *g_txarena;
static unsigned long g_txarena_off;
static void *txarena(unsigned long n)
{
    void *p;

    g_txarena_off = (g_txarena_off + 63) & ~63ul;
    if (g_txarena_off + n > TXARENA_BYTES)
        abort();
    p = g_txarena + g_txarena_off;
    g_txarena_off += n;
    return p;
}

/* virtio-mmio registers */
#define R_MAGIC 0x000
#define R_VERSION 0x004
#define R_DEVICE_ID 0x008
#define R_VENDOR 0x00c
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
#define R_CONFIG 0x100

static int mmio_rc(u32 off, void *v, int size, int write)
{
    return lkl_dev_iomem_access((const volatile void *)(g_mmio + off), v, size, write);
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
#define VQ_NUM 256
#define NQ 4
struct vq {
    struct vdesc *desc;
    u16 *avail;                                   /* flags, idx, ring[], used_event */
    u8 *used;                                     /* flags(2), idx(2), ring[]{id,len}, avail_event */
    u16 avail_idx, last_used;
    int event_idx;                                /* use the driver's split-ring notification rule */
    int cursor;                                   /* descriptors are taken round robin: a head is not reused while a test still looks at its completion */
    u8 busy[VQ_NUM];
    u16 chain_n[VQ_NUM];
    int done[VQ_NUM];
    u32 done_len[VQ_NUM];
    int order[8192], norder;                      /* heads in completion order */
};
static struct vq g_vq[NQ];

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

    for (i = 0; i < VQ_NUM && k < n; i++) {
        int c = (v->cursor + i) % VQ_NUM;

        if (!v->busy[c])
            idx[k++] = c;
    }
    if (k < n || n == 0)
        return -1;
    v->cursor = (idx[k - 1] + 1) % VQ_NUM;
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
    if (v->event_idx) {
        u16 event;

        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        event = __atomic_load_n((u16 *)(v->used + 4 + 8 * VQ_NUM), __ATOMIC_RELAXED);
        if ((u16)(v->avail_idx - event - 1) == 0)
            mmio_w(R_QUEUE_NOTIFY, (u32)q);
    } else {
        mmio_w(R_QUEUE_NOTIFY, (u32)q);
    }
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
        v->done_len[id] = len;
        if (v->norder < 8192)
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

/* ---- virtio-snd requests ------------------------------------------------------------------------------------------------------------------------------------- */
#define VC_JACK_INFO 1u
#define VC_JACK_REMAP 2u
#define VC_PCM_INFO 0x100u
#define VC_SET_PARAMS 0x101u
#define VC_PREPARE 0x102u
#define VC_RELEASE 0x103u
#define VC_START 0x104u
#define VC_STOP 0x105u
#define VC_CHMAP_INFO 0x200u
#define VS_OK 0x8000u
#define VS_BAD 0x8001u
#define VS_NOTSUPP 0x8002u
#define VS_IOERR 0x8003u
#define VEV_XRUN 0x1101u
#define Q_CTL 0
#define Q_EVT 1
#define Q_TX 2
#define Q_RX 3

struct sreq { int head; int q; u8 *in; u32 in_cap; };

/* Post a request: `out` split into `so` descriptors (device-readable), then a device-writable area of `cap` bytes split into `si` descriptors (0 = none), prefilled with 0xa5. */
static struct sreq sreq_post(int q, const void *out, u32 outlen, u32 cap, int so, int si)
{
    struct sreq r = { -1, q, NULL, cap };
    struct seg segs[300];
    u8 *o = scratch(outlen + 8);
    u32 off = 0;
    int n = 0, k;

    if (outlen)
        memcpy(o, out, outlen);
    if (so < 1)
        so = 1;
    if ((u32)so > outlen)
        so = outlen ? (int)outlen : 0;
    for (k = 0; k < so; k++) {
        u32 len = k == so - 1 ? outlen - off : outlen / (u32)so;

        segs[n].p = o + off;
        segs[n].len = len;
        segs[n].write = 0;
        off += len;
        n++;
    }
    if (cap) {
        u8 *in = scratch(cap + 8);

        memset(in, 0xa5, cap);
        r.in = in;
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
    r.head = vq_post(q, segs, n);
    return r;
}

static int sreq_wait(const struct sreq *r, u32 *used, int timeout_ms)
{
    return r->head < 0 ? -1 : vq_wait(r->q, r->head, used, timeout_ms);
}

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }

/* A synchronous control request: returns the status word (0 = no completion / no status), *used_out the used length. */
static u32 ctl_sync_shape(const void *req, u32 reqlen, u32 cap, int so, int si, u32 *used_out, struct sreq *rq)
{
    struct sreq r = sreq_post(Q_CTL, req, reqlen, cap, so, si);
    u32 used = 0;

    if (sreq_wait(&r, &used, 8000) != 0)
        return 0;
    if (used_out)
        *used_out = used;
    if (rq)
        *rq = r;
    return cap >= 4 ? rd32(r.in) : 0;
}
static u32 ctl_sync(const void *req, u32 reqlen, u32 cap)
{
    return ctl_sync_shape(req, reqlen, cap, 1, 1, NULL, NULL);
}

static u32 c_simple(u32 code, u32 sid)
{
    u32 r[2] = { code, sid };

    return ctl_sync(r, 8, 4);
}
#define c_prepare() c_simple(VC_PREPARE, 0)
#define c_start_now() c_simple(VC_START, 0)     /* the answer alone: the stream is set up behind it */
static u32 c_start(void);
#define c_stop() c_simple(VC_STOP, 0)
#define c_release() c_simple(VC_RELEASE, 0)

static u32 c_params(u32 buffer, u32 period, u32 features, u8 ch, u8 fmt, u8 rate)
{
    struct { u32 code, sid, buffer, period, features; u8 ch, fmt, rate, pad; } __attribute__((packed)) p;

    memset(&p, 0, sizeof(p));
    p.code = VC_SET_PARAMS;
    p.sid = 0;
    p.buffer = buffer;
    p.period = period;
    p.features = features;
    p.ch = ch;
    p.fmt = fmt;
    p.rate = rate;
    return ctl_sync(&p, sizeof(p), 4);
}
#define DEF_PERIOD 4096u
#define DEF_BUFFER (4096u * 8)                    /* the stream gets tlength = half: 16384, the credit of its creation; the guest-ahead cap is buffer - period */
static u32 c_params_def(void) { return c_params(DEF_BUFFER, DEF_PERIOD, 1u << 4, 2, 5, 7); }

/* PCM_INFO / JACK_INFO / CHMAP_INFO queries: the in area is `cap` bytes; returns the status and the in bytes through *resp */
static u32 c_query(u32 code, u32 start, u32 count, u32 size, u32 cap, struct sreq *resp, u32 *used)
{
    u32 q[4] = { code, start, count, size };

    return ctl_sync_shape(q, 16, cap, 1, 2, used, resp);
}

/* ---- tx data ----------------------------------------------------------------------------------------------------------------------------------------------------- */
static u8 *g_exp;                                  /* everything the tests expect the server to receive, in order */
static u64 g_exp_len;
static u64 g_gen_pos;

static u8 gen_byte(u64 pos) { return (u8)(pos * 131u + (pos >> 8) * 7u + (pos >> 17) + 3u); }

/* A tx buffer of `len` generated PCM bytes (a continuing stream): `so` out descriptors for the PCM (the stream id header is its own descriptor), the status in `si` descriptors.
 * The bytes are appended to g_exp when `expect` is set. */
static struct sreq tx_post_ex(u32 sid, u32 len, int so, int si, int expect)
{
    struct sreq r = { -1, Q_TX, NULL, 8 };
    struct seg segs[300];
    u32 *hdr = txarena(8);
    u8 *data = txarena(len + 8), *st = txarena(16);
    u32 i, off = 0;
    int n = 0, k;

    *hdr = sid;
    for (i = 0; i < len; i++)
        data[i] = gen_byte(g_gen_pos + i);
    if (expect) {
        memcpy(g_exp + g_exp_len, data, len);
        g_exp_len += len;
    }
    g_gen_pos += len;
    memset(st, 0xa5, 8);
    segs[n].p = hdr;
    segs[n].len = 4;
    segs[n].write = 0;
    n++;
    if (so < 1)
        so = 1;
    if ((u32)so > len)
        so = len ? (int)len : 0;
    for (k = 0; k < so; k++) {
        u32 l = k == so - 1 ? len - off : len / (u32)so;

        segs[n].p = data + off;
        segs[n].len = l;
        segs[n].write = 0;
        off += l;
        n++;
    }
    if (si < 1)
        si = 1;
    off = 0;
    for (k = 0; k < si; k++) {
        u32 l = k == si - 1 ? 8 - off : 8 / (u32)si;

        segs[n].p = st + off;
        segs[n].len = l;
        segs[n].write = 1;
        off += l;
        n++;
    }
    r.in = st;
    r.head = vq_post(Q_TX, segs, n);
    return r;
}
static struct sreq tx_post(u32 len) { return tx_post_ex(0, len, 1, 1, 1); }
/* the status and latency of a completed tx buffer */
static u32 tx_status(const struct sreq *r, u32 *lat)
{
    if (lat)
        *lat = rd32(r->in + 4);
    return rd32(r->in);
}
static int tx_wait(const struct sreq *r, u32 *status, u32 *lat, int ms)
{
    u32 used;

    if (sreq_wait(r, &used, ms) != 0)
        return -1;
    *status = tx_status(r, lat);
    return used == 8 ? 0 : 1;
}

/* eventq buffers */
static struct sreq ev_post(void)
{
    struct sreq r = { -1, Q_EVT, NULL, 8 };
    struct seg s;
    u8 *b = scratch(16);

    memset(b, 0xa5, 8);
    s.p = b;
    s.len = 8;
    s.write = 1;
    r.in = b;
    r.head = vq_post(Q_EVT, &s, 1);
    return r;
}

static struct lkl_snd_stats gs(void)
{
    struct lkl_snd_stats s;

    lkl_dev_snd_stats(&s);
    return s;
}

/* START, then wait until a stream setup it began has ended: VS_IOERR (and the guest stopped again) when it failed. */
static u32 c_start(void)
{
    const struct lkl_snd_stats a = gs();
    const u32 r = c_start_now();
    int i;

    if (r != VS_OK || gs().pa_connects == a.pa_connects)
        return r;
    for (i = 0; i < 8000; i++) {
        const struct lkl_snd_stats b = gs();

        if (b.pa_streams_created > a.pa_streams_created)
            return r;
        if (b.pa_connect_failures > a.pa_connect_failures) {
            (void)c_stop();
            return VS_IOERR;
        }
        usleep(1000);
    }
    return r;
}
static int g_wait_off;
static u64 g_wait_min;
static int wf_stat64(void) { struct lkl_snd_stats s = gs(); u64 v; memcpy(&v, (char *)&s + g_wait_off, 8); return v >= g_wait_min; }
#define WAIT_STAT(field, min, ms) (g_wait_off = (int)offsetof(struct lkl_snd_stats, field), g_wait_min = (min), wait_for(wf_stat64, (ms)))

/* ---- the device under test ---------------------------------------------------------------------------------------------------------------------------- */
struct scfg { u32 io_ms; u32 flags; int server; };
static char g_dir[64];
static char g_sock_name[104] = "pulse/native";                  /* the server socket relative to g_dirfd */
#define MOCK_SLACK 24
static int g_baseline_fds, g_baseline_mock;
static int g_added;

static int parse_mmio(void)
{
    const char *s = strstr(lkl_dev_virtio_devs, "virtio_mmio.device=");
    unsigned long a;

    if (s == NULL)
        return -1;
    s = strstr(s, "@0x");
    if (s == NULL)
        return -1;
    a = strtoul(s + 3, NULL, 16);
    g_mmio = a;
    return 0;
}

static void drv_init(void)
{
    u32 f_lo, f_hi;

    CHECK(mmio_r(R_MAGIC) == 0x74726976 && mmio_r(R_VERSION) == 2 && mmio_r(R_DEVICE_ID) == 25 && mmio_r(R_VENDOR) == 0);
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
    {
        int q;

        for (q = 0; q < NQ; q++)
            vq_setup(q);
    }
    mmio_w(R_STATUS, 15);
}

static struct lkl_snd_cfg mkcfg(const struct scfg *sc)
{
    struct lkl_snd_cfg cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.flags = sc->flags;
    cfg.dirfd = g_dirfd;
    cfg.io_timeout_ms = sc->io_ms;
    snprintf(cfg.socket_name, sizeof(cfg.socket_name), "%s", g_sock_name);
    return cfg;
}

/* Bring the device up: the server is started first when sc->server.  Returns the lkl_dev_snd_add result; the driver is initialised when it is 0. */
static int snd_up(const struct scfg *sc)
{
    struct lkl_snd_cfg cfg = mkcfg(sc);
    int err, id = -1;

    g_ram_off = 0;
    g_scratch = ram_alloc(SCRATCH_BYTES, 4096);
    g_scratch_off = 0;
    g_txarena = ram_alloc(TXARENA_BYTES, 4096);
    g_txarena_off = 0;
    g_exp_len = 0;
    g_gen_pos = 0;
    srv_free_log();
    if (sc->server && !S.running)
        CHECK(srv_start(g_dir) == 0);
    CHECK(lkl_dev_init(&ki2, &kabi2, &lkl_core_host_ops) == 0);
    err = lkl_dev_snd_add(&cfg, &id);
    g_added = err == 0;
    if (err == 0) {
        CHECK(id == 0 && parse_mmio() == 0);
        drv_init();
    }
    return err;
}

static void snd_down(void)
{
    lkl_dev_fini();
    g_added = 0;
    memset(g_vq, 0, sizeof(g_vq));
}

/* ---- a scaled clock for the device: virtual time = real time * scale (the device's nanouptime import and its timed waits, extern snd_test_time_scale, run on it): a minute of
 * playback in a few real seconds.  Change the scale only while the device is down. -------------------------------------------------------------------------------------------- */
extern unsigned snd_test_time_scale;
static pthread_mutex_t g_clk_mu = PTHREAD_MUTEX_INITIALIZER;
static long long g_clk_base_real, g_clk_base_virt;
static unsigned g_clk_scale = 1;
static long long vnow_ns(void)
{
    long long r = now_ns(), v;

    pthread_mutex_lock(&g_clk_mu);
    v = g_clk_base_virt + (r - g_clk_base_real) * (long long)g_clk_scale;
    pthread_mutex_unlock(&g_clk_mu);
    return v;
}
static void m_nanouptime(void *ts)
{
    long long v = vnow_ns();

    ((long long *)ts)[0] = v / 1000000000ll;
    ((long long *)ts)[1] = v % 1000000000ll;
}
static void clock_scale(unsigned k)
{
    long long v = vnow_ns();

    pthread_mutex_lock(&g_clk_mu);
    g_clk_base_virt = v;
    g_clk_base_real = now_ns();
    g_clk_scale = k;
    pthread_mutex_unlock(&g_clk_mu);
    snd_test_time_scale = k;
}
/* the real time at which the virtual clock reads `v` */
static long long vreal_ns(long long v)
{
    long long r;

    pthread_mutex_lock(&g_clk_mu);
    r = g_clk_base_real + (v - g_clk_base_virt) / (long long)g_clk_scale;
    pthread_mutex_unlock(&g_clk_mu);
    return r;
}

static int g_leak_checks;

/* exact accounting of everything the dev layer allocates through the host operations table (dev_alloc, queue mutexes): all of it must be freed after every stop */
static void *(*real_mem_alloc)(unsigned long);
static void (*real_mem_free)(void *);
static struct lkl_mutex *(*real_mutex_alloc)(int);
static void (*real_mutex_free)(struct lkl_mutex *);
static long g_dev_live;
static void *w_mem_alloc(unsigned long n)
{
    void *p = real_mem_alloc(n);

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
/* After everything is down: no descriptor, file reference, mbuf or allocation outlives the test. */
static void check_baseline(const char *what)
{
    int fds;
    struct lkl_snd_stats s;

    srv_stop();
    srv_kill_all();
    CHECK(__atomic_load_n(&files_live, __ATOMIC_SEQ_CST) == 0);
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
    s = gs();
    CHECK(s.native_fds == 0 && s.nthreads == 0 && s.streams_live == 0);
    g_leak_checks++;
}

/* END_OF_PART_3 */
