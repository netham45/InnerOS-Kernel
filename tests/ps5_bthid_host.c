/* Host test of core/target/ps5/ps5_bthid.c against a model of Sony's Bluetooth stack and HID layer, written from the 10.60 disassembly:
 * transfers are queued per device on doubly linked lists by submit (0x856570; a transfer already on the list is refused with 0x802f090f),
 * an input report fills the oldest one, unlinks it, writes the length and calls its callback only if nonzero; reports with no transfer
 * queued are dropped.  Sony's HID layer queues its own transfers (with callbacks) on the devices it keeps in its 32-entry table.
 * An output transfer to a DualShock 4 (054c:05c4) Sony's layer holds is never queued (10.60 0xc3d2d0 -> 0xd0e030): it must be 0x4b bytes
 * with report id 0x11 (else 0x802f090d / 0x802f090e); the stack clears the id, copies the 0x4b bytes after it into the connection's
 * output state, which it keeps sending, and completes the transfer at once.  Sony's pad driver writes that state the same way. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps5_bthid.h"
#include "../core/dev/lkl_rawhid.h"
#include "lkl_host.h"
#include "ps5_fw.h"

#define QUEUED 0x802f090f

struct xfer { struct xfer *next, *prev; unsigned char type, request; unsigned short status; unsigned pad; unsigned char *buf; unsigned long long len; void (*callback)(struct xfer *); unsigned long long arg[2]; };

struct dev {
    lkl_u64 addr;
    unsigned short vid, pid;
    int connected, record, listed_hid, desc_len;       /* record: the stack holds a connection record (and its queues) */
    const unsigned char *desc;
    const char *name;
    struct xfer in, out;            /* list heads */
    unsigned submits, dropped;
    unsigned char ds4_state[0x4b];  /* a DualShock 4's output state at the stack: valid flags, ..., right motor [3], left [4], RGB [5..7] */
    unsigned ds4_writes;            /* the state written by our transfers */
    unsigned char strong, weak, rgb[3];     /* what the controller does: the last state that had each part valid */
};

static struct dev dev[8];
static int ndev;

static void list_init(struct xfer *h) { h->next = h->prev = h; }
static int list_len(const struct xfer *h) { int n = 0; for (const struct xfer *x = h->next; x != h; x = x->next) { assert(x->next->prev == x); n++; assert(n < 1000); } return n; }
static struct xfer *list_pop(struct xfer *h)
{
    struct xfer *x = h->next;

    if (x == h)
        return NULL;
    h->next = x->next;
    x->next->prev = h;
    x->next = x->prev = NULL;
    return x;
}

static struct dev *dev_of(lkl_u64 addr)
{
    for (int i = 0; i < ndev; i++)
        if (dev[i].addr == addr)
            return &dev[i];
    return NULL;
}

static int m_list(ps5_u64 addr, void *out, int max, int user)
{
    int n = 0;

    assert(addr == 0 && user == 0);
    for (int i = 0; i < ndev && n < max; i++) {
        unsigned char *r = (unsigned char *)out + 0x100 * n;
        const unsigned flags = dev[i].listed_hid ? 0x40 : 0;

        memset(r, 0, 0x100);
        memcpy(r, &dev[i].addr, 8);
        memcpy(r + 0x0c, &flags, 4);
        memcpy(r + 0x14, &dev[i].vid, 2);
        memcpy(r + 0x16, &dev[i].pid, 2);
        r[0x18] = 1;
        snprintf((char *)r + 0x20, 0x78, "%s", dev[i].name);
        n++;
    }
    return n;
}

static int m_state(ps5_u64 addr) { struct dev *d = dev_of(addr); return d && d->connected ? 3 : 1; }

static int m_desc(ps5_u64 addr, void *buf, int cap)
{
    struct dev *d = dev_of(addr);

    if (!d || !d->connected)
        return (int)0x802f0904;
    if (d->desc_len > cap)
        return (int)0x802f0910;
    if (d->desc_len > 0)
        memcpy(buf, d->desc, (size_t)d->desc_len);
    return d->desc_len;
}

static int sony_holds(const struct dev *d);

/* The stack's output state of a DualShock 4 reaches the controller (it is resent until the next write: one application is enough here). */
static void ds4_apply(struct dev *d)
{
    if (d->ds4_state[0] & 1) {
        d->weak = d->ds4_state[3];
        d->strong = d->ds4_state[4];
    }
    if (d->ds4_state[0] & 2)
        memcpy(d->rgb, d->ds4_state + 5, 3);
}

static int m_submit(ps5_u64 addr, void *p)
{
    struct dev *d = dev_of(addr);
    struct xfer *x = p, *h;

    if (!d || !d->record)
        return (int)0x802f0904;
    assert(x->buf && x->type <= 1);
    if (x->type == 1 && d->vid == 0x054c && d->pid == 0x05c4 && sony_holds(d)) {
        if (x->len != 0x4b)
            return (int)0x802f090d;
        if (x->buf[0] != 0x11)
            return (int)0x802f090e;
        x->buf[0] = 0;
        memcpy(d->ds4_state, x->buf + 1, sizeof(d->ds4_state));
        d->ds4_writes++;
        ds4_apply(d);
        if (x->callback)
            x->callback(x);
        return 0;
    }
    h = x->type == 0 ? &d->in : &d->out;
    for (struct xfer *q = h->next; q != h; q = q->next)
        if (q == x)
            return (int)QUEUED;
    x->next = h;
    x->prev = h->prev;
    h->prev->next = x;
    h->prev = x;
    d->submits++;
    return 0;
}

/* The controller sends an input report (report id first). */
static void radio_in(struct dev *d, const void *data, unsigned n)
{
    struct xfer *x = list_pop(&d->in);

    if (!x) {
        d->dropped++;
        return;
    }
    assert(n <= x->len);
    memcpy(x->buf, data, n);
    x->len = n;
    if (x->callback)
        x->callback(x);
}

static unsigned char last_out[1024];
static unsigned last_out_len, n_out;
static int radio_out(struct dev *d)
{
    struct xfer *x = list_pop(&d->out);

    if (!x)
        return 0;
    last_out_len = (unsigned)x->len;
    memcpy(last_out, x->buf, x->len);
    n_out++;
    if (x->callback)
        x->callback(x);
    return 1;
}

/* A disconnect.  freed = the stack zeroes the connection record: the queue heads go, the transfers keep their stale links and are never
 * touched again.  Otherwise the record and its queues stay. */
static void radio_disconnect(struct dev *d, int freed)
{
    d->connected = 0;
    if (freed) {
        d->record = 0;
        list_init(&d->in);
        list_init(&d->out);
    }
}

static void radio_connect(struct dev *d) { d->connected = d->record = 1; }

static int bt_locked, locked;
static int m_bt_lock(void) { assert(!bt_locked && !locked); bt_locked = 1; return 0; }
static int m_bt_unlock(int rc) { assert(bt_locked); bt_locked = 0; return rc; }
static void *m_find(void *controller, unsigned mode, ps5_u64 addr)
{
    struct dev *d = dev_of(addr);

    assert(bt_locked && controller == NULL && mode == 1);
    return d && d->record ? d : NULL;
}

/* Sony's HID layer */
struct sony_entry { unsigned type, pad; lkl_u64 addr; };
static struct sony_entry sony[32];
static void *sony_table[32];
static int sony_reports;
static void m_lock(void) { assert(!locked); locked = 1; }
static void m_unlock(void) { assert(locked); locked = 0; }
static int sony_holds(const struct dev *d)
{
    for (int i = 0; i < 32; i++)
        if (sony_table[i] && sony[i].addr == d->addr)
            return 1;
    return 0;
}

static unsigned char sony_buf[4][1024];
static struct xfer sony_xfer[4];
static void sony_callback(struct xfer *x)
{
    sony_reports++;
    x->len = 1024;
    for (struct dev *d = dev; d < dev + ndev; d++)
        if (d->addr == x->arg[0])
            assert(m_submit(d->addr, x) == 0);
}

/* CreateDeviceBt keeping a device: table entry and its own transfer, as the 10.60 pad class does. */
static void sony_keep(struct dev *d, int slot)
{
    sony[slot] = (struct sony_entry){ 2, 0, d->addr };
    sony_table[slot] = &sony[slot];
    sony_xfer[slot] = (struct xfer){ .type = 0, .buf = sony_buf[slot], .len = 1024, .callback = sony_callback, .arg = { d->addr, 0 } };
    assert(m_submit(d->addr, &sony_xfer[slot]) == 0);
}

/* never freed, as in production: the ledger keeps ASan's leak check quiet and counts */
static void *blocks[64];
static unsigned nblocks;
static void *m_alloc(unsigned long n) { assert(nblocks < 64); return blocks[nblocks++] = calloc(1, n); }

/* the values the recipes find on 10.60 and 13.60 */
static const struct ps5_bthid_env env = {
    m_list, m_state, m_desc, m_submit, m_bt_lock, m_bt_unlock, m_find, m_lock, m_unlock, sony_table, m_alloc,
    { .rec_size = 0x100, .rec_flags = 0x0c, .rec_vendor = 0x14, .rec_product = 0x16, .rec_version = 0x18, .rec_name = 0x20,
      .rec_name_len = 0x79, .hid_flag = 0x40, .ready_mask = 0x68, .table_count = 32, .entry_transport_bt = 2, .entry_addr = 8,
      .xfer_prev = 8, .xfer_type = 0x10, .xfer_buf = 0x18, .xfer_len = 0x20, .xfer_callback = 0x28, .xfer_type_out = 1,
      .xfer_queued = QUEUED, .find_by_address = 1 },
};

/* the guest device */
static struct { int plugged; struct lkl_rawhid_info info; unsigned char rdesc[LKL_RAWHID_RDESC_MAX]; char name[LKL_RAWHID_NAME_MAX]; unsigned nin, nplug; unsigned char in[64][LKL_RAWHID_REPORT_MAX]; unsigned in_len[64]; } guest[LKL_RAWHID_SLOTS];
static struct { unsigned slot, len; unsigned char type, data[64]; } outq[64];
static unsigned outq_head, outq_tail;

int lkl_dev_rawhid_plug(lkl_u32 slot, const struct lkl_rawhid_info *info)
{
    assert(slot < LKL_RAWHID_SLOTS && !guest[slot].plugged && !locked);
    guest[slot].plugged = 1;
    guest[slot].nplug++;
    guest[slot].info = *info;
    return 0;
}
int lkl_dev_rawhid_unplug(lkl_u32 slot) { assert(slot < LKL_RAWHID_SLOTS && guest[slot].plugged); guest[slot].plugged = 0; return 0; }
int lkl_dev_rawhid_input(lkl_u32 slot, const lkl_u8 *data, lkl_u32 len)
{
    assert(slot < LKL_RAWHID_SLOTS && guest[slot].plugged && len && len <= LKL_RAWHID_REPORT_MAX);
    memcpy(guest[slot].in[guest[slot].nin % 64], data, len);
    guest[slot].in_len[guest[slot].nin % 64] = len;
    guest[slot].nin++;
    return 0;
}
int lkl_dev_rawhid_next_output(lkl_u32 *slot, lkl_u8 *type, lkl_u8 *data, lkl_u32 *len)
{
    if (outq_head == outq_tail)
        return LKL_EAGAIN;
    *slot = outq[outq_head % 64].slot;
    *type = outq[outq_head % 64].type;
    *len = outq[outq_head % 64].len;
    memcpy(data, outq[outq_head % 64].data, *len);
    outq_head++;
    return 0;
}
static void guest_out(unsigned slot, unsigned char type, unsigned char tag)
{
    outq[outq_tail % 64].slot = slot;
    outq[outq_tail % 64].type = type;
    outq[outq_tail % 64].len = 8;
    memset(outq[outq_tail % 64].data, tag, 8);
    outq_tail++;
}

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void dev_memcpy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
unsigned long long host_op_time(void) { return 0; }
ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *b) { (void)id; return b->text; }
ps5_u64 ps5_fw(enum ps5_fw_id id) { (void)id; return 0; }
int ps5_fw_has(enum ps5_fw_id id) { (void)id; return 1; }
const char *ps5_fw_name(enum ps5_fw_id id) { (void)id; return "?"; }
void *lkl_host_alloc_forever(unsigned long n) { return m_alloc(n); }
lkl_thread_t lkl_host_thread_create_bounded(void (*fn)(void *), void *arg, lkl_u32 ms) { (void)fn; (void)arg; (void)ms; return 0; }
int lkl_host_thread_join_bounded(lkl_thread_t t, lkl_u32 ms) { (void)t; (void)ms; return 0; }
int lkl_host_wait_ms_teardown(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; (void)ms; return 0; }
static unsigned wakes;
void lkl_host_wake(const void *w) { (void)w; wakes++; }

static const unsigned char pad_desc[] = { 0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x30, 0x75, 0x08, 0x95, 0x08, 0x81, 0x02, 0xc0 };
static const unsigned char kbd_desc[] = { 0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x01, 0x09, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xc0 };

static ps5_u64 now;
static void run(unsigned ms) { while (ms--) (void)ps5_bthid_tick(now++); }

static struct dev *add_dev(lkl_u64 addr, unsigned short vid, unsigned short pid, const char *name, const unsigned char *desc, int desc_len)
{
    struct dev *d = &dev[ndev++];

    *d = (struct dev){ .addr = addr, .vid = vid, .pid = pid, .connected = 1, .record = 1, .listed_hid = 1, .desc = desc, .desc_len = desc_len, .name = name };
    list_init(&d->in);
    list_init(&d->out);
    return d;
}

static void reset(void)
{
    ndev = 0;
    memset(sony, 0, sizeof(sony));
    memset(sony_table, 0, sizeof(sony_table));
    memset(guest, 0, sizeof(guest));
    outq_head = outq_tail = n_out = sony_reports = 0;
    while (nblocks)
        free(blocks[--nblocks]);
    ps5_bthid_set_env(&env);
    now = 0;
}

/* Sony's own pads and the ones its layer keeps: our code never queues anything on them, and their reports keep arriving. */
static void test_sony_path_untouched(void)
{
    struct dev *ds, *licensed, *ds4;

    reset();
    ds = add_dev(0x1111, 0x054c, 0x0ce6, "DualSense Wireless Controller", pad_desc, sizeof(pad_desc));
    ds4 = add_dev(0x2222, 0x054c, 0x09cc, "Wireless Controller", pad_desc, sizeof(pad_desc));
    licensed = add_dev(0x3333, 0x0f0d, 0x00ee, "Licensed Pad", pad_desc, sizeof(pad_desc));
    sony_keep(ds, 0);
    sony_keep(licensed, 1);
    run(6000);
    for (int i = 0; i < 100; i++) {
        radio_in(ds, "\x31", 1);
        radio_in(licensed, "\x01", 1);
        run(1);
    }
    assert(ds->submits == 101 && licensed->submits == 101 && ds4->submits == 0);      /* Sony's own submits only */
    assert(sony_reports == 200 && ds->dropped == 0 && licensed->dropped == 0);
    assert(!guest[0].plugged && nblocks == 0 && n_out == 0);
}

static void test_dropped_pad(void)
{
    struct dev *n64;
    unsigned char rep[50];

    reset();
    n64 = add_dev(0x4444, 0x057e, 0x2019, "Nintendo 64 Controller", pad_desc, sizeof(pad_desc));
    run(1900);
    assert(n64->submits == 0);              /* Sony's layer gets its time first */
    run(700);
    assert(guest[0].plugged && list_len(&n64->in) == 8);
    assert(guest[0].info.vendor == 0x057e && guest[0].info.product == 0x2019 && guest[0].info.bus == 5 && guest[0].info.rdesc_len == sizeof(pad_desc));
    assert(!strcmp(guest[0].info.name, "Nintendo 64 Controller"));
    for (struct xfer *x = n64->in.next; x != &n64->in; x = x->next)
        assert(x->callback == NULL);
    for (int i = 0; i < 40; i++) {          /* several per pass: order is kept */
        for (int k = 0; k < 5; k++) {
            memset(rep, i * 5 + k, sizeof(rep));
            rep[0] = 0x30;
            radio_in(n64, rep, sizeof(rep));
        }
        run(1);
        for (int k = 0; k < 5; k++)
            assert(guest[0].in[(i * 5 + k) % 64][1] == (unsigned char)(i * 5 + k) && guest[0].in_len[(i * 5 + k) % 64] == sizeof(rep));
        assert(list_len(&n64->in) == 8);
    }
    assert(guest[0].nin == 200 && n64->dropped == 0);

    /* outputs reach the radio; a stalled radio holds at most the ring and loses none */
    for (int i = 0; i < 12; i++)
        guest_out(0, LKL_RAWHID_OUTPUT, (unsigned char)(i + 1));
    run(3);
    assert(list_len(&n64->out) == 8);
    for (int i = 0; i < 12; i++) {
        assert(radio_out(n64));
        assert(last_out_len == 8 && last_out[0] == i + 1);
        run(1);
    }
    assert(!radio_out(n64) && list_len(&n64->out) == 0);
    /* a connection record discarded with outputs still linked: they are recovered after the reconnect */
    for (int i = 0; i < 8; i++)
        guest_out(0, LKL_RAWHID_OUTPUT, 0x20);
    run(2);
    radio_disconnect(n64, 1);
    run(600);
    radio_connect(n64);
    run(2600);
    for (int i = 0; i < 9; i++)
        guest_out(0, LKL_RAWHID_OUTPUT, 0x40);
    for (int i = 0; i < 40; i++) {
        run(1);
        (void)radio_out(n64);
    }
    assert(last_out[0] == 0x40 && outq_head == outq_tail && list_len(&n64->out) == 0);
    guest_out(0, LKL_RAWHID_FEATURE, 9);
    run(2);
    assert(list_len(&n64->out) == 0 && guest[0].plugged);
}

/* One pad dropping and returning 100 times, with its record freed or kept: always slot 0 and the one block, every report delivered. */
static void test_reconnect(void)
{
    struct dev *n64;

    reset();
    n64 = add_dev(0x4444, 0x057e, 0x2019, "Nintendo 64 Controller", pad_desc, sizeof(pad_desc));
    run(2600);
    for (int i = 0; i < 100; i++) {
        const unsigned before = guest[0].nin;

        assert(guest[0].plugged);
        radio_in(n64, "\x30\x01", 2);
        run(1);
        assert(guest[0].nin == before + 1 && list_len(&n64->in) == 8);
        if (i % 3 == 0)
            guest_out(0, LKL_RAWHID_OUTPUT, (unsigned char)i);   /* left queued across the drop */
        run(1);
        radio_disconnect(n64, i & 1);
        run(600);
        assert(!guest[0].plugged);
        radio_connect(n64);
        run(2600);
        while (radio_out(n64))
            run(1);
    }
    assert(guest[0].plugged && guest[0].nplug == 101 && nblocks == 1 && list_len(&n64->in) == 8 && n64->dropped == 0);
    for (unsigned k = 1; k < LKL_RAWHID_SLOTS; k++)
        assert(guest[k].nplug == 0);
}

/* Eight different pads one after another share the one block, whether the stack freed each record or kept it with transfers queued
 * (then that block stays the old pad's and the next one takes another). */
static void test_eight_pads(void)
{
    struct dev *d;

    reset();
    for (int i = 0; i < 8; i++) {
        d = add_dev(0x6000 + i, 0x057e, 0x2019, "Pad", pad_desc, sizeof(pad_desc));
        run(2600);
        assert(guest[0].plugged && list_len(&d->in) == 8 && nblocks == 1);
        radio_in(d, "\x30\x02", 2);
        run(1);
        assert(guest[0].nin == (unsigned)i + 1);
        radio_disconnect(d, 1);
        run(600);
        assert(!guest[0].plugged);
    }

    reset();
    d = add_dev(0x6000, 0x057e, 0x2019, "Pad", pad_desc, sizeof(pad_desc));
    run(2600);
    radio_disconnect(d, 0);             /* record kept: its eight transfers are still the stack's */
    run(600);
    d = add_dev(0x6001, 0x057e, 0x2019, "Pad", pad_desc, sizeof(pad_desc));
    run(2600);
    assert(nblocks == 2 && guest[1].plugged && !guest[0].plugged && list_len(&dev[0].in) == 8 && list_len(&d->in) == 8);
    dev[0].record = 0;                  /* now freed: that block serves the next newcomer */
    list_init(&dev[0].in);
    d = add_dev(0x6002, 0x057e, 0x2019, "Pad", pad_desc, sizeof(pad_desc));
    run(2600);
    assert(nblocks == 2 && guest[0].plugged && guest[1].plugged && list_len(&d->in) == 8);
}

static void test_refusals_and_slots(void)
{
    struct dev *k, *d[5];
    static unsigned char junk[64];

    reset();
    k = add_dev(0x5000, 0x046d, 0xb342, "Keyboard", kbd_desc, sizeof(kbd_desc));
    for (int i = 0; i < 5; i++)
        d[i] = add_dev(0x6000 + i, 0x2dc8, 0x0001, "Pad", pad_desc, sizeof(pad_desc));
    run(6000);
    assert(k->submits == 0 && nblocks == LKL_RAWHID_SLOTS && d[4]->submits == 0);
    for (int i = 0; i < 4; i++)
        assert(guest[i].plugged);

    /* truncated and hostile descriptors */
    for (unsigned n = 0; n <= sizeof(pad_desc) - 1; n++) {
        reset();
        k = add_dev(0x7000, 0x1234, 1, "x", pad_desc, (int)(n < 5 ? n : 5));
        run(2600);
        assert(k->submits == 0);
    }
    for (unsigned seed = 1; seed < 200; seed++) {
        reset();
        srand(seed);
        for (unsigned i = 0; i < sizeof(junk); i++)
            junk[i] = (unsigned char)rand();
        add_dev(0x7000, 0x1234, 1, "x", junk, 1 + rand() % (int)sizeof(junk));
        run(2100);
    }
}

/* Sony's layer takes a device late, and a halt: the stack still writes into transfers nobody frees. */
static void test_late_sony_and_halt(void)
{
    struct dev *p;

    reset();
    p = add_dev(0x4444, 0x057e, 0x2019, "N64", pad_desc, sizeof(pad_desc));
    run(2600);
    sony[0] = (struct sony_entry){ 2, 0, p->addr };
    sony_table[0] = &sony[0];
    run(600);
    assert(!guest[0].plugged);
    assert(ps5_bthid_stop() == 0);
    for (int i = 0; i < 16; i++)
        radio_in(p, "\x30\x03", 2);
    assert(p->dropped == 8 && !locked);
}

/* ---- DualShock 4 rumble: the frontend's words -> ps5_bthid_ds4_rumble -> the stack's DualShock 4 output state -> the controller ---- */

/* Sony's pad driver writes the state: light bar valid, motors valid and zero (it mutes a DualShock 4 for a PS5 app). */
static void sony_ds4_report(struct dev *d, unsigned char r, unsigned char g, unsigned char b)
{
    memset(d->ds4_state, 0, sizeof(d->ds4_state));
    d->ds4_state[0] = 0x03;
    d->ds4_state[5] = r;
    d->ds4_state[6] = g;
    d->ds4_state[7] = b;
    ds4_apply(d);
}

static struct dev *ds4_setup(lkl_u64 addr, int slot)
{
    struct dev *d = add_dev(addr, 0x054c, 0x05c4, "Wireless Controller", pad_desc, sizeof(pad_desc));

    sony_keep(d, slot);
    return d;
}

static int running(const struct dev *d, unsigned char strong, unsigned char weak) { return d->strong == strong && d->weak == weak; }

/* A game's rumble on a DualShock 4: start, Sony's light bar writes over it, change, stop, the lease, and the app quitting mid-rumble. */
static void test_ds4_rumble(void)
{
    struct dev *ds4;
    unsigned w;

    reset();
    ds4 = ds4_setup(0x5f3d, 0);
    run(600);
    sony_ds4_report(ds4, 0, 64, 255);           /* player 1's light bar */
    assert(ds4->ds4_writes == 0 && running(ds4, 0, 0));

    /* start: on the controller by the next pass, light bar untouched, nothing queued, Sony's own input transfer left alone */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0xc0, 0x28) == 0 && wakes);
    run(1);
    assert(running(ds4, 0xc0, 0x28) && ds4->ds4_writes == 1 && ds4->rgb[1] == 64 && ds4->rgb[2] == 255);
    assert(ds4->ds4_state[0] == 0x01 && list_len(&ds4->out) == 0 && list_len(&ds4->in) == 1 && ds4->submits == 1);

    /* Sony writes a light bar change (zero motors): the motors are back within a refresh, the new colour stays */
    run(30);
    sony_ds4_report(ds4, 255, 0, 0);
    assert(running(ds4, 0, 0));
    run(60);
    assert(running(ds4, 0xc0, 0x28) && ds4->rgb[0] == 255 && ds4->rgb[2] == 0);

    /* change, with the frontend's renewals: written at once, then about every 50 ms while it runs */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x10, 0xe0) == 0);
    run(1);
    assert(running(ds4, 0x10, 0xe0));
    w = ds4->ds4_writes;
    for (int i = 0; i < 4; i++) {
        run(500);
        assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x10, 0xe0) == 0);
    }
    assert(running(ds4, 0x10, 0xe0) && ds4->ds4_writes - w >= 35 && ds4->ds4_writes - w <= 45);

    /* stop: at once, and nothing more after it */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0, 0) == 0);
    run(1);
    assert(running(ds4, 0, 0) && ds4->ds4_state[0] == 0x01);
    w = ds4->ds4_writes;
    run(5000);
    assert(ds4->ds4_writes == w && running(ds4, 0, 0) && ds4->rgb[0] == 255);

    /* the frontend falls silent while the motors run (it died): stopped after the lease */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0xff, 0xff) == 0);
    run(1);
    assert(running(ds4, 0xff, 0xff));
    run(1990);
    assert(running(ds4, 0xff, 0xff));
    run(100);
    assert(running(ds4, 0, 0));
    w = ds4->ds4_writes;
    run(3000);
    assert(ds4->ds4_writes == w);

    /* the app quits while it rumbles: the halt stops it, and nothing is taken after it */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x80, 0x40) == 0);
    run(1);
    assert(running(ds4, 0x80, 0x40));
    assert(ps5_bthid_stop() == 0);
    assert(running(ds4, 0, 0) && list_len(&ds4->out) == 0);
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x80, 0x40) == LKL_ENXIO);
    assert(ps5_bthid_stop() == 0 && running(ds4, 0, 0));
    puts("ds4 rumble: start, Sony's light bar over it, change, stop, lease, halt");
}

/* What is refused, what a stop to anything does, a controller that leaves while it rumbles, two players. */
static void test_ds4_refusals(void)
{
    struct dev *a, *b, *v2, *free_pad;
    unsigned wa;

    reset();
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 1, 1) == LKL_ENODEV);       /* nothing scanned yet */
    a = ds4_setup(0x5f3d, 0);
    b = ds4_setup(0x7a01, 1);
    v2 = add_dev(0x7a02, 0x054c, 0x0ce6, "DualSense Wireless Controller", pad_desc, sizeof(pad_desc));    /* never written */
    sony_keep(v2, 2);
    free_pad = add_dev(0x7a03, 0x054c, 0x05c4, "Wireless Controller", pad_desc, sizeof(pad_desc));      /* not Sony's layer's */
    run(600);
    assert(ps5_bthid_ds4_rumble(4, 0x5f3d, 1, 1) == LKL_EINVAL && ps5_bthid_ds4_rumble(0, 0, 1, 1) == LKL_EINVAL);
    assert(ps5_bthid_ds4_rumble(0, 0x9999, 1, 1) == LKL_ENODEV);
    assert(ps5_bthid_ds4_rumble(0, 0x7a02, 1, 1) == LKL_ENODEV && ps5_bthid_ds4_rumble(0, 0x7a03, 1, 1) == LKL_ENODEV);
    assert(ps5_bthid_ds4_rumble(2, 0x9999, 0, 0) == 0 && ps5_bthid_ds4_rumble(3, 0x7a02, 0, 0) == 0);  /* a stop is always taken */
    run(100);
    assert(v2->ds4_writes == 0 && v2->submits == 1 && free_pad->submits == 0 && a->ds4_writes == 0);

    /* two players, independent */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x40, 0) == 0 && ps5_bthid_ds4_rumble(1, 0x7a01, 0, 0x90) == 0);
    run(1);
    assert(running(a, 0x40, 0) && running(b, 0, 0x90));
    assert(ps5_bthid_ds4_rumble(1, 0x7a01, 0, 0) == 0);
    run(1);
    assert(running(a, 0x40, 0) && running(b, 0, 0));

    /* player 1 is handed the other controller: the one it leaves stops */
    assert(ps5_bthid_ds4_rumble(0, 0x7a01, 0x22, 0x33) == 0);
    run(1);
    assert(running(a, 0, 0) && running(b, 0x22, 0x33));
    assert(ps5_bthid_ds4_rumble(0, 0x7a01, 0, 0) == 0);
    run(1);

    /* a controller drops while it rumbles: nothing is sent to it while it is away, nonzero is refused, the frontend's stop is taken */
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x70, 0x70) == 0);
    run(1);
    assert(running(a, 0x70, 0x70));
    radio_disconnect(a, 1);
    a->strong = a->weak = 0;                    /* a controller comes back still */
    run(600);
    wa = a->ds4_writes;
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x70, 0x70) == LKL_ENODEV && ps5_bthid_ds4_rumble(0, 0x5f3d, 0, 0) == 0);
    run(1000);
    assert(a->ds4_writes == wa);
    radio_connect(a);
    run(600);
    assert(a->ds4_writes == wa && running(a, 0, 0));
    assert(ps5_bthid_ds4_rumble(0, 0x5f3d, 0x55, 0x66) == 0);
    run(1);
    assert(running(a, 0x55, 0x66) && list_len(&a->out) == 0 && list_len(&b->out) == 0);
    assert(ps5_bthid_stop() == 0 && running(a, 0, 0));
    puts("ds4 rumble: refusals, stops to anything, two players, a controller that leaves while it rumbles");
}

/* A second-revision DualShock 4 (054c:09cc): the stack's DualShock 4 output does not take it, so whole reports go on its interrupt
 * output queue.  The radio sends one every DS4_V2_SNIFF ms; the controller checks the CRC and applies the motor fields. */
#define DS4_V2_SNIFF 15u
static unsigned v2_reports;

static unsigned crc32_ref(const unsigned char *p, unsigned n)
{
    unsigned c = 0xffffffffu;

    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

static void v2_radio(struct dev *d)
{
    unsigned char frame[1 + 78];

    if (!radio_out(d))
        return;
    v2_reports++;
    assert(last_out_len == 78 && last_out[0] == 0x11 && last_out[1] == 0xc0 && last_out[2] == 0);
    frame[0] = 0xa2;
    memcpy(frame + 1, last_out, 78);
    assert(crc32_ref(frame, 75) == (unsigned)(last_out[74] | last_out[75] << 8 | last_out[76] << 16 | (unsigned)last_out[77] << 24));
    assert(last_out[3] == 0x01);                /* motors only: the light bar is left alone */
    for (int i = 8; i < 74; i++)
        assert(last_out[i] == 0);
    d->weak = last_out[6];
    d->strong = last_out[7];
}

static void v2_run(struct dev *d, unsigned ms, int radio)
{
    while (ms--) {
        (void)ps5_bthid_tick(now);
        if (radio && now % DS4_V2_SNIFF == 7u)
            v2_radio(d);
        assert(list_len(&d->out) <= 4);
        now++;
    }
}

static void test_ds4_v2_rumble(void)
{
    struct dev *v2, *ds;
    unsigned n;

    reset();
    v2 = ds4_setup(0x9c01, 0);
    v2->pid = 0x09cc;
    ds = add_dev(0x1111, 0x054c, 0x0ce6, "DualSense Wireless Controller", pad_desc, sizeof(pad_desc));
    sony_keep(ds, 1);
    v2_run(v2, 600, 1);
    assert(ps5_bthid_ds4_rumble(1, 0x1111, 0x80, 0x80) == LKL_ENODEV);         /* never a DualSense */

    /* start, change: each goes out by the radio's next slot, renewed while it runs */
    v2_reports = 0;
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0xc0, 0x28) == 0);
    v2_run(v2, 20, 1);
    assert(running(v2, 0xc0, 0x28) && v2->ds4_writes == 0);
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0x10, 0xe0) == 0);
    v2_run(v2, 20, 1);
    assert(running(v2, 0x10, 0xe0));
    for (int i = 0; i < 4; i++) {
        v2_run(v2, 500, 1);
        assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0x10, 0xe0) == 0);
    }
    assert(running(v2, 0x10, 0xe0) && v2_reports >= 30 && v2_reports <= 50);

    /* stop: out once, nothing after */
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0, 0) == 0);
    v2_run(v2, 20, 1);
    assert(running(v2, 0, 0));
    n = v2_reports;
    v2_run(v2, 3000, 1);
    assert(v2_reports == n && list_len(&v2->out) == 0);

    /* the radio stalls while it runs: running levels never take the last transfer, so the stop still goes out, and last */
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0x77, 0x66) == 0);
    v2_run(v2, 400, 0);
    assert(list_len(&v2->out) == 3);
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0, 0) == 0);
    v2_run(v2, 5, 0);
    assert(list_len(&v2->out) == 4);
    v2_run(v2, 200, 1);
    assert(running(v2, 0, 0) && list_len(&v2->out) == 0);

    /* the app quits while it rumbles and the radio is behind: the halt's stop is queued behind the rest */
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0xff, 0xff) == 0);
    v2_run(v2, 300, 0);
    assert(list_len(&v2->out) == 3);
    assert(ps5_bthid_stop() == 0 && list_len(&v2->out) == 4);
    while (list_len(&v2->out))
        v2_radio(v2);
    assert(running(v2, 0, 0));
    assert(ds->submits == 1 && list_len(&ds->out) == 0 && ds->ds4_writes == 0);           /* the DualSense: Sony's own transfer only */

    /* a 09cc that drops while it rumbles: nothing is queued for it while it is away */
    reset();
    v2 = ds4_setup(0x9c01, 0);
    v2->pid = 0x09cc;
    v2_run(v2, 600, 1);
    assert(ps5_bthid_ds4_rumble(0, 0x9c01, 0x40, 0x40) == 0);
    v2_run(v2, 20, 1);
    assert(running(v2, 0x40, 0x40));
    radio_disconnect(v2, 1);
    n = v2->submits;
    v2_run(v2, 1000, 0);
    assert(v2->submits == n && ps5_bthid_ds4_rumble(0, 0x9c01, 0x40, 0x40) == LKL_ENODEV);
    assert(ps5_bthid_stop() == 0 && v2->submits == n);
    puts("ds4 v2 rumble: whole reports with their CRC, start, change, stop, a stalled radio, halt, never a DualSense, a drop");
}

/* ---- rumble, end to end: hid-nintendo's send path -> the guest device's queue -> ps5_bthid.c -> Sony's stack -> the pad -------- */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
#define __packed __attribute__((packed))
#define unlikely(x) (x)
#define IS_ENABLED(x) 1
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUS_USB 3
#define HZ 100                                  /* the guest kernel's: jiffies move every 10 ms */
#define jiffies (now / 10u)
#define jiffies_to_msecs(j) ((unsigned int)(j) * 10u)
#define ktime_get() (now)
#define ktime_to_ms(t) (t)
#define spin_lock_irqsave(l, f) ((void)(l), (f) = 0)
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))
#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m), other_sender())  /* another thread takes the output mutex */
#define JC_MAX_RESP_SIZE 1
#define hid_warn(h, ...) ((void)(h), warnings++)
#define hid_dbg(h, ...) ((void)(h))
#define hid_info(h, ...) ((void)(h))
#define container_of(p, type, member) ((type *)(void *)((char *)(p) - offsetof(type, member)))
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define usleep_range(lo, hi) sim_sleep((lo) / 1000u)
#define wait_event_timeout(wq, cond, timeout) ({ unsigned left_ = (timeout) * 10u; while (!(cond) && left_) { sim_step(); left_--; } left_; })
#define queue_work(wq, w) ((void)(wq), (void)(w), work_queued = 1)

enum joycon_ctlr_state { JOYCON_CTLR_STATE_INIT, JOYCON_CTLR_STATE_READ, JOYCON_CTLR_STATE_REMOVED };
enum joycon_msg_type { JOYCON_MSG_TYPE_NONE, JOYCON_MSG_TYPE_USB, JOYCON_MSG_TYPE_SUBCMD };
struct hid_device { int bus; };
struct work_struct { int pad; };
struct joycon_input_report { u8 id, vibrator_report; };
struct joycon_ctlr {                            /* the fields the send path uses */
    struct hid_device *hdev;
    int ctlr_state, lock, output_mutex, wait, received_input_report;
    u8 subcmd_num, subcmd_ack_match, input_buf[JC_MAX_RESP_SIZE];
    int msg_type, received_resp;
    unsigned int last_input_report_msecs, last_subcmd_sent_msecs, consecutive_valid_report_deltas;
    u8 rumble_data[8];
    int rumble_pending;
    int *rumble_queue;
    struct work_struct rumble_worker;
    unsigned int rumble_msecs;
    u16 rumble_ll_freq, rumble_lh_freq, rumble_rl_freq, rumble_rh_freq;
    unsigned short rumble_zero_countdown;
};

static void sim_step(void);
static void sim_sleep(unsigned ms) { while (ms--) sim_step(); }
static int work_queued, warnings;
static int __joycon_hid_send(struct hid_device *hdev, u8 *data, size_t len);
static void other_sender(void);

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#include "nintendo_rumble.inc"
#pragma GCC diagnostic pop

#define PAD_SNIFF_MS    15u                     /* the pad reports, and takes one output, this often */
#define MAX_RUMBLES     4096u

static struct hid_device nin_hdev = { 5 };
static struct joycon_ctlr ctlr;
static struct dev *nin_pad;
static int nin_bunched;                         /* an irregular link: input reports arrive two at once, every other slot */
static unsigned nin_seen, nsent, npad;
static unsigned subcmd_every, nsubcmd;          /* the LEDs are set this often (ms), 0 = never; how many were */
static ps5_u64 subcmd_due, sent_at[MAX_RUMBLES];
static int ack_due;                             /* the pad has a subcommand: its reply comes with the next input report */
static u8 sent[MAX_RUMBLES][12];                /* a rumble report is 10 bytes, the LED subcommand 12 */
static struct { ps5_u64 at; u8 data[12]; } got[MAX_RUMBLES];
static u8 silent[8];                            /* the rumble bytes of "motor off" */
static ps5_u64 game_on_at, game_off_at;         /* the game starts rumbling / stops at these times */

static int __joycon_hid_send(struct hid_device *hdev, u8 *data, size_t len)
{
    assert(hdev == &nin_hdev && len == (data[0] == 0x10 ? 10u : 12u) && nsent < MAX_RUMBLES && outq_tail - outq_head < 64);
    assert(!nsent || now - sent_at[nsent - 1] >= 60);   /* the Bluetooth rate limit, rumble and subcommands together */
    sent_at[nsent] = now;
    memcpy(sent[nsent++], data, len);
    outq[outq_tail % 64].slot = 0;
    outq[outq_tail % 64].type = LKL_RAWHID_OUTPUT;
    outq[outq_tail % 64].len = (unsigned)len;
    memcpy(outq[outq_tail % 64].data, data, len);
    outq_tail++;
    return (int)len;
}

/* One millisecond: the game, the pad's radio slots, the poller, then the guest's handling of the inputs the poller delivered. */
static void sim_step(void)
{
    static const unsigned char in[50] = { 0x30 };

    /* a running effect changes its strength every frame, as a game's does */
    if (now >= game_on_at && now < game_off_at && (now - game_on_at) % 16u == 0)
        joycon_set_rumble(&ctlr, (u16)(0x4000u + (now - game_on_at) % 0x1000u * 8u), 0xffff, 1);
    if (now == game_off_at)
        joycon_set_rumble(&ctlr, 0, 0, 1);
    const unsigned had = guest[0].nin;
    unsigned arrived = 0;
    if (nin_bunched ? now % (2u * PAD_SNIFF_MS) == 0 : now % PAD_SNIFF_MS == 0)
        for (; arrived <= (unsigned)nin_bunched; arrived++)
            radio_in(nin_pad, in, sizeof(in));
    if (now % PAD_SNIFF_MS == 7u && radio_out(nin_pad)) {
        assert(last_out_len <= 12 && npad < MAX_RUMBLES);
        got[npad].at = now;
        memcpy(got[npad].data, last_out, last_out_len);
        npad++;
        if (last_out[0] == 0x01)
            ack_due = 1;
    }
    (void)ps5_bthid_tick(now++);
    assert(guest[0].nin == had + arrived);      /* sending holds no input back */
    if (arrived && ack_due) {
        ack_due = 0;
        ctlr.received_resp = 1;
    }
    for (; nin_seen < guest[0].nin; nin_seen++) {
        struct joycon_input_report rep = { 0x30, 0xc0 };

        joycon_handle_rumble_report(&ctlr, &rep);
        joycon_track_report_delta(&ctlr);
        ctlr.received_input_report = 1;
    }
}

static void other_sender(void)
{
    u8 buf[sizeof(struct joycon_subcmd_request) + 1] = { 0 };
    struct joycon_subcmd_request *req = (struct joycon_subcmd_request *)buf;

    if (!subcmd_every || now < subcmd_due)
        return;
    subcmd_due = now + subcmd_every;
    req->subcmd_id = 0x30;                      /* player lights, as joycon_set_player_leds sends them */
    req->data[0] = 1;
    assert(joycon_send_subcmd(&ctlr, req, 1, HZ / 4) == 0);
    nsubcmd++;
}

static void sim_until(ps5_u64 t)
{
    while (now < t) {
        sim_step();
        if (work_queued) {
            work_queued = 0;
            joycon_rumble_worker(&ctlr.rumble_worker);
        }
    }
}

static int motor_on(const u8 *report) { return memcmp(report + 2, silent, 8) != 0; }

static void rumble_setup(int bunched)
{
    reset();
    nin_pad = add_dev(0x4444, 0x057e, 0x2019, "N64 Controller", pad_desc, sizeof(pad_desc));
    run(2600);
    assert(guest[0].plugged);
    nin_bunched = bunched;
    nin_seen = guest[0].nin;
    nsent = npad = nsubcmd = 0;
    work_queued = warnings = ack_due = 0;
    subcmd_every = 0;
    game_on_at = game_off_at = 0;
    ctlr = (struct joycon_ctlr){ .hdev = &nin_hdev, .ctlr_state = JOYCON_CTLR_STATE_READ,
                                 .rumble_ll_freq = 160, .rumble_lh_freq = 320, .rumble_rl_freq = 160, .rumble_rh_freq = 320 };
    joycon_set_rumble(&ctlr, 0, 0, 0);
    memcpy(silent, ctlr.rumble_data, 8);
    ctlr.rumble_pending = 0;
    sim_until(now + 500);
}

/* Every report the driver sent reached the pad once, in order, with the next packet number; no input was lost meanwhile. */
static void rumble_delivered(void)
{
    assert(npad == nsent && outq_head == outq_tail && !warnings);
    for (unsigned i = 0; i < npad; i++) {
        assert(!memcmp(got[i].data, sent[i], sizeof(sent[i])) && (got[i].data[0] == 0x10 || got[i].data[0] == 0x01));
        if (i) {
            assert(got[i].data[1] == ((got[i - 1].data[1] + 1u) & 0xfu));
            assert(got[i].at - got[i - 1].at >= 60u - PAD_SNIFF_MS);
        }
    }
    assert(nin_pad->dropped == 0 && list_len(&nin_pad->out) == 0);
}

/* Episodes of continuous rumble: the motor must start and stop within `limit` of the game, run throughout, and stay off after. */
static void rumble_episodes(int bunched, unsigned limit)
{
    unsigned worst_on = 0, worst_off = 0;

    rumble_setup(bunched);
    for (unsigned e = 0; e < 40; e++) {
        const unsigned first = npad;
        unsigned on = 0, off = 0, last_on = 0;

        game_on_at = now + 1u + e % 17u;                        /* every phase of the pad's slots and of the rate limit */
        game_off_at = game_on_at + 150u + e * 23u;
        sim_until(game_off_at + 600u);
        for (unsigned i = first; i < npad; i++) {
            if (motor_on(got[i].data)) {
                assert(got[i].at >= game_on_at);
                if (!on)
                    on = (unsigned)(got[i].at - game_on_at);
                assert(!off);                                   /* a stopped motor stays stopped */
                last_on = i;
            } else if (on && !off && got[i].at >= game_off_at) {
                off = (unsigned)(got[i].at - game_off_at);
                assert(i == last_on + 1u);                      /* nothing turned it off while the game kept it on */
            }
        }
        assert(on && off);
        if (on > worst_on)
            worst_on = on;
        if (off > worst_off)
            worst_off = off;
    }
    printf("rumble%s: worst start %u ms, worst stop %u ms, %u reports\n", bunched ? " (bunched inputs)" : "", worst_on, worst_off, npad);
    assert(worst_on <= limit && worst_off <= limit);
    rumble_delivered();
}

/* A long rumble with subcommands taking turns at the same link: the rate limit holds (__joycon_hid_send) and none is dropped. */
static void rumble_with_subcommands(int bunched)
{
    unsigned nsub = 0;

    rumble_setup(bunched);
    subcmd_every = 200;
    subcmd_due = now;
    game_on_at = now + 1u;
    game_off_at = game_on_at + 4000u;
    sim_until(game_off_at + 600u);
    for (unsigned i = 0; i < npad; i++)
        nsub += got[i].data[0] == 0x01;
    assert(nsubcmd >= 15 && nsub == nsubcmd);
    assert(!motor_on(got[npad - 1].data));
    rumble_delivered();
    printf("rumble + %u subcommands%s: %u reports\n", nsub, bunched ? " (bunched inputs)" : "", npad);
}

int main(void)
{
    rumble_episodes(0, 75);
    rumble_episodes(1, 75);
    rumble_with_subcommands(0);
    rumble_with_subcommands(1);
    test_sony_path_untouched();
    test_dropped_pad();
    test_reconnect();
    test_eight_pads();
    test_refusals_and_slots();
    test_late_sony_and_halt();
    test_ds4_rumble();
    test_ds4_refusals();
    test_ds4_v2_rumble();
    reset();
    puts("ps5_bthid_host: ok");
    return 0;
}
