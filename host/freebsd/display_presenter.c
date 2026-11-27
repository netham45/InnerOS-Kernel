#include "display_presenter.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __FreeBSD__
#include <sys/fbio.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#endif

#define PNG_MAX_WIDTH 4096U

static uint32_t
crc_update(uint32_t crc, const void *data, size_t length)
{
    const unsigned char *bytes = data;

    while (length-- != 0) {
        crc ^= *bytes++;
        for (unsigned int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return crc;
}

static void
store_be32(unsigned char bytes[4], uint32_t value)
{
    bytes[0] = (unsigned char)(value >> 24);
    bytes[1] = (unsigned char)(value >> 16);
    bytes[2] = (unsigned char)(value >> 8);
    bytes[3] = (unsigned char)value;
}

static void
store_le16(unsigned char bytes[2], uint16_t value)
{
    bytes[0] = (unsigned char)value;
    bytes[1] = (unsigned char)(value >> 8);
}

static void
store_le32(unsigned char bytes[4], uint32_t value)
{
    bytes[0] = (unsigned char)value;
    bytes[1] = (unsigned char)(value >> 8);
    bytes[2] = (unsigned char)(value >> 16);
    bytes[3] = (unsigned char)(value >> 24);
}

static int
write_exact(FILE *stream, const void *bytes, size_t length)
{
    return fwrite(bytes, 1, length, stream) == length ? 0 : EIO;
}

int
display_write_png(const char *path, const uint32_t *xrgb, uint32_t width,
    uint32_t height, uint32_t stride)
{
    static const unsigned char signature[8] =
        { 137, 80, 78, 71, 13, 10, 26, 10 };
    unsigned char row[1 + PNG_MAX_WIDTH * 3U];
    unsigned char word[4], ihdr[13], zheader[2] = { 0x78, 0x01 };
    uint64_t payload64;
    uint32_t crc, adler_a = 1, adler_b = 0, payload;
    FILE *stream;
    int error = 0;

    if (path == NULL || xrgb == NULL || width == 0 || height == 0 ||
        width > PNG_MAX_WIDTH || stride < width * sizeof(*xrgb))
        return EINVAL;
    payload64 = 2U + (uint64_t)height * (5U + 1U + 3U * width) + 4U;
    if (payload64 > UINT32_MAX)
        return EOVERFLOW;
    payload = (uint32_t)payload64;
    stream = fopen(path, "wb");
    if (stream == NULL)
        return errno;
    if ((error = write_exact(stream, signature, sizeof(signature))) != 0)
        goto out;

    store_be32(word, sizeof(ihdr));
    if ((error = write_exact(stream, word, sizeof(word))) != 0 ||
        (error = write_exact(stream, "IHDR", 4)) != 0)
        goto out;
    store_be32(ihdr, width);
    store_be32(ihdr + 4, height);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    if ((error = write_exact(stream, ihdr, sizeof(ihdr))) != 0)
        goto out;
    crc = crc_update(crc_update(UINT32_MAX, "IHDR", 4), ihdr, sizeof(ihdr));
    store_be32(word, ~crc);
    if ((error = write_exact(stream, word, sizeof(word))) != 0)
        goto out;

    store_be32(word, payload);
    if ((error = write_exact(stream, word, sizeof(word))) != 0 ||
        (error = write_exact(stream, "IDAT", 4)) != 0)
        goto out;
    crc = crc_update(UINT32_MAX, "IDAT", 4);
    if ((error = write_exact(stream, zheader, sizeof(zheader))) != 0)
        goto out;
    crc = crc_update(crc, zheader, sizeof(zheader));
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *source = (const uint32_t *)
            ((const unsigned char *)xrgb + (size_t)y * stride);
        uint16_t row_length = (uint16_t)(1U + 3U * width);
        unsigned char block[5];

        row[0] = 0;
        for (uint32_t x = 0; x < width; x++) {
            row[1 + x * 3] = (unsigned char)(source[x] >> 16);
            row[2 + x * 3] = (unsigned char)(source[x] >> 8);
            row[3 + x * 3] = (unsigned char)source[x];
        }
        block[0] = y + 1U == height ? 1U : 0U;
        store_le16(block + 1, row_length);
        store_le16(block + 3, (uint16_t)~row_length);
        if ((error = write_exact(stream, block, sizeof(block))) != 0 ||
            (error = write_exact(stream, row, row_length)) != 0)
            goto out;
        crc = crc_update(crc_update(crc, block, sizeof(block)), row,
            row_length);
        for (uint32_t index = 0; index < row_length; index++) {
            adler_a = (adler_a + row[index]) % 65521U;
            adler_b = (adler_b + adler_a) % 65521U;
        }
    }
    store_be32(word, (adler_b << 16) | adler_a);
    if ((error = write_exact(stream, word, sizeof(word))) != 0)
        goto out;
    crc = crc_update(crc, word, sizeof(word));
    store_be32(word, ~crc);
    if ((error = write_exact(stream, word, sizeof(word))) != 0)
        goto out;

    store_be32(word, 0);
    if ((error = write_exact(stream, word, sizeof(word))) != 0 ||
        (error = write_exact(stream, "IEND", 4)) != 0)
        goto out;
    crc = crc_update(UINT32_MAX, "IEND", 4);
    store_be32(word, ~crc);
    error = write_exact(stream, word, sizeof(word));
out:
    if (fclose(stream) != 0 && error == 0)
        error = EIO;
    return error;
}

int
display_write_wav(const char *path, const int16_t *samples,
    size_t frame_count, uint32_t sample_rate, uint16_t channels)
{
    unsigned char header[44] = {0};
    uint64_t bytes64;
    uint32_t bytes;
    FILE *stream;
    int error = 0;

    if (path == NULL || samples == NULL || channels == 0 || sample_rate == 0)
        return EINVAL;
    bytes64 = frame_count * (uint64_t)channels * sizeof(*samples);
    if (bytes64 > UINT32_MAX - 36U)
        return EOVERFLOW;
    bytes = (uint32_t)bytes64;
    memcpy(header, "RIFF", 4); store_le32(header + 4, 36U + bytes);
    memcpy(header + 8, "WAVEfmt ", 8); store_le32(header + 16, 16);
    store_le16(header + 20, 1); store_le16(header + 22, channels);
    store_le32(header + 24, sample_rate);
    store_le32(header + 28, sample_rate * channels * 2U);
    store_le16(header + 32, channels * 2U); store_le16(header + 34, 16);
    memcpy(header + 36, "data", 4); store_le32(header + 40, bytes);
    stream = fopen(path, "wb");
    if (stream == NULL)
        return errno;
    if ((error = write_exact(stream, header, sizeof(header))) == 0)
        error = write_exact(stream, samples, bytes);
    if (fclose(stream) != 0 && error == 0)
        error = EIO;
    return error;
}

int
display_present_native_audio(const int16_t *samples, size_t frame_count,
    uint32_t sample_rate, uint16_t channels, char *device,
    size_t device_capacity)
{
#ifdef __FreeBSD__
    const char *path = "/dev/dsp";
    const unsigned char *bytes = (const unsigned char *)samples;
    size_t remaining;
    int descriptor, format = AFMT_S16_LE, channel_count, rate, saved = 0;

    if (samples == NULL || frame_count == 0 || channels == 0 ||
        sample_rate == 0 ||
        frame_count > SIZE_MAX / channels / sizeof(*samples))
        return EINVAL;
    if (sample_rate > INT32_MAX)
        return EOVERFLOW;
    channel_count = channels;
    rate = (int)sample_rate;
    descriptor = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    if (descriptor < 0)
        return errno;
    if (ioctl(descriptor, SNDCTL_DSP_SETFMT, &format) != 0) {
        saved = errno;
        goto out;
    }
    if (format != AFMT_S16_LE) {
        saved = ENOTSUP;
        goto out;
    }
    if (ioctl(descriptor, SNDCTL_DSP_CHANNELS, &channel_count) != 0) {
        saved = errno;
        goto out;
    }
    if (channel_count != channels) {
        saved = ENOTSUP;
        goto out;
    }
    if (ioctl(descriptor, SNDCTL_DSP_SPEED, &rate) != 0) {
        saved = errno;
        goto out;
    }
    if (rate != (int)sample_rate) {
        saved = ENOTSUP;
        goto out;
    }
    remaining = frame_count * channels * sizeof(*samples);
    while (remaining != 0) {
        ssize_t written = write(descriptor, bytes, remaining);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0) {
            saved = written < 0 ? errno : EIO;
            goto out;
        }
        bytes += (size_t)written;
        remaining -= (size_t)written;
    }
    if (device != NULL && device_capacity != 0)
        (void)snprintf(device, device_capacity, "%s", path);
out:
    if (close(descriptor) != 0 && saved == 0)
        saved = errno;
    return saved;
#else
    (void)samples; (void)frame_count; (void)sample_rate; (void)channels;
    if (device != NULL && device_capacity != 0)
        device[0] = '\0';
    return ENOTSUP;
#endif
}

int
display_present_native_framebuffer(const uint32_t *xrgb, uint32_t width,
    uint32_t height, uint32_t stride, char *device, size_t device_capacity)
{
#ifdef __FreeBSD__
    static const char *const paths[] = { "/dev/fb0", "/dev/ttyv0" };
    struct fbtype type;
#ifdef FBIO_GETRGBOFFS
    struct fb_rgboffs offsets = { .red = 16, .green = 8, .blue = 0 };
#else
    struct { int red, green, blue; } offsets = { 16, 8, 0 };
#endif
    unsigned int line_width;
    unsigned char *mapping;
    int descriptor = -1, saved = ENOENT;
    const char *selected = NULL;

    if (xrgb == NULL || width == 0 || height == 0 || stride < width * 4U)
        return EINVAL;
    for (size_t index = 0; index < sizeof(paths) / sizeof(paths[0]); index++) {
        descriptor = open(paths[index], O_RDWR | O_CLOEXEC);
        if (descriptor >= 0) { selected = paths[index]; break; }
        saved = errno;
    }
    if (descriptor < 0)
        return saved;
    if (ioctl(descriptor, FBIOGTYPE, &type) != 0) { saved = errno; goto out; }
    if (type.fb_depth != 32 || type.fb_width <= 0 || type.fb_height <= 0 ||
        type.fb_size <= 0) { saved = ENOTSUP; goto out; }
    line_width = (unsigned int)type.fb_size / (unsigned int)type.fb_height;
#ifdef FBIO_GETLINEWIDTH
    (void)ioctl(descriptor, FBIO_GETLINEWIDTH, &line_width);
#endif
#ifdef FBIO_GETRGBOFFS
    (void)ioctl(descriptor, FBIO_GETRGBOFFS, &offsets);
#endif
    if (width > (uint32_t)type.fb_width) width = (uint32_t)type.fb_width;
    if (height > (uint32_t)type.fb_height) height = (uint32_t)type.fb_height;
    if (offsets.red > 24 || offsets.green > 24 || offsets.blue > 24 ||
        line_width < width * sizeof(uint32_t)) {
        saved = ENOTSUP;
        goto out;
    }
    mapping = mmap(NULL, (size_t)type.fb_size, PROT_READ | PROT_WRITE,
        MAP_SHARED, descriptor, 0);
    if (mapping == MAP_FAILED) { saved = errno; goto out; }
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *source = (const uint32_t *)
            ((const unsigned char *)xrgb + (size_t)y * stride);
        uint32_t *destination = (uint32_t *)(mapping + (size_t)y * line_width);
        for (uint32_t x = 0; x < width; x++) {
            uint32_t red = (source[x] >> 16) & 0xffU;
            uint32_t green = (source[x] >> 8) & 0xffU;
            uint32_t blue = source[x] & 0xffU;
            destination[x] = (red << offsets.red) | (green << offsets.green) |
                (blue << offsets.blue);
        }
    }
    saved = munmap(mapping, (size_t)type.fb_size) == 0 ? 0 : errno;
    if (saved == 0 && device != NULL && device_capacity != 0)
        (void)snprintf(device, device_capacity, "%s", selected);
out:
    if (close(descriptor) != 0 && saved == 0)
        saved = errno;
    return saved;
#else
    (void)xrgb; (void)width; (void)height; (void)stride;
    if (device != NULL && device_capacity != 0)
        device[0] = '\0';
    return ENOTSUP;
#endif
}
