/*
 * ps5_bthid.c - a gamepad that is paired to the PS5 and that Sony's kernel drops (a Nintendo pad, any unlicensed one) is read here
 * and handed to the guest as a raw HID device.
 *
 * What Sony does:
 *   - the Bluetooth HID layer takes every HID device, but its pad class keeps a non-Sony one only when the descriptor has the
 *     licensed-controller feature report; a device left with no collection is not put in the layer's table and nothing ever takes its
 *     reports.  The Bluetooth stack keeps the link.
 *   - reports move in transfers the owner queues on the stack by Bluetooth address: an input transfer takes the next interrupt-channel
 *     input report, an output transfer sends one.  The stack fills the oldest queued input transfer, clears its links, writes the
 *     received length over the transfer's length field and calls the transfer's callback only if it is nonzero.
 *   - a connection's queues live in its record.  A disconnect frees the record by zeroing it whole: transfers still queued are neither
 *     completed nor touched again.
 *
 * So nothing of Sony's is patched or hooked: this poller lists the stack's devices, takes those Sony's table does not hold, queues
 * transfers with NO callback and polls their length fields.  Sony's devices are never submitted to, so their path is untouched.
 *
 * Memory.  A queued transfer belongs to the stack, and there is no call that takes one back.  Transfers and buffers are therefore kernel
 * memory that is never freed: after a halt the stack can still write into them, harmlessly.  No code of ours is ever called by Sony.
 * One block of transfers serves one controller.  It is reused by the same controller always, and by another one only once the stack has
 * provably finished with it: every transfer's links are clear, or the stack holds no record of the old address (so no queue lists
 * them).  A new block is allocated only when no block is free, so memory is bounded by the controllers in use at once.
 *
 * DualShock 4 rumble.  Sony's pad driver (10.60) builds a DualShock 4's output report with both motor bytes zero while the focused process
 * is a PS5 one: it lets them through only for a PS4 title that has the pad open, or with a debug setting.  scePadSetVibration answers 0
 * and nothing moves; the light bar of the same report is sent.  The Bluetooth stack takes a DualShock 4's output exactly as the driver
 * hands it over: one output transfer of DS4_OUT_LEN bytes, the report id 0x11 first, then the driver's report fields (valid flags,
 * motors, light bar).  It copies the fields into the connection's output state, completes the transfer at once (it is never queued) and
 * sends that state with its own header and CRC, again and again, until the next write.  So the last write wins: the frontend's levels
 * (ps5_bthid_ds4_rumble) are written here with only the motor flag valid, which leaves the light bar as Sony set it, and written again
 * every DS4_REFRESH_MS while the motors run, because a report of Sony's driver (a light bar change) writes zero motors over them.
 * That output path is the stack's for 054c:05c4 only.  A second-revision DualShock 4 (054c:09cc) gets its output the way the dropped
 * pads above do: a whole DS4_V2_OUT_LEN-byte report 0x11 (HID + CRC32 control byte, motor flag only, the CRC over the Bluetooth header
 * 0xa2 and the report) on the stack's interrupt output queue, which sends it once; one transfer is kept back for a stop.  Only a
 * controller Sony's HID layer holds and the stack lists as a connected 05c4 or 09cc is written to (never a DualSense); a stop goes out
 * when the frontend asks, when it stops asking for DS4_LEASE_MS, and at the halt.
 *
 * Context.  Everything runs on the one poller thread; it holds no Linux CPU.  Every Sony entry takes the stack's or the HID layer's own
 * sleep lock and returns; the locks taken here are held only to read.  ps5_bthid_ds4_rumble, called from the core's control path, only
 * leaves a word for the poller and wakes it.
 */
#include "ps5_bthid.h"
#include "ps5_fw.h"
#include "../../dev/hid_gamepad.h"
#include "../../dev/lkl_rawhid.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...);            /* the core log ring */
extern void dev_memcpy(void *d, const void *s, unsigned long n);     /* the core's copy: the blob links no libc */
extern unsigned long long host_op_time(void);                        /* monotonic ns */

#define BT_DEVICES      32              /* devices listed per scan */
#define BT_RECORD_MAX   0x100           /* room per listed record; a larger record turns the feature off */
#define TABLE_MAX       64              /* likewise for the HID layer's table */
#define NODE_BYTES      0x40            /* room per transfer record; every field offset must fit */
#define CAP             1024u           /* every input buffer; a length of CAP means "still queued" (a report is smaller) */
#define N_IN            8u
#define N_OUT           8u
#define SCAN_MS         500u
#define SETTLE_MS       2000u           /* seen this long without Sony's layer taking it: it was dropped */
#define STATS_MS        10000u          /* a pad with output traffic logs its link figures this often */
#define DS4_PRODUCT     0x05c4u         /* the DualShock 4 the stack's own output path takes */
#define DS4_OUT_LEN     75u             /* the one length that path accepts, report id included */
#define DS4_OUT_REPORT  0x11u
#define DS4_VALID_MOTOR 0x01u           /* field 0: the valid flags; the motors are fields 3 (right, weak) and 4 (left, strong) */
#define DS4_V2_PRODUCT  0x09ccu         /* the second revision: a whole report on the interrupt queue */
#define DS4_V2_OUT_LEN  78u             /* report 0x11 as a DualShock 4 takes it over Bluetooth, CRC32 last */
#define DS4_V2_HWCTL    0xc0u           /* field 1: an HID report (0x80) with a CRC32 (0x40); its poll interval bits left 0 */
#define DS4_V2_CRC_AT   74u
#define DS4_BT_OUTPUT   0xa2u           /* the Bluetooth HID header of an output report: the CRC starts with it */
#define DS4_XFERS       4u              /* a 09cc's are queued: running levels take one only while another is left for a stop */
#define DS4_BUF         128u            /* the stack reads DS4_OUT_LEN bytes after the report id */
#define DS4_REFRESH_MS  50u             /* running motors are written again this often */
#define DS4_LEASE_MS    2000u           /* running motors with no word from the frontend this long are stopped */

struct block {                          /* never freed */
    lkl_u64 in[N_IN][NODE_BYTES / sizeof(lkl_u64)], out[N_OUT][NODE_BYTES / sizeof(lkl_u64)];
    lkl_u8 in_buf[N_IN][CAP], out_buf[N_OUT][CAP];
};

/* Since the last log line.  Times are as the poller sees them (one pass per ms). */
struct link_stats {
    lkl_u32 in, in_bunched, in_late, in_gap_max;    /* input reports; arrived with the one before; gaps over 17 ms; longest gap */
    lkl_u32 out, out_depth, out_ms_max, out_full;   /* outputs queued; most at Sony at once; longest until sent; passes all were busy */
};

struct pad {
    lkl_u64 addr;                       /* the controller the block serves, 0 = no block yet */
    struct block *b;
    int live;                           /* plugged into the guest */
    lkl_u8 fifo[N_IN];                  /* input transfers in the order they were queued */
    lkl_u32 out_next;
    lkl_u32 out_open;                   /* bit n: out transfer n is at Sony, queued at out_at[n] */
    lkl_u64 out_at[N_OUT], in_at, stats_at;
    struct link_stats st;
};

struct seen { lkl_u64 addr, since; int verdict; };      /* 0 = settling, 1 = decided (claimed, or refused and said so) */

/* The frontend's latest word per player: written by ps5_bthid_ds4_rumble (one writer, the frontend's input thread), read by the poller.
 * seq is odd while it is being written. */
struct ds4_mail { lkl_u32 seq, levels; lkl_u64 addr; };        /* levels: strong | weak << 8 */

struct ds4_block {                      /* never freed, reused by its player for any controller */
    lkl_u64 x[DS4_XFERS][NODE_BYTES / sizeof(lkl_u64)];
    lkl_u8 buf[DS4_XFERS][DS4_BUF];
};

struct ds4 {                            /* poller-owned, per player */
    lkl_u64 addr;                       /* the controller, 0 = none yet */
    struct ds4_block *b;
    lkl_u32 seen;                       /* the mail applied */
    lkl_u32 want, sent;                 /* levels the frontend wants / the controller has from us (0 at first: Sony keeps it still) */
    lkl_u64 heard_at, sent_at, stats_at;
    lkl_u32 next, writes, refused;
    int last_rc;
};

static const struct ps5_bthid_env *g_env;
static struct ps5_bthid_env g_fw_env;
static struct pad g_pad[LKL_RAWHID_SLOTS];
static struct seen g_seen[BT_DEVICES];
static struct { lkl_u64 addr, what; const char *why; } g_skipped[BT_DEVICES];  /* each listed device left alone, as last logged */
static lkl_u64 g_last_scan;
static int g_scanned;
static struct { lkl_u32 slot, len, have; lkl_u8 type, data[LKL_RAWHID_REPORT_MAX]; } g_out;
static lkl_u8 g_records[BT_DEVICES * BT_RECORD_MAX];
static struct lkl_rawhid_info g_info;
static struct ds4_mail g_ds4_mail[PS5_BTHID_DS4_PLAYERS];
static struct ds4 g_ds4[PS5_BTHID_DS4_PLAYERS];
static lkl_u64 g_ds4_listed[BT_DEVICES];        /* connected 054c:05c4 / 09cc Sony's layer holds, as of the last scan (read by any thread) */
static lkl_u16 g_ds4_product[BT_DEVICES];       /* and each one's product (poller-owned) */
static int g_ds4_busy;                          /* a DualShock 4 runs, or was just told to stop: the poller looks every DS4_REFRESH_MS */
static lkl_thread_t g_thread;
static lkl_u32 g_stop, g_wake;                  /* g_wake: bumped to wake the poller */

static lkl_u64 rd(const lkl_u8 *p, unsigned bytes)      /* little-endian field */
{
    lkl_u64 v = 0;

    while (bytes--)
        v = v << 8 | p[bytes];
    return v;
}
static unsigned tail(lkl_u64 addr) { return (lkl_u16)addr; }      /* enough to tell pads apart in the log */

/* Transfer record fields, at the offsets this firmware uses. */
static void x_put64(lkl_u64 *x, lkl_u32 off, lkl_u64 v) { x[off / sizeof(*x)] = v; }
static lkl_u64 x_get64(const lkl_u64 *x, lkl_u32 off) { return __atomic_load_n(&x[off / sizeof(*x)], __ATOMIC_ACQUIRE); }
static int x_linked(const lkl_u64 *x) { return x_get64(x, 0) != 0 || x_get64(x, g_env->l.xfer_prev) != 0; }

static int word_fits(lkl_u32 off) { return off % sizeof(lkl_u64) == 0 && off + sizeof(lkl_u64) <= NODE_BYTES; }

static int layout_fits(const struct ps5_bthid_layout *l)
{
    return l->rec_size != 0 && l->rec_size <= BT_RECORD_MAX && l->rec_flags + sizeof(lkl_u32) <= l->rec_size &&
           l->rec_vendor + sizeof(lkl_u16) <= l->rec_size && l->rec_product + sizeof(lkl_u16) <= l->rec_size &&
           l->rec_version + sizeof(lkl_u16) <= l->rec_size && l->rec_name < l->rec_size && l->rec_name_len <= l->rec_size - l->rec_name &&
           l->table_count != 0 && l->table_count <= TABLE_MAX &&
           word_fits(l->xfer_prev) && word_fits(l->xfer_buf) && word_fits(l->xfer_len) && word_fits(l->xfer_callback) &&
           l->xfer_type < NODE_BYTES && l->xfer_prev != 0;
}

void ps5_bthid_set_env(const struct ps5_bthid_env *env)
{
    unsigned i;

    if (env != 0 && !layout_fits(&env->l)) {
        lkl_printf("bthid: off: this firmware's Bluetooth layout does not fit\n");
        env = 0;
    }
    g_env = env;
    for (i = 0; i < LKL_RAWHID_SLOTS; i++)
        g_pad[i] = (struct pad){ 0 };
    for (i = 0; i < BT_DEVICES; i++) {
        g_seen[i] = (struct seen){ 0 };
        g_skipped[i].addr = 0;
        __atomic_store_n(&g_ds4_listed[i], 0, __ATOMIC_RELAXED);
        g_ds4_product[i] = 0;
    }
    for (i = 0; i < PS5_BTHID_DS4_PLAYERS; i++) {
        g_ds4_mail[i] = (struct ds4_mail){ 0 };
        g_ds4[i] = (struct ds4){ 0 };
    }
    g_scanned = 0;
    g_out.have = 0;
    g_ds4_busy = 0;
    g_stop = 0;
}

/* Every firmware fact this file uses is optional: without any one of them the feature is off. */
static int firmware_has_all(void)
{
    static const enum ps5_fw_id ids[] = {
        PS5_FW_PS5_FUNC_BT_DEVICE_LIST, PS5_FW_PS5_FUNC_BT_CONN_STATE, PS5_FW_PS5_FUNC_BT_HID_DESCRIPTOR, PS5_FW_PS5_FUNC_BT_HID_SUBMIT,
        PS5_FW_PS5_FUNC_BT_LOCK, PS5_FW_PS5_FUNC_BT_UNLOCK, PS5_FW_PS5_FUNC_BT_RECORD_FIND, PS5_FW_PS5_FUNC_HID_BT_LOCK,
        PS5_FW_PS5_FUNC_HID_BT_UNLOCK, PS5_FW_PS5_DATA_HID_BT_TABLE, PS5_FW_PS5_SIZE_BT_LIST_RECORD, PS5_FW_PS5_OFF_BT_LIST_RECORD_FLAGS,
        PS5_FW_PS5_OFF_BT_LIST_RECORD_VENDOR, PS5_FW_PS5_OFF_BT_LIST_RECORD_PRODUCT, PS5_FW_PS5_OFF_BT_LIST_RECORD_VERSION,
        PS5_FW_PS5_OFF_BT_LIST_RECORD_NAME, PS5_FW_PS5_SIZE_BT_LIST_NAME, PS5_FW_PS5_CONST_BT_LIST_HID_FLAG,
        PS5_FW_PS5_CONST_BT_CONN_READY_MASK, PS5_FW_PS5_CONST_HID_BT_TABLE_COUNT, PS5_FW_PS5_CONST_HID_BT_ENTRY_BT,
        PS5_FW_PS5_OFF_HID_BT_ENTRY_ADDR, PS5_FW_PS5_OFF_BT_XFER_PREV, PS5_FW_PS5_OFF_BT_XFER_TYPE, PS5_FW_PS5_OFF_BT_XFER_BUF,
        PS5_FW_PS5_OFF_BT_XFER_LEN, PS5_FW_PS5_OFF_BT_XFER_CALLBACK, PS5_FW_PS5_CONST_BT_XFER_OUT, PS5_FW_PS5_CONST_BT_XFER_QUEUED,
        PS5_FW_PS5_CONST_BT_RECORD_BY_ADDRESS,
    };
    unsigned i;

    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        if (!ps5_fw_has(ids[i])) {
            lkl_printf("bthid: off: firmware ID %s did not resolve\n", ps5_fw_name(ids[i]));
            return 0;
        }
    return 1;
}

void ps5_bthid_bind(const struct ps5_bases *b)
{
    struct ps5_bthid_layout *l = &g_fw_env.l;

    if (!firmware_has_all()) {
        ps5_bthid_set_env(0);
        return;
    }
    g_fw_env.device_list = (int (*)(ps5_u64, void *, int, int))ps5_fw_text(PS5_FW_PS5_FUNC_BT_DEVICE_LIST, b);
    g_fw_env.conn_state = (int (*)(ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_BT_CONN_STATE, b);
    g_fw_env.descriptor = (int (*)(ps5_u64, void *, int))ps5_fw_text(PS5_FW_PS5_FUNC_BT_HID_DESCRIPTOR, b);
    g_fw_env.submit = (int (*)(ps5_u64, void *))ps5_fw_text(PS5_FW_PS5_FUNC_BT_HID_SUBMIT, b);
    g_fw_env.bt_lock = (int (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_BT_LOCK, b);
    g_fw_env.bt_unlock = (int (*)(int))ps5_fw_text(PS5_FW_PS5_FUNC_BT_UNLOCK, b);
    g_fw_env.record_find = (void *(*)(void *, unsigned, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_BT_RECORD_FIND, b);
    g_fw_env.hid_lock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_LOCK, b);
    g_fw_env.hid_unlock = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_HID_BT_UNLOCK, b);
    g_fw_env.hid_table = (void *const *)ps5_fw_text(PS5_FW_PS5_DATA_HID_BT_TABLE, b);
    g_fw_env.alloc = lkl_host_alloc_forever;
    l->rec_size = (ps5_u32)ps5_fw(PS5_FW_PS5_SIZE_BT_LIST_RECORD);
    l->rec_flags = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_LIST_RECORD_FLAGS);
    l->rec_vendor = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_LIST_RECORD_VENDOR);
    l->rec_product = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_LIST_RECORD_PRODUCT);
    l->rec_version = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_LIST_RECORD_VERSION);
    l->rec_name = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_LIST_RECORD_NAME);
    l->rec_name_len = (ps5_u32)ps5_fw(PS5_FW_PS5_SIZE_BT_LIST_NAME);
    l->hid_flag = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_BT_LIST_HID_FLAG);
    l->ready_mask = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_BT_CONN_READY_MASK);
    l->table_count = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_HID_BT_TABLE_COUNT);
    l->entry_transport_bt = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_HID_BT_ENTRY_BT);
    l->entry_addr = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_HID_BT_ENTRY_ADDR);
    l->xfer_prev = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_XFER_PREV);
    l->xfer_type = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_XFER_TYPE);
    l->xfer_buf = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_XFER_BUF);
    l->xfer_len = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_XFER_LEN);
    l->xfer_callback = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_BT_XFER_CALLBACK);
    l->xfer_type_out = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_BT_XFER_OUT);
    l->xfer_queued = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_BT_XFER_QUEUED);
    l->find_by_address = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_BT_RECORD_BY_ADDRESS);
    ps5_bthid_set_env(&g_fw_env);
}

/* Does Sony's HID layer own this address? */
static int sony_has(lkl_u64 addr)
{
    lkl_u32 i;
    int found = 0;

    g_env->hid_lock();
    for (i = 0; i < g_env->l.table_count && !found; i++) {
        const lkl_u8 *d = g_env->hid_table[i];

        found = d != 0 && *(const volatile lkl_u32 *)d == g_env->l.entry_transport_bt &&
                *(const volatile lkl_u64 *)(d + g_env->l.entry_addr) == addr;
    }
    g_env->hid_unlock();
    return found;
}

/* The stack can no longer reach any transfer of this block: all unlinked, or no record (hence no queue) of its address is left. */
static int finished(const struct pad *p)
{
    unsigned i, linked = 0;
    int done;

    if (g_env->bt_lock() != 0)
        return 0;                       /* the stack is down: nothing can be said */
    for (i = 0; i < N_IN; i++)
        linked += (unsigned)x_linked(p->b->in[i]);
    for (i = 0; i < N_OUT; i++)
        linked += (unsigned)x_linked(p->b->out[i]);
    done = linked == 0 || g_env->record_find(0, g_env->l.find_by_address, p->addr) == 0;
    (void)g_env->bt_unlock(0);
    return done;
}

/* Make a block the stack does not reach ready for a controller. */
static void prepare(struct pad *p, lkl_u64 addr)
{
    const struct ps5_bthid_layout *l = &g_env->l;
    unsigned i, k;

    for (i = 0; i < N_IN; i++) {
        lkl_u64 *x = p->b->in[i];

        for (k = 0; k < NODE_BYTES / sizeof(*x); k++)
            x[k] = 0;                   /* type zero: input */
        x_put64(x, l->xfer_buf, (lkl_u64)(unsigned long)p->b->in_buf[i]);
        x_put64(x, l->xfer_len, CAP);
        p->fifo[i] = (lkl_u8)i;
    }
    for (i = 0; i < N_OUT; i++) {
        lkl_u64 *x = p->b->out[i];

        for (k = 0; k < NODE_BYTES / sizeof(*x); k++)
            x[k] = 0;
        ((lkl_u8 *)x)[l->xfer_type] = (lkl_u8)l->xfer_type_out;
        x_put64(x, l->xfer_buf, (lkl_u64)(unsigned long)p->b->out_buf[i]);
    }
    p->out_next = 0;
    p->out_open = 0;
    p->in_at = 0;
    p->stats_at = 0;
    p->st = (struct link_stats){ 0 };
    p->addr = addr;
}

/* Queue a transfer.  0 = it is on the queue now (or, for a DualShock 4's output, taken). */
static int submit(lkl_u64 addr, lkl_u64 *x)
{
    const int rc = g_env->submit(addr, x);

    return rc == 0 || (lkl_u32)rc == g_env->l.xfer_queued ? 0 : rc;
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

/* The pad's block: its own from before, else one the stack has finished with, else a new one. */
static struct pad *pad_for(lkl_u64 addr)
{
    struct pad *p = pad_of(addr);
    unsigned i;

    if (p != 0)
        return p;
    for (i = 0; i < LKL_RAWHID_SLOTS; i++)
        if (g_pad[i].addr != 0 && !g_pad[i].live && finished(&g_pad[i])) {
            prepare(&g_pad[i], addr);
            return &g_pad[i];
        }
    p = pad_of(0);
    if (p == 0)
        return 0;
    p->b = g_env->alloc(sizeof(*p->b));
    if (p->b == 0)
        return 0;
    prepare(p, addr);
    return p;
}

/* A dropped device that has settled: give it to the guest if it is a gamepad. */
static void claim(lkl_u64 addr, const lkl_u8 *rec)
{
    const struct ps5_bthid_layout *l = &g_env->l;
    const unsigned vendor = (unsigned)rd(rec + l->rec_vendor, sizeof(lkl_u16));
    const unsigned product = (unsigned)rd(rec + l->rec_product, sizeof(lkl_u16));
    struct pad *p;
    unsigned i;
    int n, rc;

    n = g_env->descriptor(addr, g_info.rdesc, LKL_RAWHID_RDESC_MAX);
    if (n <= 0 || n > (int)LKL_RAWHID_RDESC_MAX) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, no report descriptor (rc=%x)\n", tail(addr), vendor, product, (unsigned)n);
        return;
    }
    if (!hid_is_gamepad(g_info.rdesc, (unsigned)n)) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, not a gamepad (descriptor %d bytes)\n", tail(addr), vendor, product, n);
        return;
    }
    p = pad_for(addr);
    if (p == 0) {
        lkl_printf("bthid: %04x %04x:%04x: skipped, %u controllers are already in use\n", tail(addr), vendor, product, LKL_RAWHID_SLOTS);
        return;
    }
    g_info.bus = HID_BUS_BLUETOOTH;
    g_info.vendor = (lkl_u16)vendor;
    g_info.product = (lkl_u16)product;
    g_info.version = (lkl_u16)rd(rec + l->rec_version, sizeof(lkl_u16));
    g_info.rdesc_len = (lkl_u32)n;
    for (i = 0; i + 1u < LKL_RAWHID_NAME_MAX && i < l->rec_name_len && rec[l->rec_name + i] != 0; i++)
        g_info.name[i] = (char)rec[l->rec_name + i];
    g_info.name[i] = 0;
    rc = lkl_dev_rawhid_plug((lkl_u32)(p - g_pad), &g_info);
    if (rc != 0) {
        lkl_printf("bthid: %04x %04x:%04x: the guest device refused it (%d)\n", tail(addr), vendor, product, rc);
        return;
    }
    p->live = 1;
    for (i = 0; i < N_IN; i++) {
        lkl_u64 *x = p->b->in[p->fifo[i]];

        if (x_get64(x, l->xfer_len) != CAP)     /* completed earlier: ours again.  Still CAP = never completed, maybe still queued. */
            x_put64(x, l->xfer_len, CAP);
        rc = submit(p->addr, x);
        if (rc != 0) {
            drop_pad(p, "input transfer refused", rc);
            return;
        }
    }
    lkl_printf("bthid: %04x %04x:%04x '%s' descriptor %d bytes: given to the guest\n", tail(addr), vendor, product, g_info.name, n);
}

static void skipped(unsigned i, lkl_u64 addr, unsigned vendor, unsigned product, unsigned state, const char *why);

static void scan(lkl_u64 now)
{
    const struct ps5_bthid_layout *l = &g_env->l;
    lkl_u8 present[BT_DEVICES] = { 0 }, live[LKL_RAWHID_SLOTS] = { 0 };
    lkl_u64 ds4[BT_DEVICES];
    lkl_u16 ds4_product[BT_DEVICES];
    unsigned nds4 = 0;
    int n, i;
    unsigned k;

    n = g_env->device_list(0, g_records, BT_DEVICES, 0);
    if (n < 0)
        n = 0;                          /* no stack, or no device at all */
    if (n > BT_DEVICES)
        n = BT_DEVICES;
    for (i = 0; i < n; i++) {
        const lkl_u8 *rec = g_records + (lkl_u32)i * l->rec_size;
        const lkl_u64 addr = rd(rec, sizeof(lkl_u64));
        const unsigned vendor = (unsigned)rd(rec + l->rec_vendor, sizeof(lkl_u16));
        const unsigned product = (unsigned)rd(rec + l->rec_product, sizeof(lkl_u16));
        struct seen *s = 0, *free_s = 0;
        struct pad *p;
        unsigned state;

        if (addr == 0)
            continue;
        state = (unsigned)g_env->conn_state(addr);
        if ((rd(rec + l->rec_flags, sizeof(lkl_u32)) & l->hid_flag) == 0) {
            skipped(i, addr, vendor, product, state, "skipped, not a HID device");
            continue;
        }
        if (state >= 8u * sizeof(l->ready_mask) || !(l->ready_mask >> state & 1u)) {
            skipped(i, addr, vendor, product, state, "skipped, not connected");
            continue;
        }
        if (vendor == HID_VENDOR_SONY && (product == DS4_PRODUCT || product == DS4_V2_PRODUCT) && sony_has(addr)) {
            ds4_product[nds4] = (lkl_u16)product;
            ds4[nds4++] = addr;         /* a DualShock 4 whose rumble the frontend may ask for */
            skipped(i, addr, vendor, product, state, "the PS5's controller (only its rumble goes through here)");
            continue;
        }
        if (vendor == 0 || vendor == HID_VENDOR_SONY || product == HID_PRODUCT_PSVR2_SENSE_L || product == HID_PRODUCT_PSVR2_SENSE_R) {
            skipped(i, addr, vendor, product, state, "skipped, the PS5's own controller or no USB ids");
            continue;                   /* Sony's own controllers are Sony's */
        }
        g_skipped[i].addr = 0;          /* judged below, which logs its own line */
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
    for (k = 0; k < BT_DEVICES; k++) {
        g_ds4_product[k] = k < nds4 ? ds4_product[k] : 0;
        __atomic_store_n(&g_ds4_listed[k], k < nds4 ? ds4[k] : 0, __ATOMIC_RELAXED);
    }
    for (k = 0; k < BT_DEVICES; k++)
        if (!present[k])
            g_seen[k] = (struct seen){ 0 };     /* gone: judge it afresh when it returns */
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        if (g_pad[k].live && !live[k])
            drop_pad(&g_pad[k], "disconnected", 0);
}

/* One line per listed device this file leaves alone, again only when what was found or why changes: nothing is passed over in silence. */
static void skipped(unsigned i, lkl_u64 addr, unsigned vendor, unsigned product, unsigned state, const char *why)
{
    const lkl_u64 what = (lkl_u64)vendor << 48 | (lkl_u64)product << 32 | state;

    if (g_skipped[i].addr == addr && g_skipped[i].what == what && g_skipped[i].why == why)
        return;
    g_skipped[i].addr = addr;
    g_skipped[i].what = what;
    g_skipped[i].why = why;
    lkl_printf("bthid: %04x %04x:%04x state %u: %s\n", tail(addr), vendor, product, state, why);
}

static void pump_input(struct pad *p, lkl_u64 now)
{
    const unsigned slot = (unsigned)(p - g_pad);
    const lkl_u32 len_at = g_env->l.xfer_len;
    lkl_u8 order[N_IN], done[N_IN];
    unsigned i, keep = 0, ndone = 0;

    for (i = 0; i < N_IN; i++) {
        if (x_get64(p->b->in[p->fifo[i]], len_at) == CAP)
            order[keep++] = p->fifo[i];
        else
            done[ndone++] = p->fifo[i];
    }
    if (ndone != 0) {
        const lkl_u32 gap = p->in_at != 0 ? (lkl_u32)(now - p->in_at) : 0;

        p->in_at = now;
        p->st.in += ndone;
        p->st.in_bunched += ndone - 1u;
        p->st.in_late += gap > 17u;
        if (gap > p->st.in_gap_max)
            p->st.in_gap_max = gap;
    }
    for (i = 0; i < ndone; i++) {
        lkl_u64 *x = p->b->in[done[i]];
        const lkl_u64 len = x_get64(x, len_at);         /* acquire: the stack wrote the bytes before the length */
        int rc;

        if (len != 0 && len <= LKL_RAWHID_REPORT_MAX)
            (void)lkl_dev_rawhid_input(slot, p->b->in_buf[done[i]], (lkl_u32)len);     /* a guest that does not read drops reports */
        x_put64(x, len_at, CAP);
        order[keep + i] = done[i];
        rc = submit(p->addr, x);
        if (rc != 0) {
            x_put64(x, len_at, 0);      /* not queued */
            drop_pad(p, "input transfer refused", rc);
            return;
        }
    }
    for (i = 0; i < N_IN; i++)
        p->fifo[i] = order[i];
}

/* Note the output transfers Sony has finished with, and log the pad's figures. */
static void account(struct pad *p, lkl_u64 now)
{
    unsigned i;

    for (i = 0; i < N_OUT; i++)
        if ((p->out_open >> i & 1u) && !x_linked(p->b->out[i])) {
            const lkl_u32 ms = (lkl_u32)(now - p->out_at[i]);

            p->out_open &= ~(1u << i);
            if (ms > p->st.out_ms_max)
                p->st.out_ms_max = ms;
        }
    if (now - p->stats_at < STATS_MS)
        return;
    if (p->st.out != 0)
        lkl_printf("bthid: %04x: link: in %u (bunched %u, late %u, longest gap %u ms), out %u (depth %u, longest %u ms, all busy %u)\n",
                   tail(p->addr), p->st.in, p->st.in_bunched, p->st.in_late, p->st.in_gap_max, p->st.out, p->st.out_depth,
                   p->st.out_ms_max, p->st.out_full);
    p->st = (struct link_stats){ 0 };
    p->stats_at = now;
}

static void pump_output(lkl_u64 now)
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
        for (i = 0; i < N_OUT && x_linked(p->b->out[(p->out_next + i) % N_OUT]); i++)
            ;
        if (i == N_OUT) {
            /* All waiting for the radio: keep the report.  A transfer left linked by a connection record the stack discarded is queued
             * on nothing; queueing it again frees it (the stack refuses one that really is queued). */
            (void)g_env->submit(p->addr, p->b->out[p->out_next]);
            p->st.out_full++;
            return;
        }
        {
            const unsigned at = (p->out_next + i) % N_OUT;
            lkl_u64 *x = p->b->out[at];
            int rc;

            dev_memcpy(p->b->out_buf[at], g_out.data, g_out.len);
            x_put64(x, g_env->l.xfer_len, g_out.len);
            rc = submit(p->addr, x);
            if (rc != 0) {
                drop_pad(p, "output transfer refused", rc);
            } else {
                lkl_u32 depth = 0, open;

                p->out_open |= 1u << at;
                p->out_at[at] = now;
                p->st.out++;
                for (open = p->out_open; open != 0; open &= open - 1u)
                    depth++;
                if (depth > p->st.out_depth)
                    p->st.out_depth = depth;
            }
            p->out_next = (at + 1u) % N_OUT;
            g_out.have = 0;
        }
    }
}

static int ds4_listed(lkl_u64 addr)
{
    unsigned k;

    for (k = 0; k < BT_DEVICES; k++)
        if (__atomic_load_n(&g_ds4_listed[k], __ATOMIC_RELAXED) == addr)
            return 1;
    return 0;
}

static unsigned ds4_product_of(lkl_u64 addr)            /* poller only */
{
    unsigned k;

    for (k = 0; k < BT_DEVICES; k++)
        if (__atomic_load_n(&g_ds4_listed[k], __ATOMIC_RELAXED) == addr)
            return g_ds4_product[k];
    return 0;
}

static lkl_u32 crc32_byte(lkl_u32 c, lkl_u8 b)          /* CRC-32 (IEEE, reflected) */
{
    unsigned k;

    c ^= b;
    for (k = 0; k < 8u; k++)
        c = c >> 1 ^ (0xedb88320u & (0u - (c & 1u)));
    return c;
}

/* Hand the controller `levels` (strong | weak << 8): through the stack's DualShock 4 output for a 05c4, as a whole report on the
 * interrupt queue for a 09cc.  0 = taken. */
static int ds4_write(struct ds4 *d, lkl_u32 levels)
{
    const struct ps5_bthid_layout *l = &g_env->l;
    const int v2 = ds4_product_of(d->addr) == DS4_V2_PRODUCT;
    lkl_u64 *x;
    lkl_u8 *buf;
    unsigned i, k, free_x = 0;
    lkl_u32 crc;
    int rc;

    if (d->b == 0 && (d->b = g_env->alloc(sizeof(*d->b))) == 0)
        return -1;
    for (k = 0; k < DS4_XFERS; k++)
        free_x += !x_linked(d->b->x[k]);
    if (free_x == 0 || (levels != 0 && free_x < 2u))
        return -2;                      /* the stack still has them queued (the last one free is for a stop) */
    for (i = 0; x_linked(d->b->x[(d->next + i) % DS4_XFERS]); i++)
        ;
    i = (d->next + i) % DS4_XFERS;
    d->next = (i + 1u) % DS4_XFERS;
    x = d->b->x[i];
    buf = d->b->buf[i];
    for (k = 0; k < DS4_BUF; k++)
        buf[k] = 0;
    buf[0] = DS4_OUT_REPORT;            /* the stack's DualShock 4 output clears it when it takes the fields */
    if (v2) {
        buf[1] = DS4_V2_HWCTL;
        buf[3] = DS4_VALID_MOTOR;
        buf[6] = (lkl_u8)(levels >> 8); /* right, the weak motor */
        buf[7] = (lkl_u8)levels;        /* left, the strong motor */
        crc = crc32_byte(0xffffffffu, DS4_BT_OUTPUT);
        for (k = 0; k < DS4_V2_CRC_AT; k++)
            crc = crc32_byte(crc, buf[k]);
        crc = ~crc;
        for (k = 0; k < 4u; k++)
            buf[DS4_V2_CRC_AT + k] = (lkl_u8)(crc >> (8u * k));
    } else {
        buf[1] = DS4_VALID_MOTOR;
        buf[4] = (lkl_u8)(levels >> 8); /* right, the weak motor */
        buf[5] = (lkl_u8)levels;        /* left, the strong motor */
    }
    for (k = 0; k < NODE_BYTES / sizeof(*x); k++)
        x[k] = 0;
    ((lkl_u8 *)x)[l->xfer_type] = (lkl_u8)l->xfer_type_out;
    x_put64(x, l->xfer_buf, (lkl_u64)(unsigned long)buf);
    x_put64(x, l->xfer_len, v2 ? DS4_V2_OUT_LEN : DS4_OUT_LEN);
    rc = submit(d->addr, x);
    if (rc == 0)
        d->writes++;
    else
        d->refused++;
    if (rc != d->last_rc) {
        if (rc != 0)
            lkl_printf("bthid: %04x: DualShock 4 rumble %02x/%02x not taken (rc=%x)\n", tail(d->addr), levels & 0xffu, levels >> 8,
                       (unsigned)rc);
        else if (d->last_rc != 0)
            lkl_printf("bthid: %04x: DualShock 4 rumble taken again\n", tail(d->addr));
        d->last_rc = rc;
    }
    return rc;
}

/* The frontend's words, a lapsed lease, Sony's writes over running motors: the controllers get what they should. */
static void ds4_pump(lkl_u64 now)
{
    unsigned p;
    int busy = 0;

    for (p = 0; p < PS5_BTHID_DS4_PLAYERS; p++) {
        struct ds4_mail *m = &g_ds4_mail[p];
        struct ds4 *d = &g_ds4[p];
        const lkl_u32 seq = __atomic_load_n(&m->seq, __ATOMIC_ACQUIRE);

        if (seq != d->seen && !(seq & 1u)) {
            const lkl_u64 addr = __atomic_load_n(&m->addr, __ATOMIC_RELAXED);
            const lkl_u32 levels = __atomic_load_n(&m->levels, __ATOMIC_RELAXED);

            if (__atomic_load_n(&m->seq, __ATOMIC_ACQUIRE) == seq) {
                d->seen = seq;
                if (addr != d->addr) {
                    if (d->addr != 0 && d->sent != 0 && ds4_listed(d->addr))
                        (void)ds4_write(d, 0);  /* another controller for this player: the old one stops */
                    lkl_printf("bthid: %04x: DualShock 4 of player %u: rumble through the stack's DualShock 4 output\n", tail(addr), p + 1u);
                    d->addr = addr;
                    d->sent = 0;
                    d->last_rc = 0;
                    d->writes = d->refused = 0;
                    d->stats_at = now;
                }
                d->want = levels;
                d->heard_at = now;
            }
        }
        if (d->addr == 0)
            continue;
        if (d->want != 0 && now - d->heard_at >= DS4_LEASE_MS) {
            lkl_printf("bthid: %04x: DualShock 4 rumble: no word from the frontend for %u ms, stopped\n", tail(d->addr), DS4_LEASE_MS);
            d->want = 0;
        }
        if (!ds4_listed(d->addr)) {
            d->sent = 0;                /* gone: nothing runs; it returns still */
            continue;
        }
        if (d->sent != d->want || (d->want != 0 && now - d->sent_at >= DS4_REFRESH_MS)) {
            if (ds4_write(d, d->want) == 0) {
                d->sent = d->want;
                d->sent_at = now;
            }
        }
        busy |= d->want != 0 || d->sent != d->want;
        if (now - d->stats_at >= STATS_MS) {
            if (d->writes != 0 || d->refused != 0)
                lkl_printf("bthid: %04x: DualShock 4 rumble: %u writes, %u not taken\n", tail(d->addr), d->writes, d->refused);
            d->writes = d->refused = 0;
            d->stats_at = now;
        }
    }
    g_ds4_busy = busy;
}

int ps5_bthid_ds4_rumble(ps5_u32 player, ps5_u64 addr, ps5_u8 strong, ps5_u8 weak)
{
    struct ds4_mail *m;
    lkl_u32 seq;

    if (g_env == 0 || __atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) != 0)
        return LKL_ENXIO;
    if (player >= PS5_BTHID_DS4_PLAYERS || addr == 0)
        return LKL_EINVAL;
    if ((strong | weak) != 0 && !ds4_listed(addr))
        return LKL_ENODEV;              /* not a connected DualShock 4 of Sony's (a stop is always taken) */
    m = &g_ds4_mail[player];
    seq = __atomic_load_n(&m->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&m->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&m->addr, addr, __ATOMIC_RELAXED);
    __atomic_store_n(&m->levels, (lkl_u32)strong | (lkl_u32)weak << 8, __ATOMIC_RELAXED);
    __atomic_store_n(&m->seq, seq + 2u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_wake, 1u, __ATOMIC_RELEASE);
    lkl_host_wake(&g_wake);
    return 0;
}

int ps5_bthid_tick(ps5_u64 now)
{
    unsigned k;
    int streaming = 0;

    if (g_env == 0)
        return 0;
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        if (g_pad[k].live) {
            pump_input(&g_pad[k], now);
            account(&g_pad[k], now);
        }
    pump_output(now);
    if (!g_scanned || now - g_last_scan >= SCAN_MS) {
        g_scanned = 1;
        g_last_scan = now;
        scan(now);
    }
    ds4_pump(now);
    for (k = 0; k < LKL_RAWHID_SLOTS; k++)
        streaming |= g_pad[k].live;
    return streaming;
}

static void poller(void *arg)
{
    (void)arg;
    for (;;) {
        const lkl_u32 seq = __atomic_load_n(&g_wake, __ATOMIC_ACQUIRE);
        lkl_u32 ms;

        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) != 0)
            break;
        ms = ps5_bthid_tick(host_op_time() / 1000000u) ? 1u : g_ds4_busy ? DS4_REFRESH_MS : PS5_BTHID_IDLE_MS;
        (void)lkl_host_wait_ms_teardown(&g_wake, seq, ms);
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
    unsigned p;
    int rc;

    __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);     /* from here ps5_bthid_ds4_rumble refuses */
    if (g_thread != 0) {
        __atomic_add_fetch(&g_wake, 1u, __ATOMIC_RELEASE);
        lkl_host_wake(&g_wake);
        rc = lkl_host_thread_join_bounded(g_thread, 3000);
        if (rc != 0)
            return rc;                  /* the poller may still write: leave the controllers to it */
        g_thread = 0;
    }
    if (g_env == 0)
        return 0;
    for (p = 0; p < PS5_BTHID_DS4_PLAYERS; p++) {
        struct ds4 *d = &g_ds4[p];

        if (d->addr != 0 && d->sent != 0 && ds4_listed(d->addr) && ds4_write(d, 0) == 0) {
            d->sent = 0;
            lkl_printf("bthid: %04x: DualShock 4 rumble stopped for the halt\n", tail(d->addr));
        }
    }
    return 0;
}
