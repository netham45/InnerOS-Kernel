/*
 * dev_input.c - virtio-input devices (virtio device id 18, virtio-mmio): scanout keyboard/tablet plus opt-in touchpad/gamepad.
 *
 * The guest's virtio_input driver builds evdev devices from the config space it reads:
 *   keyboard: EV_KEY 1..248, EV_LED (num/caps/scroll lock);
 *   tablet:   EV_KEY BTN_LEFT .. BTN_BACK (0x110 .. 0x116), EV_REL REL_HWHEEL/REL_WHEEL, EV_ABS ABS_X/ABS_Y 0 .. LKL_INPUT_ABS_MAX (the tablet maps onto whatever the scanout size is).
 *   mouse:    EV_KEY BTN_LEFT .. BTN_EXTRA (0x110 .. 0x114), EV_REL REL_X/REL_Y/REL_HWHEEL/REL_WHEEL/REL_WHEEL_HI_RES/REL_HWHEEL_HI_RES, no ABS, no INPUT_PROP; raw deltas, the guest's libinput does the acceleration (LKL_BOOT_F_PAD_INPUT)
 *   touchpad: two MT slots in native pad coordinates (0..1919, 0..1079), ABS_X/Y primary-pointer emulation like Linux INPUT_MT_POINTER, BTN_LEFT for a pad press;
 *   gamepads: four independent hotplug slots, buttons, sticks, triggers, dpad axes and FF_RUMBLE.
 * All: ID_NAME, no serial, DEVIDS {BUS_VIRTUAL, 0x1af4, product, 1}; keyboard/tablet have no INPUT_PROP.
 *
 * QUEUES.  eventq (0): the driver posts empty 8-byte buffers (struct virtio_input_event); the core owns them until an event arrives (asynchronous queue: completions may come from any
 * thread through dev_virtio_req_complete). Gamepad lifecycle messages share eventq so they cannot overtake old reports.
 * statusq (1): gamepad rumble, or LED / sound events (ignored).
 *
 * EVENTS.  lkl_dev_input_post() appends a batch to a 512-entry FIFO and drains it into the posted buffers, in order: one drainer at a time (a producer that finds the drain running
 * leaves its events to it), so the used ring order is the event order.  A batch that does not fit is dropped whole (counted) and the next batch that fits is preceded by SYN_DROPPED.
 * A device reset (status = 0) forgets the buffers the guest had posted (its queue starts again); queued events stay.
 */
#include "dev_internal.h"
#include "lkl_ft.h"
#include "lkl_mw.h"

#define IN_RING          512u
#define IN_CFG_LEN       136
#define IN_CFG_SELECT    0
#define IN_CFG_SUBSEL    1
#define IN_CFG_SIZE      2
#define IN_CFG_UNION     8
#define IN_UNION_MAX     128

#define VIN_CFG_UNSET        0x00
#define VIN_CFG_ID_NAME      0x01
#define VIN_CFG_ID_SERIAL    0x02
#define VIN_CFG_ID_DEVIDS    0x03
#define VIN_CFG_PROP_BITS    0x10
#define VIN_CFG_EV_BITS      0x11
#define VIN_CFG_ABS_INFO     0x12

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define EV_LED 0x11
#define EV_FF  0x15
#define FF_RUMBLE 0x50
/* Private LKL virtio-input protocol, mirrored in kernel/drivers/virtio/virtio_input.c. The length of this config
 * query identifies a managed pad; eventq lifecycle is (VIN_PAD_LIFECYCLE, generation, online). Statusq EV_FF
 * carries (generation, strong | weak << 16). A generation is odd while connected and even while disconnected. */
#define VIN_CFG_LKL_PAD      0x80
#define VIN_PAD_LIFECYCLE    0xffff
#define SYN_REPORT  0
#define SYN_DROPPED 3
#define BTN_LEFT 0x110
#define BTN_BACK 0x116
#define BTN_GAMEPAD 0x130
#define BTN_THUMBR  0x13e
#define BTN_TOUCH   0x14a
#define BTN_TOOL_FINGER 0x145
#define BTN_TOOL_DOUBLETAP 0x14d
#define BTN_DPAD_UP 0x220
#define BTN_DPAD_RIGHT 0x223
#define ABS_X 0
#define ABS_Y 1
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39

#define IN_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct in_dev {
    struct dev_vdev dev;            /* first member: dev_virtio's release frees the container */
    u32 kind;
    u8 config[IN_CFG_LEN] __attribute__((aligned(8)));
    void *lock;                     /* lkl_host_hlock: held, ring, flags */
    struct dev_vreq *held_head, *held_tail;     /* eventq buffers the guest posted (req->next) */
    struct lkl_input_event ring[IN_RING];
    u32 rd, wr;                     /* indices count up */
    lkl_u64 ring_ts[IN_RING];       /* lkl_mw_now() when each ring slot was queued (0 = not measured): the "input.queue" latency site */
    int draining;
    int resync;                     /* a batch was dropped: SYN_DROPPED first */
    u16 generation, sent_generation;
    char pad_name[LKL_INPUT_PAD_NAME_MAX];      /* gamepads: the model plugged in now, "" = unknown */
    struct lkl_input_rumble rumble;
    u64 posted, delivered, dropped; /* events */
    u64 bufs_in;                    /* eventq buffers the guest handed over (a driver that never fills its queue has none) */
    u64 l_posted, l_delivered, l_bufs;  /* what the last trace line showed */
    int stopping;
    struct in_dev *next;
};

static struct in_dev *in_list;

static struct in_dev *
in_find(u32 kind)
{
    struct in_dev *in;

    for (in = in_list; in != NULL; in = in->next)
        if (in->kind == kind)
            return in;
    return NULL;
}

#ifdef LKL_DEV_TEST
/* Host tests (tests/core_gpu_host_wl.inc) watch what a presenter posts without a guest driver behind the devices: a hook that sees every batch first (0 = the device path continues). */
int (*dev_input_test_hook)(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n);
#endif

/* ---- config space ----------------------------------------------------------------------------------------------------------------------------------------- */

static void
set_bits(u8 *bm, const u32 *codes, u32 n)
{
    u32 i;

    for (i = 0; i < n; i++)
        bm[codes[i] >> 3] |= (u8)(1u << (codes[i] & 7));
}

/* The union for (select, subsel): returns the byte count (0 = the query has no answer). */
static u32
in_answer(const struct in_dev *in, u8 select, u8 sub, u8 *out)
{
    u32 n = 0, i;
    static const char *const names[] = { "InnerOS Keyboard", "InnerOS Tablet", "InnerOS Touchpad", NULL, "InnerOS Mouse" };
    int pad = lkl_input_is_gamepad(in->kind);
    dev_memset(out, 0, IN_UNION_MAX);
    switch (select) {
    case VIN_CFG_ID_NAME: {
        const char *s = !pad ? names[in->kind] : in->pad_name[0] != 0 ? in->pad_name : "InnerOS Controller";

        while (s[n] != '\0') {
            out[n] = (u8)s[n];
            n++;
        }
        return n;
    }
    case VIN_CFG_ID_DEVIDS:
        out[0] = 0x06;              /* bustype BUS_VIRTUAL */
        out[2] = 0xf4; out[3] = 0x1a;                       /* vendor 0x1af4 */
        /* Pads are product 7: Steam and SDL keep names by these ids, and 5 is what the pad was when it was named otherwise. */
        out[4] = (u8)(pad ? 7 : in->kind == LKL_INPUT_KEYBOARD ? 1 : in->kind == LKL_INPUT_TABLET ? 3 : in->kind + 2);
        out[6] = 1;                 /* version */
        return 8;
    case VIN_CFG_LKL_PAD:
        return pad ? 1 : 0;
    case VIN_CFG_PROP_BITS:
        if (in->kind == LKL_INPUT_TOUCHPAD) {
            out[0] = 0x05;          /* INPUT_PROP_POINTER | INPUT_PROP_BUTTONPAD */
            return 1;
        }
        return 0;
    case VIN_CFG_EV_BITS:
        if (in->kind == LKL_INPUT_KEYBOARD) {
            if (sub == EV_KEY) {
                for (i = 1; i <= 248; i++)
                    out[i >> 3] |= (u8)(1u << (i & 7));
                return 248 / 8 + 1;
            }
            if (sub == EV_LED) {
                out[0] = 0x07;      /* LED_NUML, LED_CAPSL, LED_SCROLLL */
                return 1;
            }
            return 0;
        }
        if (in->kind == LKL_INPUT_TOUCHPAD) {
            if (sub == EV_SYN) {
                out[0] = (1u << EV_SYN) | (1u << EV_KEY) | (1u << EV_ABS);
                return 1;
            }
            if (sub == EV_KEY) {
                static const u32 btn[] = { BTN_LEFT, BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP };

                set_bits(out, btn, IN_ARRAY_LEN(btn));
                return BTN_TOOL_DOUBLETAP / 8 + 1;
            }
            if (sub == EV_ABS) {
                static const u32 axes[] = { ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y };

                set_bits(out, axes, IN_ARRAY_LEN(axes));
                return ABS_MT_TRACKING_ID / 8 + 1;
            }
            return 0;
        }
        if (in->kind == LKL_INPUT_MOUSE) {
            if (sub == EV_SYN) {
                out[0] = (1u << EV_SYN) | (1u << EV_KEY) | (1u << EV_REL);
                return 1;
            }
            if (sub == EV_KEY) {
                static const u32 btn[] = { BTN_LEFT, BTN_LEFT + 1, BTN_LEFT + 2, BTN_LEFT + 3, BTN_LEFT + 4 };    /* LEFT, RIGHT, MIDDLE, SIDE, EXTRA */

                set_bits(out, btn, IN_ARRAY_LEN(btn));
                return (BTN_LEFT + 4) / 8 + 1;
            }
            if (sub == EV_REL) {
                static const u32 rel[] = { 0, 1, 6, 8, 0x0b, 0x0c };      /* REL_X, REL_Y, REL_HWHEEL, REL_WHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES */

                set_bits(out, rel, IN_ARRAY_LEN(rel));
                return 0x0c / 8 + 1;
            }
            return 0;                   /* no ABS, no INPUT_PROP */
        }
        if (pad) {
            if (sub == EV_SYN) {
                out[0] = (1u << EV_SYN) | (1u << EV_KEY) | (1u << EV_ABS);
                return 1;
            }
            if (sub == EV_KEY) {
                static const u32 btn[] = {
                    BTN_GAMEPAD, 0x131, 0x133, 0x134,    /* SOUTH, EAST, NORTH, WEST */
                    0x136, 0x137, 0x138, 0x139,          /* TL, TR, TL2, TR2 */
                    0x13a, 0x13b, 0x13c, 0x13d, BTN_THUMBR, /* SELECT, START, MODE, THUMBL, THUMBR */
                    BTN_DPAD_UP, 0x221, 0x222, BTN_DPAD_RIGHT
                };

                set_bits(out, btn, IN_ARRAY_LEN(btn));
                return BTN_DPAD_RIGHT / 8 + 1;
            }
            if (sub == EV_ABS) {
                static const u32 axes[] = { 0, 1, 2, 3, 4, 5, 16, 17 }; /* X, Y, Z, RX, RY, RZ, HAT0X, HAT0Y */

                set_bits(out, axes, IN_ARRAY_LEN(axes));
                return 17 / 8 + 1;
            }
            if (sub == EV_FF) {
                out[FF_RUMBLE / 8] = 1u << (FF_RUMBLE % 8);
                return FF_RUMBLE / 8 + 1;
            }
            return 0;
        }
        if (sub == EV_KEY) {
            static const u32 btn[] = { BTN_LEFT, BTN_LEFT + 1, BTN_LEFT + 2, BTN_LEFT + 3, BTN_LEFT + 4, BTN_LEFT + 5, BTN_BACK };

            set_bits(out, btn, sizeof(btn) / sizeof(btn[0]));
            return BTN_BACK / 8 + 1;
        }
        if (sub == EV_REL) {
            static const u32 rel[] = { 6, 8 };      /* REL_HWHEEL, REL_WHEEL */

            set_bits(out, rel, 2);
            return 8 / 8 + 1;
        }
        if (sub == EV_ABS) {
            out[0] = 0x03;          /* ABS_X, ABS_Y */
            return 1;
        }
        return 0;
    case VIN_CFG_ABS_INFO:
        if (in->kind == LKL_INPUT_TABLET && sub <= 1) {
            u32 max = LKL_INPUT_ABS_MAX;

            dev_memcpy(out + 4, &max, 4);                   /* struct virtio_input_absinfo { min, max, fuzz, flat, res } */
            return 20;
        }
        if (in->kind == LKL_INPUT_TOUCHPAD) {
            u32 min = 0, max, res = 0;

            switch (sub) {
            case ABS_MT_SLOT: max = 1; break;
            case ABS_MT_TRACKING_ID: min = (u32)-1; max = 65535; break;
            /* Match hid-playstation's raw 1920x1080 MT range; Linux INPUT_MT_POINTER also exposes ABS_X/Y.  The position axes carry the SAME resolution (units/mm; the pad is ~64 mm wide for 1920 units): with
             * res = 0 libinput assumes a small default pad size and scales the 16:9 pad anisotropically with mis-tuned acceleration. */
            case ABS_X: case ABS_MT_POSITION_X: max = 1919; res = LKL_INPUT_TOUCHPAD_RES; break;
            case ABS_Y: case ABS_MT_POSITION_Y: max = 1079; res = LKL_INPUT_TOUCHPAD_RES; break;
            default: return 0;
            }
            dev_memcpy(out, &min, 4);
            dev_memcpy(out + 4, &max, 4);
            dev_memcpy(out + 16, &res, 4);
            return 20;
        }
        if (pad) {
            u32 min = 0, max = 255;

            switch (sub) {
            case 0: case 1: case 2: case 3: case 4: case 5: break; /* X/Y/Z/RX/RY/RZ */
            case 16: case 17: min = (u32)-1; max = 1; break;       /* HAT0X/HAT0Y */
            default: return 0;
            }
            dev_memcpy(out, &min, 4);
            dev_memcpy(out + 4, &max, 4);
            return 20;
        }
        return 0;
    default:                        /* ID_SERIAL, unknown */
        return 0;
    }
}

/* The driver wrote select / subsel: publish the answer (size, then data) into the config bytes. */
static void
in_config_write(struct dev_vdev *dev, int offset, int size)
{
    struct in_dev *in = (struct in_dev *)dev;
    u8 buf[IN_UNION_MAX];
    u32 n, i;

    if (offset > IN_CFG_SUBSEL || size <= 0)
        return;                     /* only select / subsel (bytes 0 and 1) trigger a lookup */
    n = in_answer(in, in->config[IN_CFG_SELECT], in->config[IN_CFG_SUBSEL], buf);
    for (i = 0; i < IN_UNION_MAX; i++)
        __atomic_store_n(&in->config[IN_CFG_UNION + i], buf[i], __ATOMIC_RELAXED);
    __atomic_store_n(&in->config[IN_CFG_SIZE], (u8)n, __ATOMIC_RELEASE);
}
#ifdef LKL_DEV_TEST
/* Exercise the same select/subsel config write that a guest performs, on a registered device. */
int dev_input_test_config(lkl_u32 kind, u8 select, u8 sub, u8 *size, u8 *data)
{
    struct in_dev *in = in_find(kind);
    if (in == NULL)
        return LKL_ENXIO;
    in->config[IN_CFG_SELECT] = select;
    in->config[IN_CFG_SUBSEL] = sub;
    in_config_write(&in->dev, IN_CFG_SELECT, 2);
    *size = in->config[IN_CFG_SIZE];
    dev_cfg_read(data, in->config + IN_CFG_UNION, IN_UNION_MAX);
    return 0;
}
#endif

/* ---- events ------------------------------------------------------------------------------------------------------------------------------------------------- */

static int
deliver(struct in_dev *in, struct dev_vreq *req, const struct lkl_input_event *ev)
{
    u32 i;

    for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++)
        if (req->buf_write[i] && req->buf[i].iov_len >= sizeof(*ev)) {
            dev_memcpy(req->buf[i].iov_base, ev, sizeof(*ev));
            if (!lkl_host_is_dead())
                dev_virtio_req_complete(req, sizeof(*ev));
            __atomic_add_fetch(&in->delivered, 1, __ATOMIC_RELAXED);
            return 1;
        }
    if (!lkl_host_is_dead())
        dev_virtio_req_complete(req, 0);     /* a buffer that cannot hold an event: hand it back unused (the event stays queued) */
    return 0;
}

static void
in_drain(struct in_dev *in)
{
    lkl_host_hlock_lock(in->lock);
    if (in->draining || in->stopping) {
        lkl_host_hlock_unlock(in->lock);
        return;
    }
    in->draining = 1;
    for (;;) {
        struct dev_vreq *req;
        struct lkl_input_event ev;
        lkl_u64 queued_at;
        const u16 generation = in->generation;
        const int lifecycle = generation != in->sent_generation;

        if (in->held_head == NULL || (!lifecycle && in->rd == in->wr) || in->stopping) {
            in->draining = 0;
            lkl_host_hlock_unlock(in->lock);
            return;
        }
        req = in->held_head;
        in->held_head = req->next;
        if (in->held_head == NULL)
            in->held_tail = NULL;
        req->next = NULL;
        ev = lifecycle ? (struct lkl_input_event){ VIN_PAD_LIFECYCLE, generation, generation & 1 }
                       : in->ring[in->rd % IN_RING];
        queued_at = lifecycle ? 0 : in->ring_ts[in->rd % IN_RING];
        lkl_host_hlock_unlock(in->lock);
        {
            lkl_u64 ft0 = lkl_ft_tsc();
            int ft_ok = deliver(in, req, &ev);

            LKL_FT_END("inp.event", ft0);               /* function timers: one input event copied into a held guest buffer + used ring + interrupt */
            if (ft_ok && queued_at != 0) {              /* queued by the host -> in a guest buffer: the time an event waited for a drainer or for the guest to post buffers (>= 5 ms prints a `ps5: mw input.queue` line) */
                lkl_u64 now = lkl_mw_now();

                if (now > queued_at)
                    lkl_mw_latency(LKL_MW_SITE("input.queue"), now - queued_at);
            }
            lkl_host_hlock_lock(in->lock);
            if (ft_ok && lifecycle)
                in->sent_generation = generation;
            else if (ft_ok && generation == in->generation)
                in->rd++;           /* no dequeue from the new generation after an unplug */
        }
    }
}

static int
in_enqueue(struct dev_vdev *dev, int q, struct dev_vreq *req)
{
    struct in_dev *in = (struct in_dev *)dev;

    if (q != 0) {
        u32 i;

        if (lkl_input_is_gamepad(in->kind))
            for (i = 0; i < req->buf_count && i < DEV_VIRTIO_REQ_MAX_BUFS; i++) {
                struct lkl_input_event ev;

                if (req->buf_write[i] || req->buf[i].iov_len < sizeof(ev))
                    continue;
                dev_memcpy(&ev, req->buf[i].iov_base, sizeof(ev));
                lkl_host_hlock_lock(in->lock);
                if (ev.type == EV_FF && (in->generation & 1) && ev.code == in->generation) {
                    in->rumble.strong = (u16)ev.value;
                    in->rumble.weak = (u16)((u32)ev.value >> 16);
                }
                lkl_host_hlock_unlock(in->lock);
                break;
            }
        dev_virtio_req_complete(req, 0);
        return 0;
    }
    lkl_host_hlock_lock(in->lock);
    in->bufs_in++;
    req->next = NULL;
    if (in->held_tail != NULL)
        in->held_tail->next = req;
    else
        in->held_head = req;
    in->held_tail = req;
    lkl_host_hlock_unlock(in->lock);
    in_drain(in);
    return 0;
}

static void
in_reset(struct dev_vdev *dev)
{
    struct in_dev *in = (struct in_dev *)dev;

    lkl_host_hlock_lock(in->lock);
    in->held_head = in->held_tail = NULL;   /* the driver's queue starts again: those buffers are void */
    if (lkl_input_is_gamepad(in->kind)) {
        /* A rebind needs a new registration even if the physical pad did not change. */
        in->sent_generation = in->generation & ~1u;
        in->rumble = (struct lkl_input_rumble){0};
    }
    lkl_host_hlock_unlock(in->lock);
}

static int
in_check_features(struct dev_vdev *dev)
{
    return (dev->driver_features & ~dev->device_features) == 0 ? 0 : -LKL_EINVAL;
}

static void
in_shutdown(struct dev_vdev *dev)
{
    struct in_dev *in = (struct in_dev *)dev;

    lkl_host_hlock_lock(in->lock);
    in->stopping = 1;
    in->held_head = in->held_tail = NULL;
    lkl_host_hlock_unlock(in->lock);
}

static void
in_release(struct dev_vdev *dev)
{
    struct in_dev *in = (struct in_dev *)dev;

    if (in->lock != NULL)
        lkl_host_hlock_free(in->lock);
    dev_free(in);
}

static const struct dev_vdev_ops in_vdev_ops = {
    .check_features = in_check_features,
    .enqueue = in_enqueue,
    .shutdown = in_shutdown,
    .config_write = in_config_write,
    .reset = in_reset,
};

int
lkl_dev_input_add(lkl_u32 kind, int *id_out)
{
    struct in_dev *in;
    int err;

    if (dev_ki == NULL || kind > LKL_INPUT_GAMEPAD_4)
        return LKL_EINVAL;
    if (in_find(kind) != NULL)
        return LKL_EBUSY;
    in = dev_alloc(sizeof(*in));
    if (in == NULL)
        return LKL_ENOMEM;
    in->kind = kind;
    in->lock = lkl_host_hlock_alloc();
    if (in->lock == NULL) {
        dev_free(in);
        return LKL_ENOMEM;
    }
    in->dev.device_id = DEV_VIRTIO_ID_INPUT;
    in->dev.device_features = 0;
    in->dev.config_data = in->config;
    in->dev.config_len = IN_CFG_LEN;
    in->dev.ops = &in_vdev_ops;
    in->dev.async = 1;
    in->dev.release = in_release;
    err = dev_virtio_setup(&in->dev, 2, 256);
    if (err != 0) {
        in_release(&in->dev);
        return err;
    }
    in->next = in_list;
    in_list = in;
    if (id_out != NULL)
        *id_out = (int)in->dev.mmio_id;
    return 0;
}

int
lkl_dev_input_post(lkl_u32 kind, const struct lkl_input_event *ev, lkl_u32 n)
{
    struct in_dev *in;
    u32 i, need;
    lkl_u64 now;

    if (ev == NULL || n == 0 || n > IN_RING - 2)
        return LKL_EINVAL;
#ifdef LKL_DEV_TEST
    if (dev_input_test_hook != NULL && dev_input_test_hook(kind, ev, n) != 0)
        return 0;
#endif
    in = in_find(kind);
    if (in == NULL)
        return LKL_ENXIO;
    lkl_host_hlock_lock(in->lock);
    if (in->stopping || (lkl_input_is_gamepad(kind) && !(in->generation & 1))) {
        lkl_host_hlock_unlock(in->lock);
        return LKL_ENXIO;
    }
    need = n + (in->resync ? 1u : 0u);
    if (IN_RING - (in->wr - in->rd) < need) {
        in->resync = 1;
        in->dropped += n;
        lkl_host_hlock_unlock(in->lock);
        in_drain(in);
        return 0;
    }
    now = lkl_mw_now();
    if (in->resync) {
        in->ring_ts[in->wr % IN_RING] = now;
        in->ring[in->wr++ % IN_RING] = (struct lkl_input_event){ EV_SYN, SYN_DROPPED, 0 };
        in->resync = 0;
    }
    for (i = 0; i < n; i++) {
        in->ring_ts[in->wr % IN_RING] = now;
        in->ring[in->wr++ % IN_RING] = ev[i];
    }
    in->posted += n;
    lkl_host_hlock_unlock(in->lock);
    in_drain(in);
    return 0;
}

int
lkl_dev_pad_present(lkl_u32 kind, int present, const char *name)
{
    struct in_dev *in;
    u32 i = 0;

    if (!lkl_input_is_gamepad(kind) || (present != 0 && present != 1))
        return LKL_EINVAL;
    in = in_find(kind);
    if (in == NULL)
        return LKL_ENXIO;
    lkl_host_hlock_lock(in->lock);
    if ((in->generation & 1) != present) {
        if (present) {                          /* the guest reads the name when it registers this generation */
            for (; name != NULL && i < LKL_INPUT_PAD_NAME_MAX - 1 && name[i] != 0; i++)
                in->pad_name[i] = name[i];
            in->pad_name[i] = 0;
        }
        in->generation++;
        in->rd = in->wr;             /* discard stale reports; the next event is the new lifecycle marker */
        in->resync = 0;
        in->rumble = (struct lkl_input_rumble){0};
    }
    lkl_host_hlock_unlock(in->lock);
    in_drain(in);
    return 0;
}

int
lkl_dev_pad_rumble(struct lkl_input_rumble out[LKL_INPUT_GAMEPADS])
{
    u32 i;
    int have_pad = 0;

    for (i = 0; i < LKL_INPUT_GAMEPADS; i++) {
        struct in_dev *in = in_find(lkl_input_gamepad_kind(i));

        out[i] = (struct lkl_input_rumble){0};
        if (in == NULL)
            continue;
        lkl_host_hlock_lock(in->lock);
        out[i] = in->rumble;
        lkl_host_hlock_unlock(in->lock);
        have_pad = 1;
    }
    return have_pad ? 0 : LKL_ENXIO;
}

#if LKL_TARGET_GPU_CTX_TRACE
/* Called once per trace window by the gpu worker (-DLKL_TARGET_GPU_CTX_TRACE=1): one ring line per input device whose counters moved since its last line, so the ring answers "did the host post events, did the
 * guest keep buffers in the queue, were they delivered": posted/dropped = what lkl_dev_input_post took / refused (ring full), delivered = events copied into a guest buffer and completed (the interrupt is raised by
 * the completion), bufs_in = guest buffers received since boot, held = guest buffers waiting for an event now, queued = events waiting for a buffer now. */
void
dev_input_trace_window(void)
{
    struct in_dev *in;

    for (in = in_list; in != NULL; in = in->next) {
        u64 posted, delivered, dropped, bufs;
        u32 held = 0, queued, changed;
        struct dev_vreq *r;

        lkl_host_hlock_lock(in->lock);
        posted = in->posted;
        delivered = in->delivered;
        dropped = in->dropped;
        bufs = in->bufs_in;
        for (r = in->held_head; r != NULL; r = r->next)
            held++;
        queued = in->wr - in->rd;
        changed = posted != in->l_posted || delivered != in->l_delivered || bufs != in->l_bufs;
        in->l_posted = posted;
        in->l_delivered = delivered;
        in->l_bufs = bufs;
        lkl_host_hlock_unlock(in->lock);
        if (changed)
            lkl_printf("ps5: input window kind=%u posted=%llu delivered=%llu dropped=%llu bufs_in=%llu held=%u queued=%u\n",
                       in->kind, (unsigned long long)posted, (unsigned long long)delivered, (unsigned long long)dropped, (unsigned long long)bufs, held, queued);
    }
}
#endif

void
dev_input_fini(void)
{
    struct in_dev *in;

    while ((in = in_list) != NULL) {
        in_list = in->next;
        dev_virtio_cleanup(&in->dev);       /* shutdown, then release frees `in` */
    }
}
