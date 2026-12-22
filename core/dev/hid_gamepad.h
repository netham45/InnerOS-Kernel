/* hid_gamepad.h - constants of the USB HID specification and the USB/Bluetooth vendor registry, and the one question asked of a report
 * descriptor: is this a gamepad?  Protocol facts only, nothing of any host kernel. */
#ifndef LKL_HID_GAMEPAD_H
#define LKL_HID_GAMEPAD_H

#define HID_VENDOR_SONY             0x054c
#define HID_PRODUCT_PSVR2_SENSE_L   0x0e45
#define HID_PRODUCT_PSVR2_SENSE_R   0x0e46
#define HID_BUS_BLUETOOTH           5u          /* Linux BUS_BLUETOOTH, what the guest matches drivers by */

/* A joystick, gamepad or multi-axis application collection.  Short items only move the global usage page and the local usage. */
static inline int hid_is_gamepad(const unsigned char *d, unsigned n)
{
    unsigned i = 0, page = 0, usage = 0, depth = 0;

    while (i < n) {
        const unsigned item = d[i];
        unsigned size = item & 3u, value = 0, k;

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
            value |= (unsigned)d[i + 1u + k] << (8u * k);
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

#endif
