/* Guest half of scripts/probe-lkl-drm-rfb.sh on the in-kernel core (plan K5).
 *
 * The legacy gate was one host process (build/lkl-desktop-devices) that called lkl_sys_* on a claimed init task: DRM scanout on
 * VKMS (fixtures/display_drm.c), uinput/evdev (fixtures/input_evdev.c) and ALSA loopback (fixtures/audio_alsa.c).  On the core
 * there is no host-side LKL API, so the same device work runs as one static Linux process, and the host side (the `lklctl rfb`
 * presenter) does what the old runtime did around it: read the scanout (FRAME_READ), serve RFB, write the PNG/WAV artifacts, and
 * pump RFB input into this process's uinput device.  The two halves talk over the console channel (SPAWN --console):
 *
 *   guest -> host, one JSON object per line on stdout
 *     {"fixture":"desktop_guest","event":"scanout","ok":true,"fb_id":A,"width":W,"height":H,"pitch":P,"checksum":C}
 *     {"fixture":"desktop_guest","event":"evdev","ok":true,"path":"/dev/input/eventN","code":30}        standalone keyboard
 *     {"fixture":"desktop_guest","event":"audio","ok":true,"frames":1024,"checksum":C,"samples_hex":"..."}
 *     {"fixture":"desktop_guest","event":"input_ready","ok":true,"name":"lkl-supervisor-rfb-input"}   after host "input W H"
 *     {"fixture":"desktop_guest","event":"key_seen","ok":true,"code":30,"path":"/dev/input/eventN"}   RFB key -> evdev
 *     {"fixture":"desktop_guest","event":"flipped","ok":true,"fb_id":B,"width":W,"height":H,"pitch":P}  after host "flip"
 *     {"fixture":"desktop_guest","event":"done","ok":true}                                             after host "finish"
 *   host -> guest, one command per line on stdin (console write-in)
 *     scanout-ready is announced first; then the host may send
 *       input W H           create the RFB uinput device "lkl-supervisor-rfb-input" (abs axes 0..W-1 / 0..H-1)
 *       ev T C V            one struct input_event (type code value, decimal) written to that uinput device
 *       flip                second dumb buffer, new pattern, SETCRTC (the page flip the presenter must follow)
 *       finish              tear everything down and exit 0
 *
 * Exit status 0 only if every step succeeded; any failure prints {"event":"error","step":...,"errno":...} and exits 1.  The
 * fixture never exits on its own before "finish" (the host presenter owns the lifetime), and bounds every wait. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "linux_device_uapi.h"

#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define RFB_INPUT_NAME "lkl-supervisor-rfb-input"
#define AUDIO_FRAMES 1024U
#define AUDIO_RATE 48000U
#define LX_EV_REL_T 2U
#define LX_EV_ABS_T 3U
#define LX_ABS_X_C 0U
#define LX_ABS_Y_C 1U
#define LX_REL_X_C 0U
#define LX_REL_Y_C 1U
#define LX_UI_SET_RELBIT_N LX_IOW('U', 102, int)
#define LX_UI_SET_ABSBIT_N LX_IOW('U', 103, int)

struct lx_input_absinfo_g { int32_t value, minimum, maximum, fuzz, flat, resolution; };
struct lx_uinput_abs_setup_g { uint16_t code, padding; struct lx_input_absinfo_g absinfo; };
#define LX_UI_ABS_SETUP_N LX_IOW('U', 4, struct lx_uinput_abs_setup_g)

static int fail_step(const char *step, int error)
{
    printf("{\"fixture\":\"desktop_guest\",\"event\":\"error\",\"ok\":false,\"step\":\"%s\",\"errno\":%d,\"exit_status\":1}\n", step, error);
    fflush(stdout);
    return 1;
}

static int xioctl(int descriptor, unsigned long command, void *argument)
{
    int status;
    do status = ioctl(descriptor, command, argument); while (status != 0 && errno == EINTR);
    return status;
}

struct buffer {
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint32_t *map;
};

struct display {
    int card;
    uint32_t crtc_id, connector_id, width, height;
    struct lx_drm_mode_modeinfo mode;
    struct lx_drm_mode_crtc crtc;
    struct buffer first, second;
};

static int create_buffer(struct display *d, struct buffer *b)
{
    struct lx_drm_mode_create_dumb dumb = { .width = d->width, .height = d->height, .bpp = 32 };
    struct lx_drm_mode_fb_cmd fb = {0};
    struct lx_drm_mode_map_dumb map = {0};

    if (xioctl(d->card, LX_DRM_IOCTL_MODE_CREATE_DUMB, &dumb) != 0)
        return errno;
    b->handle = dumb.handle;
    b->pitch = dumb.pitch;
    b->size = dumb.size;
    if (dumb.pitch < dumb.width * 4U || dumb.size < (uint64_t)dumb.pitch * dumb.height)
        return EIO;
    fb.width = dumb.width; fb.height = dumb.height; fb.pitch = dumb.pitch; fb.bpp = 32; fb.depth = 24; fb.handle = dumb.handle;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_ADDFB, &fb) != 0)
        return errno;
    b->fb_id = fb.fb_id;
    map.handle = dumb.handle;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_MAP_DUMB, &map) != 0)
        return errno;
    void *pointer = mmap(NULL, (size_t)dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, d->card, (off_t)map.offset);
    if (pointer == MAP_FAILED)
        return errno;
    b->map = pointer;
    return 0;
}

static void destroy_buffer(struct display *d, struct buffer *b)
{
    if (b->map != NULL)
        munmap(b->map, (size_t)b->size);
    if (b->fb_id != 0)
        (void)xioctl(d->card, LX_DRM_IOCTL_MODE_RMFB, &b->fb_id);
    if (b->handle != 0) {
        struct lx_drm_mode_destroy_dumb destroy = { .handle = b->handle };
        (void)xioctl(d->card, LX_DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    memset(b, 0, sizeof(*b));
}

static void pattern_first(const struct display *d, const struct buffer *b)
{
    for (uint32_t y = 0; y < d->height; y++) {
        uint32_t *row = (uint32_t *)((unsigned char *)b->map + (size_t)y * b->pitch);
        for (uint32_t x = 0; x < d->width; x++) {
            uint32_t red = x * 255U / (d->width - (d->width > 1));
            uint32_t green = y * 255U / (d->height - (d->height > 1));
            uint32_t blue = ((x / 32U) ^ (y / 32U)) & 1U ? 0xffU : 0x20U;
            row[x] = (red << 16) | (green << 8) | blue;
        }
    }
}

static void pattern_second(const struct display *d, const struct buffer *b)
{
    for (uint32_t y = 0; y < d->height; y++) {
        uint32_t *row = (uint32_t *)((unsigned char *)b->map + (size_t)y * b->pitch);
        for (uint32_t x = 0; x < d->width; x++) {
            uint32_t red = (x + 47U) * 255U / (d->width + 46U);
            uint32_t green = (y + 29U) * 255U / (d->height + 28U);
            uint32_t blue = ((x / 24U) ^ (y / 24U)) & 1U ? 0x30U : 0xe0U;
            if (x >= d->width / 4U && x < d->width / 2U && y >= d->height / 4U && y < d->height / 2U)
                red = 0xffU, green = 0x20U, blue = 0x20U;
            row[x] = (red << 16) | (green << 8) | blue;
        }
    }
}

static uint32_t frame_checksum(const struct display *d, const struct buffer *b)
{
    uint32_t value = 2166136261U;
    for (uint32_t y = 0; y < d->height; y++) {
        const unsigned char *row = (const unsigned char *)b->map + (size_t)y * b->pitch;
        for (size_t x = 0; x < (size_t)d->width * 4U; x++)
            value = (value ^ row[x]) * 16777619U;
    }
    return value;
}

/* fixtures/display_drm.c up to the first SETCRTC and the read-back comparison; mode choice, patterns and checksum are unchanged. */
static int scanout_setup(struct display *d)
{
    uint32_t crtcs[16], connectors[16];
    struct lx_drm_mode_modeinfo modes[64];
    struct lx_drm_mode_card_res resources = {0};
    struct lx_drm_mode_get_connector connector = {0};

    d->card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (d->card < 0)
        return fail_step("open-card0", errno);
    resources.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    resources.connector_id_ptr = (uint64_t)(uintptr_t)connectors;
    resources.count_crtcs = ARRAY_COUNT(crtcs);
    resources.count_connectors = ARRAY_COUNT(connectors);
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_GETRESOURCES, &resources) != 0)
        return fail_step("getresources", errno);
    if (resources.count_crtcs == 0 || resources.count_crtcs > ARRAY_COUNT(crtcs) ||
        resources.count_connectors == 0 || resources.count_connectors > ARRAY_COUNT(connectors))
        return fail_step("resource-counts", ENODEV);
    d->connector_id = connectors[0];
    d->crtc_id = crtcs[0];
    connector.connector_id = d->connector_id;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_GETCONNECTOR, &connector) != 0)
        return fail_step("getconnector-count", errno);
    if (connector.count_modes == 0 || connector.count_modes > ARRAY_COUNT(modes))
        return fail_step("mode-count", EOVERFLOW);
    connector.modes_ptr = (uint64_t)(uintptr_t)modes;
    connector.count_modes = ARRAY_COUNT(modes);
    connector.count_props = 0;
    connector.count_encoders = 0;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_GETCONNECTOR, &connector) != 0)
        return fail_step("getconnector-modes", errno);
    if (connector.count_modes == 0 || connector.count_modes > ARRAY_COUNT(modes))
        return fail_step("mode-count-2", EOVERFLOW);
    for (uint32_t index = 0; index < connector.count_modes; index++)
        if (modes[index].hdisplay <= 640 && modes[index].vdisplay <= 480 &&
            (d->mode.hdisplay == 0 || modes[index].hdisplay > d->mode.hdisplay))
            d->mode = modes[index];
    if (d->mode.hdisplay == 0)
        d->mode = modes[0];
    if (d->mode.hdisplay > 4096 || d->mode.vdisplay == 0)
        return fail_step("mode-size", EOVERFLOW);
    d->width = d->mode.hdisplay;
    d->height = d->mode.vdisplay;
    int error = create_buffer(d, &d->first);
    if (error != 0)
        return fail_step("create-first-buffer", error);
    pattern_first(d, &d->first);
    uint32_t expected = frame_checksum(d, &d->first);
    d->crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&d->connector_id;
    d->crtc.count_connectors = 1;
    d->crtc.crtc_id = d->crtc_id;
    d->crtc.fb_id = d->first.fb_id;
    d->crtc.mode_valid = 1;
    d->crtc.mode = d->mode;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_SETCRTC, &d->crtc) != 0)
        return fail_step("setcrtc-first", errno);
    uint32_t observed = frame_checksum(d, &d->first);
    if (observed != expected)
        return fail_step("scanout-checksum", EIO);
    /* What the host's FRAME_READ will see: a second, non-master opener asking the CRTC for its framebuffer. */
    int other = open("/dev/dri/card0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    struct lx_drm_mode_crtc seen = { .crtc_id = d->crtc_id };
    int seen_errno = 0;
    if (other < 0 || xioctl(other, LX_DRM_IOCTL_MODE_GETCRTC, &seen) != 0)
        seen_errno = errno;
    if (other >= 0)
        close(other);
    printf("{\"fixture\":\"desktop_guest\",\"event\":\"scanout\",\"ok\":true,\"fb_id\":%u,\"width\":%u,\"height\":%u,\"pitch\":%u,\"checksum\":%u,\"second_opener_fb_id\":%u,\"second_opener_errno\":%d}\n",
        d->first.fb_id, d->width, d->height, d->first.pitch, observed, seen.fb_id, seen_errno);
    fflush(stdout);
    return 0;
}

static int scanout_flip(struct display *d)
{
    int error = create_buffer(d, &d->second);
    if (error != 0)
        return fail_step("create-second-buffer", error);
    if (d->second.pitch != d->first.pitch || d->second.size != d->first.size)
        return fail_step("second-buffer-geometry", EOPNOTSUPP);
    pattern_second(d, &d->second);
    d->crtc.fb_id = d->second.fb_id;
    if (xioctl(d->card, LX_DRM_IOCTL_MODE_SETCRTC, &d->crtc) != 0)
        return fail_step("setcrtc-second", errno);
    printf("{\"fixture\":\"desktop_guest\",\"event\":\"flipped\",\"ok\":true,\"fb_id\":%u,\"width\":%u,\"height\":%u,\"pitch\":%u}\n",
        d->second.fb_id, d->width, d->height, d->second.pitch);
    fflush(stdout);
    return 0;
}

static int open_named_event(const char *device_name, char path[32])
{
    char name[80];
    for (unsigned int index = 0; index < 32; index++) {
        snprintf(path, 32, "/dev/input/event%u", index);
        int descriptor = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (descriptor < 0)
            continue;
        memset(name, 0, sizeof(name));
        if (xioctl(descriptor, LX_EVIOCGNAME(sizeof(name)), name) >= 0 && strcmp(name, device_name) == 0)
            return descriptor;
        close(descriptor);
    }
    errno = ENODEV;
    return -1;
}

static void pause_ms(long milliseconds)
{
    struct timespec delay = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

/* fixtures/input_evdev.c fixture_evdev_injection(): a private keyboard, one KEY_A press/release, observed on its evdev node. */
static int evdev_standalone(void)
{
    static const char device_name[] = "lkl-supervisor-keyboard";
    struct lx_uinput_setup setup = { .id = { .bustype = LX_BUS_USB, .vendor = 0x1d6b, .product = 1, .version = 1 } };
    struct lx_input_event injected[4] = {
        { .type = LX_EV_KEY, .code = LX_KEY_A, .value = 1 }, { .type = LX_EV_SYN, .code = LX_SYN_REPORT },
        { .type = LX_EV_KEY, .code = LX_KEY_A, .value = 0 }, { .type = LX_EV_SYN, .code = LX_SYN_REPORT },
    };
    struct lx_input_event received[8];
    char path[32] = {0};
    int status = 1, created = 0, event = -1, error = 0;

    memcpy(setup.name, device_name, sizeof(device_name));
    int uinput = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (uinput < 0)
        return fail_step("evdev-open-uinput", errno);
    if (ioctl(uinput, LX_UI_SET_EVBIT, LX_EV_KEY) != 0 || ioctl(uinput, LX_UI_SET_KEYBIT, LX_KEY_A) != 0 ||
        ioctl(uinput, LX_UI_DEV_SETUP, &setup) != 0 || ioctl(uinput, LX_UI_DEV_CREATE) != 0) {
        error = errno;
        close(uinput);
        return fail_step("evdev-setup", error);
    }
    created = 1;
    event = open_named_event(device_name, path);
    if (event < 0) { error = errno; goto out; }
    if (write(uinput, injected, sizeof(injected)) != (ssize_t)sizeof(injected)) { error = errno ? errno : EIO; goto out; }
    ssize_t bytes = read(event, received, sizeof(received));
    if (bytes < (ssize_t)sizeof(received[0])) { error = bytes < 0 ? errno : EIO; goto out; }
    error = EIO;
    for (size_t index = 0; index < (size_t)bytes / sizeof(received[0]); index++)
        if (received[index].type == LX_EV_KEY && received[index].code == LX_KEY_A && received[index].value == 1) {
            error = 0;
            break;
        }
    if (error == 0) {
        printf("{\"fixture\":\"desktop_guest\",\"event\":\"evdev\",\"ok\":true,\"path\":\"%s\",\"code\":%u}\n", path, LX_KEY_A);
        fflush(stdout);
        status = 0;
    }
out:
    if (event >= 0) close(event);
    if (created) (void)ioctl(uinput, LX_UI_DEV_DESTROY);
    close(uinput);
    return status == 0 ? 0 : fail_step("evdev", error);
}

static void mask_value(struct lx_snd_pcm_hw_params *params, unsigned int parameter, unsigned int value)
{
    struct lx_snd_mask *mask = &params->masks[parameter];
    memset(mask, 0, sizeof(*mask));
    mask->bits[value / 32U] = 1U << (value % 32U);
    params->rmask |= 1U << parameter;
}

static void interval_value(struct lx_snd_pcm_hw_params *params, unsigned int parameter, unsigned int value)
{
    struct lx_snd_interval *interval = &params->intervals[parameter - LX_SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    interval->min = interval->max = value;
    interval->integer = 1;
    params->rmask |= 1U << parameter;
}

static void initialize_params(struct lx_snd_pcm_hw_params *params)
{
    memset(params, 0, sizeof(*params));
    for (size_t index = 0; index < ARRAY_COUNT(params->masks); index++)
        memset(&params->masks[index], 0xff, sizeof(params->masks[index]));
    for (size_t index = 0; index < ARRAY_COUNT(params->intervals); index++) {
        params->intervals[index].min = 0;
        params->intervals[index].max = 0xffffffffU;
    }
    mask_value(params, LX_SNDRV_PCM_HW_PARAM_ACCESS, LX_SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_value(params, LX_SNDRV_PCM_HW_PARAM_FORMAT, LX_SNDRV_PCM_FORMAT_S16_LE);
    mask_value(params, LX_SNDRV_PCM_HW_PARAM_SUBFORMAT, LX_SNDRV_PCM_SUBFORMAT_STD);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_CHANNELS, 1);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_RATE, AUDIO_RATE);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_PERIOD_SIZE, AUDIO_FRAMES);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_PERIODS, 4);
    interval_value(params, LX_SNDRV_PCM_HW_PARAM_BUFFER_SIZE, AUDIO_FRAMES * 4U);
}

static uint32_t sample_checksum(const int16_t *samples, size_t count)
{
    uint32_t checksum = 2166136261U;
    for (size_t index = 0; index < count; index++) {
        checksum = (checksum ^ (uint16_t)samples[index]) * 16777619U;
        checksum = (checksum ^ ((uint16_t)samples[index] >> 8)) * 16777619U;
    }
    return checksum;
}

/* Which condition of the ALSA loopback check failed (the bare EIO of fail_step("audio") hid it): stage, errno, the transfer's frame count and the two checksums. */
static void audio_fail(const char *stage, int error, long result, unsigned generated, unsigned captured)
{
    printf("{\"fixture\":\"desktop_guest\",\"event\":\"audio-fail\",\"stage\":\"%s\",\"errno\":%d,\"transfer_result\":%ld,\"expected_frames\":%u,"
           "\"generated_checksum\":%u,\"captured_checksum\":%u}\n", stage, error, result, (unsigned)AUDIO_FRAMES, generated, captured);
    fflush(stdout);
}

/* fixtures/audio_alsa.c fixture_alsa_loopback(); the host writes the WAV artifact from the hex samples. */
static int audio_loopback(void)
{
    static const int16_t sine[48] = {
        0, 3422, 6785, 10032, 13107, 15958, 18536, 20797, 22702, 24218, 25320, 25988, 26214, 25988, 25320, 24218,
        22702, 20797, 18536, 15958, 13107, 10032, 6785, 3422, 0, -3422, -6785, -10032, -13107, -15958, -18536, -20797,
        -22702, -24218, -25320, -25988, -26214, -25988, -25320, -24218, -22702, -20797, -18536, -15958, -13107, -10032, -6785, -3422,
    };
    struct lx_snd_pcm_hw_params capture_params, playback_params;
    struct lx_snd_xferi transfer;
    int16_t generated[AUDIO_FRAMES], captured[AUDIO_FRAMES];
    int capture = -1, playback = -1, error = 0;

    for (size_t index = 0; index < AUDIO_FRAMES; index++)
        generated[index] = sine[index % ARRAY_COUNT(sine)];
    memset(captured, 0, sizeof(captured));
    capture = open("/dev/snd/pcmC0D1c", O_RDWR | O_CLOEXEC);
    if (capture < 0)
        return fail_step("audio-open-capture", errno);
    playback = open("/dev/snd/pcmC0D0p", O_RDWR | O_CLOEXEC);
    if (playback < 0) { error = errno; goto out; }
    initialize_params(&capture_params);
    initialize_params(&playback_params);
    if (xioctl(capture, LX_SNDRV_PCM_IOCTL_HW_PARAMS, &capture_params) != 0 ||
        xioctl(playback, LX_SNDRV_PCM_IOCTL_HW_PARAMS, &playback_params) != 0 ||
        xioctl(capture, LX_SNDRV_PCM_IOCTL_PREPARE, NULL) != 0 || xioctl(playback, LX_SNDRV_PCM_IOCTL_PREPARE, NULL) != 0 ||
        xioctl(capture, LX_SNDRV_PCM_IOCTL_START, NULL) != 0) { error = errno; goto out; }
    transfer = (struct lx_snd_xferi) { .buffer = (uint64_t)(uintptr_t)generated, .frames = AUDIO_FRAMES };
    if (xioctl(playback, LX_SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) != 0 || transfer.result != AUDIO_FRAMES) {
        error = errno ? errno : EIO;
        audio_fail("writei", errno, (long)transfer.result, 0, 0);       /* short write count vs ioctl error: which one? */
        goto out;
    }
    transfer = (struct lx_snd_xferi) { .buffer = (uint64_t)(uintptr_t)captured, .frames = AUDIO_FRAMES };
    if (xioctl(capture, LX_SNDRV_PCM_IOCTL_READI_FRAMES, &transfer) != 0 || transfer.result != AUDIO_FRAMES) {
        error = errno ? errno : EIO;
        audio_fail("readi", errno, (long)transfer.result, 0, 0);        /* short read count (xrun/underrun) vs ioctl error */
        goto out;
    }
    if (sample_checksum(captured, AUDIO_FRAMES) != sample_checksum(generated, AUDIO_FRAMES)) {
        size_t first = 0, differing = 0;

        for (size_t index = 0; index < AUDIO_FRAMES; index++)
            if (captured[index] != generated[index]) {
                if (differing++ == 0)
                    first = index;
            }
        error = EIO;
        audio_fail("checksum", 0, (long)transfer.result, sample_checksum(generated, AUDIO_FRAMES), sample_checksum(captured, AUDIO_FRAMES));
        printf("{\"fixture\":\"desktop_guest\",\"event\":\"audio-mismatch\",\"differing_samples\":%zu,\"first_index\":%zu,\"first_generated\":%d,\"first_captured\":%d}\n",
            differing, first, (int)generated[first], (int)captured[first]);
        fflush(stdout);
        goto out;
    }
    printf("{\"fixture\":\"desktop_guest\",\"event\":\"audio\",\"ok\":true,\"frames\":%u,\"checksum\":%u,\"samples_hex\":\"", AUDIO_FRAMES,
        sample_checksum(captured, AUDIO_FRAMES));
    for (size_t index = 0; index < AUDIO_FRAMES; index++)
        printf("%04x", (unsigned)(uint16_t)captured[index]);
    printf("\"}\n");
    fflush(stdout);
out:
    if (playback >= 0) {
        (void)xioctl(playback, LX_SNDRV_PCM_IOCTL_DROP, NULL);
        (void)xioctl(playback, LX_SNDRV_PCM_IOCTL_HW_FREE, NULL);
        close(playback);
    }
    if (capture >= 0) {
        (void)xioctl(capture, LX_SNDRV_PCM_IOCTL_DROP, NULL);
        (void)xioctl(capture, LX_SNDRV_PCM_IOCTL_HW_FREE, NULL);
        close(capture);
    }
    return error == 0 ? 0 : fail_step("audio", error);
}

/* The RFB presenter's combined keyboard/pointer (host/freebsd/display_rfb.c setup_uinput), created on the host's "input W H". */

static int rfb_input_create(uint32_t width, uint32_t height, int *uinput)
{
    struct lx_uinput_setup setup = { .id = { .bustype = LX_BUS_USB, .vendor = 0x1d6b, .product = 2, .version = 1 } };
    memcpy(setup.name, RFB_INPUT_NAME, sizeof(RFB_INPUT_NAME));
    *uinput = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (*uinput < 0)
        return errno;
    if (ioctl(*uinput, LX_UI_SET_EVBIT, LX_EV_KEY) != 0 || ioctl(*uinput, LX_UI_SET_EVBIT, LX_EV_REL_T) != 0 ||
        ioctl(*uinput, LX_UI_SET_EVBIT, LX_EV_ABS_T) != 0 || ioctl(*uinput, LX_UI_SET_RELBIT_N, LX_REL_X_C) != 0 ||
        ioctl(*uinput, LX_UI_SET_RELBIT_N, LX_REL_Y_C) != 0 || ioctl(*uinput, LX_UI_SET_ABSBIT_N, LX_ABS_X_C) != 0 ||
        ioctl(*uinput, LX_UI_SET_ABSBIT_N, LX_ABS_Y_C) != 0)
        return errno;
    /* Every key and button the host may send: KEY_ESC..KEY_MICMUTE and BTN_MISC..BTN_GEAR_UP cover the host's translation table. */
    for (unsigned int code = 1; code < 249; code++)
        if (ioctl(*uinput, LX_UI_SET_KEYBIT, code) != 0)
            return errno;
    for (unsigned int code = 0x110; code <= 0x112; code++)
        if (ioctl(*uinput, LX_UI_SET_KEYBIT, code) != 0)
            return errno;
    struct lx_uinput_abs_setup_g axis = { .code = LX_ABS_X_C, .absinfo = { .minimum = 0, .maximum = (int32_t)(width - 1U) } };
    if (ioctl(*uinput, LX_UI_ABS_SETUP_N, &axis) != 0)
        return errno;
    axis.code = LX_ABS_Y_C;
    axis.absinfo.maximum = (int32_t)(height - 1U);
    if (ioctl(*uinput, LX_UI_ABS_SETUP_N, &axis) != 0 || ioctl(*uinput, LX_UI_DEV_SETUP, &setup) != 0 || ioctl(*uinput, LX_UI_DEV_CREATE) != 0)
        return errno;
    return 0;
}

static volatile sig_atomic_t timed_out;
static void on_alarm(int signal_number) { (void)signal_number; timed_out = 1; }

int main(int argc, char **argv)
{
    struct display d = { .card = -1 };
    int uinput = -1, event = -1, status = 0, key_reported = 0, finished = 0;
    char path[32] = {0}, line[256];
    size_t used = 0;

    (void)argv;
    if (argc != 1) {
        fprintf(stderr, "usage: desktop_guest\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    struct sigaction action = { .sa_handler = on_alarm };
    sigaction(SIGALRM, &action, NULL);
    alarm(600);                                              /* the presenter owns the lifetime; this only bounds a lost host */
    if ((status = scanout_setup(&d)) != 0 || (status = evdev_standalone()) != 0 || (status = audio_loopback()) != 0)
        goto out;
    while (!finished && !timed_out) {
        /* The console stdin file has no poll method (the kernel reports it always ready), so it is read non-blocking and the loop
         * sleeps in poll() on the evdev node (or a plain 20 ms pause before that node exists). */
        struct pollfd fds[1] = { { .fd = event, .events = POLLIN } };
        int ready = poll(fds, event >= 0 ? 1 : 0, 20);
        if (ready < 0 && errno != EINTR) { status = fail_step("poll", errno); break; }
        if (ready > 0 && event >= 0 && (fds[0].revents & POLLIN)) {
            struct lx_input_event events[16];
            ssize_t bytes = read(event, events, sizeof(events));
            for (ssize_t index = 0; index < bytes / (ssize_t)sizeof(events[0]); index++)
                if (!key_reported && events[index].type == LX_EV_KEY && events[index].code == LX_KEY_A && events[index].value == 1) {
                    key_reported = 1;
                    printf("{\"fixture\":\"desktop_guest\",\"event\":\"key_seen\",\"ok\":true,\"code\":%u,\"path\":\"%s\"}\n", LX_KEY_A, path);
                    fflush(stdout);
                }
        }
        {
            ssize_t bytes = read(STDIN_FILENO, line + used, sizeof(line) - 1 - used);
            if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
                bytes = -2;                                  /* nothing queued */
            else if (bytes <= 0) { status = fail_step("host-closed-stdin", bytes < 0 ? errno : 0); break; }
            if (bytes > 0) {
            used += (size_t)bytes;
            char *newline;
            line[used] = '\0';
            while ((newline = memchr(line, '\n', used)) != NULL) {
                *newline = '\0';
                unsigned int a = 0, b = 0, c = 0;
                if (sscanf(line, "input %u %u", &a, &b) == 2) {
                    int error = uinput >= 0 ? EBUSY : rfb_input_create(a, b, &uinput);
                    if (error == 0) {
                        for (int attempt = 0; attempt < 200 && event < 0; attempt++) {
                            event = open_named_event(RFB_INPUT_NAME, path);
                            if (event < 0) pause_ms(10);
                        }
                        if (event < 0) error = ENODEV;
                    }
                    if (error != 0) { status = fail_step("rfb-input", error); finished = 1; }
                    else {
                        printf("{\"fixture\":\"desktop_guest\",\"event\":\"input_ready\",\"ok\":true,\"name\":\"%s\"}\n", RFB_INPUT_NAME);
                        fflush(stdout);
                    }
                } else if (sscanf(line, "ev %u %u %d", &a, &b, (int *)&c) == 3) {
                    struct lx_input_event record = { .type = (uint16_t)a, .code = (uint16_t)b, .value = (int32_t)c };
                    if (uinput < 0 || write(uinput, &record, sizeof(record)) != (ssize_t)sizeof(record)) {
                        status = fail_step("rfb-input-write", errno ? errno : EIO);
                        finished = 1;
                    }
                } else if (strcmp(line, "flip") == 0) {
                    if ((status = scanout_flip(&d)) != 0) finished = 1;
                } else if (strcmp(line, "finish") == 0) {
                    finished = 1;
                } else {
                    status = fail_step("unknown-command", EINVAL);
                    finished = 1;
                }
                used -= (size_t)(newline + 1 - line);
                memmove(line, newline + 1, used);
                line[used] = '\0';
            }
            if (used == sizeof(line) - 1) { status = fail_step("command-too-long", E2BIG); break; }
            }
        }
    }
    if (timed_out && status == 0)
        status = fail_step("deadline", ETIMEDOUT);
out:
    if (event >= 0) close(event);
    if (uinput >= 0) { (void)ioctl(uinput, LX_UI_DEV_DESTROY); close(uinput); }
    destroy_buffer(&d, &d.second);
    destroy_buffer(&d, &d.first);
    if (d.card >= 0) close(d.card);
    if (status == 0) {
        printf("{\"fixture\":\"desktop_guest\",\"event\":\"done\",\"ok\":true,\"exit_status\":0,\"timed_out\":false}\n");
        fflush(stdout);
    }
    return status == 0 ? 0 : 1;
}
