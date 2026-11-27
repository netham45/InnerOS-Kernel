#ifndef FREEBSD_DISPLAY_PRESENTER_H
#define FREEBSD_DISPLAY_PRESENTER_H

#include <stddef.h>
#include <stdint.h>

int display_write_png(const char *path, const uint32_t *xrgb,
    uint32_t width, uint32_t height, uint32_t stride);
int display_write_wav(const char *path, const int16_t *samples,
    size_t frame_count, uint32_t sample_rate, uint16_t channels);
/* Returns zero after writing the captured PCM stream to FreeBSD OSS, or a
 * native errno when /dev/dsp is absent or does not accept the exact format. */
int display_present_native_audio(const int16_t *samples, size_t frame_count,
    uint32_t sample_rate, uint16_t channels, char *device,
    size_t device_capacity);
/* Returns zero when presented, otherwise a native errno.  The headless PNG
 * remains authoritative when the VM has no writable vt/fb device. */
int display_present_native_framebuffer(const uint32_t *xrgb, uint32_t width,
    uint32_t height, uint32_t stride, char *device, size_t device_capacity);

#endif
