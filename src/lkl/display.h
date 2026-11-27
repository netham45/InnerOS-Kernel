#ifndef LKL_DISPLAY_H
#define LKL_DISPLAY_H

/* Shared guest/presenter pixel format. Frames cross the native boundary only
 * through FRAME_READ; no hosted backing descriptor or lease API survives. */
#define LKL_FRAME_FORMAT_XRGB8888 0x34325258u
#define LKL_DISPLAY_MAX_DIMENSION 4096U

#endif
