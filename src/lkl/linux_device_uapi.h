#ifndef LKL_LINUX_DEVICE_UAPI_H
#define LKL_LINUX_DEVICE_UAPI_H

#include <stddef.h>
#include <stdint.h>

/* Pinned Linux 6.12 x86-64 UAPI.  Host ioctl encodings are not interchangeable
 * with Linux encodings, so this bridge builds these numbers explicitly. */
#define LX_IOC_NONE 0U
#define LX_IOC_WRITE 1U
#define LX_IOC_READ 2U
#define LX_IOC(direction, type, number, size) \
    (((uint32_t)(direction) << 30) | ((uint32_t)(size) << 16) | \
    ((uint32_t)(type) << 8) | (uint32_t)(number))
#define LX_IO(type, number) LX_IOC(LX_IOC_NONE, type, number, 0)
#define LX_IOR(type, number, object) \
    LX_IOC(LX_IOC_READ, type, number, sizeof(object))
#define LX_IOW(type, number, object) \
    LX_IOC(LX_IOC_WRITE, type, number, sizeof(object))
#define LX_IOWR(type, number, object) \
    LX_IOC(LX_IOC_READ | LX_IOC_WRITE, type, number, sizeof(object))

struct lx_drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh, flags, type;
    char name[32];
};

struct lx_drm_mode_card_res {
    uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
    uint32_t min_width, max_width, min_height, max_height;
};

struct lx_drm_mode_get_connector {
    uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
    uint32_t count_modes, count_props, count_encoders;
    uint32_t encoder_id, connector_id, connector_type, connector_type_id;
    uint32_t connection, mm_width, mm_height, subpixel, pad;
};

struct lx_drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct lx_drm_mode_modeinfo mode;
};

struct lx_drm_mode_fb_cmd {
    uint32_t fb_id, width, height, pitch, bpp, depth, handle;
};

struct lx_drm_mode_create_dumb {
    uint32_t height, width, bpp, flags, handle, pitch;
    uint64_t size;
};

struct lx_drm_mode_map_dumb {
    uint32_t handle, pad;
    uint64_t offset;
};

struct lx_drm_mode_destroy_dumb { uint32_t handle; };
struct lx_drm_gem_close { uint32_t handle, pad; };

_Static_assert(sizeof(struct lx_drm_mode_modeinfo) == 68,
    "Linux drm_mode_modeinfo ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_card_res) == 64,
    "Linux drm_mode_card_res ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_get_connector) == 80,
    "Linux drm_mode_get_connector ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_crtc) == 104,
    "Linux drm_mode_crtc ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_fb_cmd) == 28,
    "Linux drm_mode_fb_cmd ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_create_dumb) == 32,
    "Linux drm_mode_create_dumb ABI drift");
_Static_assert(sizeof(struct lx_drm_mode_map_dumb) == 16,
    "Linux drm_mode_map_dumb ABI drift");

_Static_assert(sizeof(struct lx_drm_gem_close) == 8,
    "Linux drm_gem_close ABI drift");
#define LX_DRM_IOCTL_DROP_MASTER LX_IO('d', 0x1f)
#define LX_DRM_IOCTL_MODE_GETRESOURCES \
    LX_IOWR('d', 0xa0, struct lx_drm_mode_card_res)
#define LX_DRM_IOCTL_MODE_GETCRTC \
    LX_IOWR('d', 0xa1, struct lx_drm_mode_crtc)
#define LX_DRM_IOCTL_MODE_SETCRTC \
    LX_IOWR('d', 0xa2, struct lx_drm_mode_crtc)
#define LX_DRM_IOCTL_MODE_GETCONNECTOR \
    LX_IOWR('d', 0xa7, struct lx_drm_mode_get_connector)
#define LX_DRM_IOCTL_MODE_GETFB \
    LX_IOWR('d', 0xad, struct lx_drm_mode_fb_cmd)
#define LX_DRM_IOCTL_MODE_ADDFB \
    LX_IOWR('d', 0xae, struct lx_drm_mode_fb_cmd)
#define LX_DRM_IOCTL_MODE_RMFB LX_IOWR('d', 0xaf, uint32_t)
#define LX_DRM_IOCTL_MODE_CREATE_DUMB \
    LX_IOWR('d', 0xb2, struct lx_drm_mode_create_dumb)
#define LX_DRM_IOCTL_MODE_MAP_DUMB \
    LX_IOWR('d', 0xb3, struct lx_drm_mode_map_dumb)
#define LX_DRM_IOCTL_MODE_DESTROY_DUMB \
    LX_IOWR('d', 0xb4, struct lx_drm_mode_destroy_dumb)
#define LX_DRM_IOCTL_GEM_CLOSE \
    LX_IOW('d', 0x09, struct lx_drm_gem_close)

struct lx_input_id { uint16_t bustype, vendor, product, version; };
struct lx_input_event {
    int64_t seconds, microseconds;
    uint16_t type, code;
    int32_t value;
};
struct lx_uinput_setup {
    struct lx_input_id id;
    char name[80];
    uint32_t ff_effects_max;
};

_Static_assert(sizeof(struct lx_input_event) == 24,
    "Linux input_event ABI drift");
_Static_assert(sizeof(struct lx_uinput_setup) == 92,
    "Linux uinput_setup ABI drift");

#define LX_EV_SYN 0U
#define LX_EV_KEY 1U
#define LX_SYN_REPORT 0U
#define LX_KEY_A 30U
#define LX_BUS_USB 0x03U
#define LX_UI_DEV_CREATE LX_IO('U', 1)
#define LX_UI_DEV_DESTROY LX_IO('U', 2)
#define LX_UI_DEV_SETUP LX_IOW('U', 3, struct lx_uinput_setup)
#define LX_UI_SET_EVBIT LX_IOW('U', 100, int)
#define LX_UI_SET_KEYBIT LX_IOW('U', 101, int)
#define LX_EVIOCGNAME(length) LX_IOC(LX_IOC_READ, 'E', 0x06, (length))

#define LX_SNDRV_PCM_ACCESS_RW_INTERLEAVED 3U
#define LX_SNDRV_PCM_FORMAT_S16_LE 2U
#define LX_SNDRV_PCM_SUBFORMAT_STD 0U
#define LX_SNDRV_PCM_HW_PARAM_ACCESS 0U
#define LX_SNDRV_PCM_HW_PARAM_FORMAT 1U
#define LX_SNDRV_PCM_HW_PARAM_SUBFORMAT 2U
#define LX_SNDRV_PCM_HW_PARAM_SAMPLE_BITS 8U
#define LX_SNDRV_PCM_HW_PARAM_CHANNELS 10U
#define LX_SNDRV_PCM_HW_PARAM_RATE 11U
#define LX_SNDRV_PCM_HW_PARAM_PERIOD_SIZE 13U
#define LX_SNDRV_PCM_HW_PARAM_PERIODS 15U
#define LX_SNDRV_PCM_HW_PARAM_BUFFER_SIZE 17U
#define LX_SNDRV_PCM_HW_PARAM_FIRST_INTERVAL 8U
#define LX_SNDRV_PCM_HW_PARAM_LAST_INTERVAL 19U

struct lx_snd_mask { uint32_t bits[8]; };
struct lx_snd_interval {
    uint32_t min, max;
    uint32_t openmin:1, openmax:1, integer:1, empty:1;
};
struct lx_snd_pcm_hw_params {
    uint32_t flags;
    struct lx_snd_mask masks[3];
    struct lx_snd_mask mres[5];
    struct lx_snd_interval intervals[12];
    struct lx_snd_interval ires[9];
    uint32_t rmask, cmask, info, msbits, rate_num, rate_den;
    uint64_t fifo_size;
    uint8_t sync[16], reserved[48];
};
struct lx_snd_xferi {
    int64_t result;
    uint64_t buffer;
    uint64_t frames;
};

_Static_assert(sizeof(struct lx_snd_interval) == 12,
    "Linux snd_interval ABI drift");
_Static_assert(sizeof(struct lx_snd_pcm_hw_params) == 608,
    "Linux snd_pcm_hw_params ABI drift");
_Static_assert(sizeof(struct lx_snd_xferi) == 24,
    "Linux snd_xferi ABI drift");

#define LX_SNDRV_PCM_IOCTL_HW_PARAMS \
    LX_IOWR('A', 0x11, struct lx_snd_pcm_hw_params)
#define LX_SNDRV_PCM_IOCTL_HW_FREE LX_IO('A', 0x12)
#define LX_SNDRV_PCM_IOCTL_PREPARE LX_IO('A', 0x40)
#define LX_SNDRV_PCM_IOCTL_START LX_IO('A', 0x42)
#define LX_SNDRV_PCM_IOCTL_DROP LX_IO('A', 0x43)
#define LX_SNDRV_PCM_IOCTL_WRITEI_FRAMES \
    LX_IOW('A', 0x50, struct lx_snd_xferi)
#define LX_SNDRV_PCM_IOCTL_READI_FRAMES \
    LX_IOR('A', 0x51, struct lx_snd_xferi)

#endif
