/*
 * ps5_bthid.c - a gamepad that is paired to the PS5 and that Sony's kernel drops (a Nintendo pad, any unlicensed one) is read here
 * and handed to the guest as a raw HID device.
 *
 * What Sony does (kernel 10.60; offsets are raw, the 13.60 code is the same shape):
 *   - the Bluetooth HID layer (CreateDeviceBt, 0xb57810) takes every HID device, but its pad class keeps a non-Sony one only when the
 *     descriptor has the licensed-controller feature report (0xbaa860); a device left with no collection is not put in the layer's table
 *     and nothing ever takes its reports.  The Bluetooth stack keeps the link.
 *   - reports move in transfers the owner queues on the stack by Bluetooth address (0x856570): type 0 takes the next interrupt-channel
 *     input report, type 1 sends an output report.  The stack fills the oldest queued input transfer, writes the received length over
 *     the transfer's length field (after unlinking it) and calls the transfer's callback only if it is nonzero.
 *
 * So nothing of Sony's is patched or hooked: this poller lists the stack's devices, takes those Sony's table does not hold, queues
 * transfers with NO callback and polls their length fields.  Sony's devices are never submitted to, so their path is untouched.
 *
 * Lifetime.  A queued transfer belongs to the stack until it completes, and there is no call that takes one back.  Transfers and buffers
 * are therefore kernel memory that is never freed: after a halt the stack can still write into them, harmlessly.  No code of ours is
 * ever called by Sony.  A block of transfers is bound to one Bluetooth address for the life of the core, so a transfer can never be
 * queued on two devices; queueing one that is still queued is refused by the stack (BT_QUEUED).
 *
 * Context.  Everything runs on the one poller thread; it holds no Linux CPU.  Every Sony entry takes the stack's or the HID layer's own
 * sleep lock and returns; the HID layer's lock is held only to compare the 32 table entries.
 */
#include "ps5_bthid.h"
#include "ps5_fw.h"
#include "../../dev/lkl_rawhid.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...);            /* the core log ring */

#define BT_DEVICES      32
#define BT_RECORD       0x100
#define BT_F_HID        0x40u           /* record flags (0x0c): the device has HID service data */
#define BT_QUEUED       0x802f090f      /* submit: this transfer is already on the queue */
#define VENDOR_SONY     0x054c
#define CAP             1024u           /* every input buffer; a length of CAP means "still queued" (a report is smaller) */
#define N_IN            8u
#define N_OUT           8u
#define SCAN_MS         500u
#define SETTLE_MS       2000u           /* seen this long without Sony's layer taking it: it was dropped */
#define BUS_BLUETOOTH_  5u

struct bt_xfer {                        /* the stack's transfer record */
    lkl_u64 next, prev;
    lkl_u8 type, request;
    lkl_u16 status;
    lkl_u32 pad;
    lkl_u8 *buf;
    volatile lkl_u64 len;
    lkl_u64 callback;                   /* always 0 */
    lkl_u64 arg[2];
};
_Static_assert(__builtin_offsetof(struct bt_xfer, type) == 0x10 && __builtin_offsetof(struct bt_xfer, buf) == 0x18 &&
               __builtin_offsetof(struct bt_xfer, len) == 0x20 && __builtin_offsetof(struct bt_xfer, callback) == 0x28 &&
               sizeof(struct bt_xfer) == 0x40, "Sony's transfer record");

struct block {                          /* never freed; bound to `addr` */
    struct bt_xfer in[N_IN], out[N_OUT];
    lkl_u8 in_buf[N_IN][CAP], out_buf[N_OUT][CAP];
};

struct pad {
    lkl_u64 addr;                       /* the block's owner, 0 = no block yet */
    struct block *b;
    int live;                           /* plugged into the guest */
    lkl_u8 fifo[N_IN];                  /* input transfers in the order they were queued */
    lkl_u32 out_next;
};

struct seen { lkl_u64 addr, since; int verdict; };      /* 0 = settling, 1 = decided (claimed, or refused and said so) */

static const struct ps5_bthid_env *g_env;
static struct ps5_bthid_env g_fw_env;
static struct pad g_pad[LKL_RAWHID_SLOTS];
static struct seen g_seen[BT_DEVICES];
static lkl_u64 g_last_scan;
static int g_scanned;
static struct { lkl_u32 slot, len, have; lkl_u8 type, data[LKL_RAWHID_REPORT_MAX]; } g_out;
static lkl_u8 g_records[BT_DEVICES][BT_RECORD];
static struct lkl_rawhid_info g_info;
static lkl_thread_t g_thread;
static lkl_u32 g_stop;

static lkl_u16 rd16(const lkl_u8 *p) { return (lkl_u16)(p[0] | p[1] << 8); }
static lkl_u32 rd32(const lkl_u8 *p) { return (lkl_u32)rd16(p) | (lkl_u32)rd16(p + 2) << 16; }
static lkl_u64 rd64(const lkl_u8 *p) { return (lkl_u64)rd32(p) | (lkl_u64)rd32(p + 4) << 32; }
static unsigned tail(lkl_u64 addr) { return (unsigned)(addr & 0xffffu); }       /* enough to tell pads apart in the log */

void ps5_bthid_set_env(const struct ps5_bthid_env *env)
{
    unsigned i;

    g_env = env;
    for (i = 0; i < LKL_RAWHID_SLOTS; i++)
        g_pad[i] = (struct pad){ 0 };
    for (i = 0; i < BT_DEVICES; i++)
        g_seen[i] = (struct seen){ 0 };
    g_scanned = 0;
    g_out.have = 0;
}

void ps5_bthid_bind(const struct ps5_bases *b)
{
    g_fw_env.device_list = (int (*)(ps5_u64, void *, int, int))ps5_fw_text(PS5_FW_PS5_FUNC_BT_DEVICE_LIST, b);
    g_fw_env.conn_state = (int (*)(ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_BT_CONN_STATE, b);
    g_fw_env.descriptor = (int (*)(ps5_u64, void *, int))ps5_fw_text(PS5_FW_PS5_FUNC_BT_HID_DESCRIPTOR, b);
    g_fw_env.submit = (int (*)(ps5_u64, void *))ps5_fw_text(PS5_FW_PS5_FUNC_BT_HID_SUBMIT, b);
    g_fw_env.hid_lock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_LOCK, b);
    g_fw_env.hid_unlock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_UNLOCK, b);
    g_fw_env.hid_table = (void *const *)ps5_fw_text(PS5_FW_PS5_DATA_HID_BT_TABLE, b);
    g_fw_env.alloc = lkl_host_alloc_forever;
    ps5_bthid_set_env(&g_fw_env);
}

/* Does Sony's HID layer own this address? */
static int sony_has(lkl_u64 addr)
{
    int i, found = 0;

    g_env->hid_lock();
    for (i = 0; i < BT_DEVICES && !found; i++) {
        const lkl_u8 *d = g_env->hid_table[i];

        found = d != 0 && *(const volatile lkl_u32 *)d == 2u && *(const volatile lkl_u64 *)(d + 8) == addr;
    }
    g_env->hid_unlock();
    return found;
}

/* A joystick, gamepad or multi-axis application collection.  Short items only move the global usage page and the local usage. */
static int is_gamepad(const lkl_u8 *d, lkl_u32 n)
{
    lkl_u32 i = 0, page = 0, usage = 0, depth = 0;

    while (i < n) {
        const lkl_u8 item = d[i];
        lkl_u32 size = item & 3u, value = 0, k;

        if (item == 0xfe) {                                     /* long item: size, tag, data */
            if (i + 1u >= n)
                return 0;
            i += 3u + d[i + 1u];
            continue;
        }
        if (size == 3u)
            size = 4u;
        if (size > n - i - 1u)
            return 0;
        for (k = 0; k < size; k++)
            value |= (lkl_u32)d[i + 1u + k] << (8u * k);
        switch (item & 0xfcu) {
        case 0x04: page = value; break;                         /* usage page */
        case 0x08: if (usage == 0) usage = value; break;        /* usage (the first names the collection) */
        case 0xa0:                                              /* collection */
            if (depth == 0 && value == 1u && page == 1u && (usage == 4u || usage == 5u || usage == 8u))
                return 1;
            depth++;
            usage = 0;
            break;
        case 0xc0: if (depth) depth--; usage = 0; break;        /* end collection */
        case 0x80: case 0x90: case 0xb0: usage = 0; break;      /* main items end the local state */
        default: break;
        }
        i += 1u + size;
    }
    return 0;
}

/* Queue a transfer.  0 = it is on the queue now. */
static int submit(const struct pad *p, struct bt_xfer *x)
{
    const int rc = g_env->submit(p->addr, x);

    return rc == 0 || rc == (int)BT_QUEUED ? 0 : rc;
}

static void drop_pad(struct pad *p, const char *why, int rc)
{
    const unsigned slot = (unsigned)(p - g_pad);

    (void)lkl_dev_rawhid_unplug(slot);
    p->live = 0;
    if (g_out.have && g_out.slot == slot)
        g_out.have = 0;
    lkl_printf("bthid: %04x: removed from the guest (%s, rc=%x)\n", tail(p->addr), why, (unsigned)rc);
}

static struct pad *pad_of(lkl_u64 addr)
{
    unsigned i;

    for (i = 0; i < LKL_RAWHID_SLOTS; i++)
        if (g_pad[i].addr == addr)
            return &g_pad[i];
    return 0;
}

/* The pad's block: its own from before, else a slot that never had one.  A block never changes its address. */
static struct pad *pad_for(lkl_u64 addr)
{
    struct pad *p = pad_of(addr);
    unsigned i;

    if (p != 0)
        return p;
    p = pad_of(0);
    if (p == 0)
        return 0;
    p->b = g_env->alloc(sizeof(*p->b));
    if (p->b == 0)
        return 0;
    for (i = 0; i < N_IN; i++) {
        p->b->in[i] = (struct bt_xfer){ .type = 0, .buf = p->b->in_buf[i], .len = CAP };
        p->fifo[i] = (lkl_u8)i;
    }
    for (i = 0; i < N_OUT; i++)
        p->b->out[i] = (struct bt_xfer){ .type = 1, .buf = p->b->out_buf[i] };
    p->addr = addr;
    return p;
}

/* A dropped device that has settled: give it to the guest if it is a gamepad. */
static void claim(lkl_u64 addr, const lkl_u8 *rec)
{
    const unsigned vendor = rd16(rec + 0x14), product = rd16(rec + 0x16);
    struct pad *p;
    unsigned i;
    int n, rc;

    n = g_env->descriptor(addr, g_info.rdesc, LKL_RAWHID_RDESC_MAX);
    if (n <= 0 || n > (int)LKL_RAWHID_RDESC_MAX) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, no report descriptor (rc=%x)\n", tail(addr), vendor, product, (unsigned)n);
        return;
    }
    if (!is_gamepad(g_info.rdesc, (lkl_u32)n)) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, not a gamepad (descriptor %d bytes)\n", tail(addr), vendor, product, n);
        return;
    }
    p = pad_for(addr);
    if (p == 0) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, no free block (%u controllers per boot)\n", tail(addr), vendor, product, LKL_RAWHID_SLOTS);
        return;
    }
    g_info.bus = BUS_BLUETOOTH_;
    g_info.vendor = (lkl_u16)vendor;
    g_info.product = (lkl_u16)product;
    g_info.version = rd16(rec + 0x18);
    g_info.rdesc_len = (lkl_u32)n;
    for (i = 0; i + 1u < LKL_RAWHID_NAME_MAX && i < BT_RECORD - 0x20u && rec[0x20 + i] != 0; i++)
        g_info.name[i] = (char)rec[0x20 + i];
    g_info.name[i] = 0;
    rc = lkl_dev_rawhid_plug((lkl_u32)(p - g_pad), &g_info);
    if (rc != 0) {
        lkl_printf("bthid: %04x %04x:%04x: the guest device refused it (%d)\n", tail(addr), vendor, product, rc);
        return;
    }
    p->live = 1;
    for (i = 0; i < N_IN; i++) {
        struct bt_xfer *x = &p->b->in[p->fifo[i]];

        if (x->len != CAP)              /* completed earlier: it is ours again.  Still CAP = never completed, maybe still queued. */
            x->len = CAP;
        rc = submit(p, x);
        if (rc != 0) {
            drop_pad(p, "input transfer refused", rc);
            return;
        }
    }
    lkl_printf("bthid: %04x %04x:%04x '%s' descriptor %d bytes: given to the guest\n", tail(addr), vendor, product, g_info.name, n);
}

static void scan(lkl_u64 now)
{
    lkl_u8 present[BT_DEVICES] = { 0 }, live[LKL_RAWHID_SLOTS] = { 0 };
    int n, i;
    unsigned k;

    n = g_env->device_list(0, g_records, BT_DEVICES, 0);
    if (n < 0)
        n = 0;                          /* no stack, or no device at all */
    if (n > BT_DEVICES)
        n = BT_DEVICES;
    for (i = 0; i < n; i++) {
        const lkl_u8 *rec = g_records[i];
        const lkl_u64 addr = rd64(rec);
        const unsigned vendor = rd16(rec + 0x14), product = rd16(rec + 0x16);
        struct seen *s = 0, *free_s = 0;
        struct pad *p;
        int state;

        if (addr == 0 || (rd32(rec + 0x0c) & BT_F_HID) == 0 || vendor == 0 || vendor == VENDOR_SONY || product == 0x0e45 || product == 0x0e46)
            continue;                   /* Sony's own controllers are Sony's */
        state = g_env->conn_state(addr);
        if (state != 3 && state != 5 && state != 6)
            continue;                   /* paired, not connected */
        for (k = 0; k < BT_DEVICES; k++) {
            if (g_seen[k].addr == addr)
                s = &g_seen[k];
            else if (g_seen[k].addr == 0 && free_s == 0)
                free_s = &g_seen[k];
        }
        if (s == 0) {
            if (free_s == 0)
                continue;
            s = free_s;
            *s = (struct seen){ addr, now, 0 };
        }
        present[s - g_seen] = 1;
        p = pad_of(addr);
        if (p != 0 && p->live) {
            if (sony_has(addr))
                drop_pad(p, "Sony's HID layer took it", 0);
            else
                live[p - g_pad] = 1;
            continue;
        }
        if (s->verdict || now - s->since < SETTLE_MS)
            continue;
        s->verdict = 1;
        if (sony_has(addr))
            lkl_printf("bthid: %04x %04x:%04x: left to the PS5 (its HID layer has it)\n", tail(addr), vendor, product);
        else
            claim(addr, rec);
        if ((p = pad_of(addr)) != 0 && p->live)
            live[p - g_pad] = 1;
    }
    for (k = 0; k < BT_DEVICES; k++)
        if (!present[k])
            g_seen[k] = (struct seen){ 0 };     /* gone: judge it afresh when it returns */
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        if (g_pad[k].live && !live[k])
            drop_pad(&g_pad[k], "disconnected", 0);
}

static void pump_input(struct pad *p)
{
    const unsigned slot = (unsigned)(p - g_pad);
    lkl_u8 order[N_IN], done[N_IN];
    unsigned i, keep = 0, ndone = 0;

    for (i = 0; i < N_IN; i++) {
        if (p->b->in[p->fifo[i]].len == CAP)
            order[keep++] = p->fifo[i];
        else
            done[ndone++] = p->fifo[i];
    }
    for (i = 0; i < ndone; i++) {
        struct bt_xfer *x = &p->b->in[done[i]];
        const lkl_u64 len = x->len;
        int rc;

        __atomic_thread_fence(__ATOMIC_ACQUIRE);        /* the stack wrote the bytes before the length */
        if (len != 0 && len <= LKL_RAWHID_REPORT_MAX)
            (void)lkl_dev_rawhid_input(slot, x->buf, (lkl_u32)len);     /* a guest that does not read drops reports */
        x->len = CAP;
        order[keep + i] = done[i];
        rc = submit(p, x);
        if (rc != 0) {
            x->len = 0;                 /* not queued */
            drop_pad(p, "input transfer refused", rc);
            return;
        }
    }
    for (i = 0; i < N_IN; i++)
        p->fifo[i] = order[i];
}

static void pump_output(void)
{
    struct pad *p;
    unsigned i;

    for (;;) {
        if (!g_out.have) {
            if (lkl_dev_rawhid_next_output(&g_out.slot, &g_out.type, g_out.data, &g_out.len) != 0)
                return;
            g_out.have = 1;
        }
        p = g_out.slot < LKL_RAWHID_SLOTS ? &g_pad[g_out.slot] : 0;
        if (p == 0 || !p->live || g_out.type != LKL_RAWHID_OUTPUT || g_out.len == 0 || g_out.len > LKL_RAWHID_REPORT_MAX) {
            if (p != 0 && p->live && g_out.type != LKL_RAWHID_OUTPUT)
                lkl_printf("bthid: %04x: feature report %x not sent (not supported)\n", tail(p->addr), g_out.data[0]);
            g_out.have = 0;
            continue;
        }
        /* The stack clears a transfer's links when it is done with it; until then its buffer is the stack's. */
        for (i = 0; i < N_OUT && __atomic_load_n(&p->b->out[(p->out_next + i) % N_OUT].next, __ATOMIC_ACQUIRE) != 0; i++)
            ;
        if (i == N_OUT) {
            /* All waiting for the radio: keep the report.  A transfer left linked by a device record the stack discarded is queued on
             * nothing; queueing it again frees it (the stack refuses one that really is queued). */
            (void)g_env->submit(p->addr, &p->b->out[p->out_next]);
            return;
        }
        {
            const unsigned at = (p->out_next + i) % N_OUT;
            struct bt_xfer *x = &p->b->out[at];
            int rc;

            __builtin_memcpy(p->b->out_buf[at], g_out.data, g_out.len);
            x->len = g_out.len;
            rc = g_env->submit(p->addr, x);
            if (rc != 0 && rc != (int)BT_QUEUED)
                drop_pad(p, "output transfer refused", rc);
            p->out_next = (at + 1u) % N_OUT;
            g_out.have = 0;
        }
    }
}

int ps5_bthid_tick(ps5_u64 now)
{
    unsigned k;
    int streaming = 0;

    if (g_env == 0)
        return 0;
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        if (g_pad[k].live)
            pump_input(&g_pad[k]);
    pump_output();
    if (!g_scanned || now - g_last_scan >= SCAN_MS) {
        g_scanned = 1;
        g_last_scan = now;
        scan(now);
    }
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        streaming |= g_pad[k].live;
    return streaming;
}

static void poller(void *arg)
{
    ps5_u64 now = 0;

    (void)arg;
    while (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) == 0) {
        const lkl_u32 ms = ps5_bthid_tick(now) ? 1u : PS5_BTHID_IDLE_MS;

        (void)lkl_host_wait_ms_teardown(&g_stop, 0, ms);
        now += ms;
    }
}

void ps5_bthid_start(void)
{
    if (g_env == 0 || g_thread != 0)
        return;
    g_stop = 0;
    g_thread = lkl_host_thread_create_bounded(poller, 0, 2000);
    lkl_printf("bthid: %s\n", g_thread != 0 ? "watching for controllers the PS5 does not handle" : "off (no thread)");
}

int ps5_bthid_stop(void)
{
    int rc;

    if (g_thread == 0)
        return 0;
    __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);
    rc = lkl_host_thread_join_bounded(g_thread, 3000);
    if (rc == 0)
        g_thread = 0;
    return rc;
}
