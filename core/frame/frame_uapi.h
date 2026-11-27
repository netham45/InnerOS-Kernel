/* Linux 6.12 x86-64 DRM UAPI subset used by frame.c (same numbers as src/lkl/linux_device_uapi.h). */
#ifndef LKL_FRAME_UAPI_H
#define LKL_FRAME_UAPI_H

#include "lkl_core_abi.h"

#define FX_IOC(dir, type, nr, size) \
    (((lkl_u32)(dir) << 30) | ((lkl_u32)(size) << 16) | ((lkl_u32)(type) << 8) | (lkl_u32)(nr))
#define FX_IOWR(type, nr, obj) FX_IOC(3u, type, nr, sizeof(obj))
#define FX_IOW(type, nr, obj)  FX_IOC(1u, type, nr, sizeof(obj))
#define FX_IO(type, nr)        FX_IOC(0u, type, nr, 0)

struct fx_modeinfo {
    lkl_u32 clock;
    lkl_u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
    lkl_u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
    lkl_u32 vrefresh, flags, type;
    char name[32];
};
struct fx_card_res {
    lkl_u64 fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    lkl_u32 count_fbs, count_crtcs, count_connectors, count_encoders;
    lkl_u32 min_width, max_width, min_height, max_height;
};
struct fx_crtc {
    lkl_u64 set_connectors_ptr;
    lkl_u32 count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct fx_modeinfo mode;
};
struct fx_fb_cmd { lkl_u32 fb_id, width, height, pitch, bpp, depth, handle; };
struct fx_map_dumb { lkl_u32 handle, pad; lkl_u64 offset; };
struct fx_gem_close { lkl_u32 handle, pad; };

_Static_assert(sizeof(struct fx_modeinfo) == 68, "drm_mode_modeinfo");
_Static_assert(sizeof(struct fx_card_res) == 64, "drm_mode_card_res");
_Static_assert(sizeof(struct fx_crtc) == 104, "drm_mode_crtc");
_Static_assert(sizeof(struct fx_fb_cmd) == 28, "drm_mode_fb_cmd");
_Static_assert(sizeof(struct fx_map_dumb) == 16, "drm_mode_map_dumb");
_Static_assert(sizeof(struct fx_gem_close) == 8, "drm_gem_close");

#define FX_DROP_MASTER   FX_IO('d', 0x1f)
#define FX_GETRESOURCES  FX_IOWR('d', 0xa0, struct fx_card_res)
#define FX_GETCRTC       FX_IOWR('d', 0xa1, struct fx_crtc)
#define FX_GETFB         FX_IOWR('d', 0xad, struct fx_fb_cmd)
#define FX_MAP_DUMB      FX_IOWR('d', 0xb3, struct fx_map_dumb)
#define FX_GEM_CLOSE     FX_IOW('d', 0x09, struct fx_gem_close)

/* Linux asm-generic syscall numbers (LKL) */
#define FX_NR_IOCTL   29
#define FX_NR_OPENAT  56
#define FX_NR_CLOSE   57
#define FX_AT_FDCWD   (-100L)
#define FX_O_RDWR     2L
#define FX_O_NONBLOCK 04000L

/* Linux errnos seen here */
#define FX_LX_ENOENT 2
#define FX_LX_EAGAIN 11
#define FX_LX_ENOMEM 12
#define FX_LX_ENODEV 19
#define FX_LX_EINVAL 22

#endif
