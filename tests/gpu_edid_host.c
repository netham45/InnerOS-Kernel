/* Run by tests/gpu_display_host.py.
 * Host test of the scanout EDID generator (core/dev/dev_gpu_edid.inc): an independent decoder checks the 128-byte EDID 1.4 block for every mode the scanout can have (header, checksum, version, the preferred detailed
 * timing = the mode at 59-60 Hz, the second timing strictly smaller, the range limits cover the native line rate and pixel clock, the monitor name, the standard timings decode, no descriptor overlaps). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#include "../core/dev/dev_gpu_edid.inc"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

struct dtd { u32 clk_khz, ha, hb, va, vb, hf, hs, vf, vs, hmm, vmm; };
static int dec_dtd(const u8 *d, struct dtd *o)
{
    if (d[0] == 0 && d[1] == 0)
        return 0;
    o->clk_khz = (u32)(d[0] | d[1] << 8) * 10u;
    o->ha = d[2] | (u32)(d[4] >> 4) << 8;
    o->hb = d[3] | (u32)(d[4] & 15) << 8;
    o->va = d[5] | (u32)(d[7] >> 4) << 8;
    o->vb = d[6] | (u32)(d[7] & 15) << 8;
    o->hf = d[8] | (u32)(d[11] >> 6) << 8;
    o->hs = d[9] | (u32)((d[11] >> 4) & 3) << 8;
    o->vf = (u32)(d[10] >> 4) | (u32)((d[11] >> 2) & 3) << 4;
    o->vs = (u32)(d[10] & 15) | (u32)(d[11] & 3) << 4;
    o->hmm = d[12] | (u32)(d[14] >> 4) << 8;
    o->vmm = d[13] | (u32)(d[14] & 15) << 8;
    return 1;
}

/* A 120 Hz display: its rate for the mode itself (preferred) and smaller sizes in a DisplayID block read as Linux reads it (drm_mode_displayid_detailed), 60 Hz as half of it, limits that cover both. */
static void check_high(u32 w, u32 h, u32 mhz, const char *identity)
{
    u8 e[384];
    struct dtd t;
    u32 i, sum, n, len = gpu_edid_build(e, w, h, mhz, identity), ext = len / 128u - 1u;
    const u8 *x = e + 128 * ext;
    double top_khz = 0, top_mhz = 0;

    CHECK(e[126] == ext && ext == (identity ? 1u : 2u));
    for (n = 0; n <= ext; n++) {
        for (sum = 0, i = 0; i < 128; i++) sum += e[128 * n + i];
        CHECK((sum & 255u) == 0);
    }
    CHECK(dec_dtd(&e[54], &t) && t.ha == w && t.va == h);
    CHECK((double)t.clk_khz * 1e6 / ((t.ha + t.hb) * (t.va + t.vb)) > mhz / 2 - 5 && (double)t.clk_khz * 1e6 / ((t.ha + t.hb) * (t.va + t.vb)) < mhz / 2 + 5);
    CHECK(x[0] == 0x70 && x[1] == 0x13 && x[2] <= 121 && x[5] == 3 && x[7] % 20 == 0 && x[2] == x[7] + 3);
    for (sum = 0, i = 1; i < 1u + 4u + x[2] + 1u; i++) sum += x[i];
    CHECK((sum & 255u) == 0);                                                   /* the section's own checksum */
    for (n = 0; n < x[7] / 20u; n++) {
        const u8 *d = &x[8 + 20 * n];
        const u32 khz = ((d[0] | d[1] << 8 | (u32)d[2] << 16) + 1u) * 10u, ha = (d[4] | d[5] << 8) + 1u, hb = (d[6] | d[7] << 8) + 1u, va = (d[12] | d[13] << 8) + 1u, vb = (d[14] | d[15] << 8) + 1u;
        const double hz = (double)khz * 1000.0 / ((double)(ha + hb) * (va + vb));

        CHECK(hz * 1000 > mhz - 5.0 && hz * 1000 < mhz + 5.0);
        CHECK(((d[3] & 0x80) != 0) == (n == 0) && (n == 0 ? ha == w && va == h : (ha <= w && va <= h && (ha != w || va != h))));
        CHECK(hb == 160 && (d[8] | (d[9] & 0x7f) << 8) == 47 && (d[9] & 0x80) && (d[10] | d[11] << 8) == 31 && (d[16] | d[17] << 8) == 2);
        CHECK(vb * ((double)(ha + hb) / khz) >= 0.459);                         /* CVT's 460 us of vertical blanking, in ms */
        if ((double)khz / (ha + hb) > top_khz) top_khz = (double)khz / (ha + hb);
        if (khz / 1000.0 > top_mhz) top_mhz = khz / 1000.0;
    }
    CHECK(e[90 + 5] == 24 && e[90 + 6] * 1000u >= mhz && e[90 + 7] == 20 && e[90 + 9] * 10.0 >= top_mhz);
    CHECK(e[90 + 8] + ((e[90 + 4] & 8) ? 255 : 0) >= top_khz && (e[90 + 4] & ~8) == 0);
}

static void check_mode(u32 w, u32 h)
{
    u8 e[256], tv[256];
    struct dtd t, t2;
    u32 len;
    u32 sum = 0, i, vt, ht;
    double hz;

    len = gpu_edid_build(e, w, h, 0, NULL);
    CHECK(gpu_edid_build(tv, w, h, 59940, NULL) == len && memcmp(tv, e, len) == 0);           /* only a display of 100 Hz or more changes it */
    for (i = 0; i < 128; i++) sum += e[i];
    CHECK((sum & 255u) == 0);                                                   /* checksum */
    CHECK(e[0] == 0 && e[1] == 0xff && e[6] == 0xff && e[7] == 0 && e[18] == 1 && e[19] == 4);
    CHECK((e[20] & 0x80) != 0);                                                 /* digital */
    CHECK(len == 128u * (1u + e[126]));
    CHECK(e[8] == 0x39 && e[9] == 0xf3 && e[10] == 1 && e[11] == 0 && e[12] == 1);              /* "NOS", product 1, serial 1 */
    CHECK((e[24] & 0x02) != 0 && (e[24] & 0x01) != 0);                         /* preferred timing in the first descriptor, continuous frequency */
    CHECK(dec_dtd(&e[54], &t) == 1);
    CHECK(t.ha == w && t.va == h);                                              /* the preferred mode is the current mode */
    ht = t.ha + t.hb;
    vt = t.va + t.vb;
    hz = (double)t.clk_khz * 1000.0 / ((double)ht * vt);
    CHECK(hz > 59.0 && hz <= 60.001);                                           /* 60 Hz (the clock is rounded down to CVT's 0.25 MHz) */
    CHECK(t.hb == 160 && t.hf == 48 && t.hs == 32);                             /* reduced blanking */
    CHECK(t.vf == 3 && t.vs >= 4 && t.vs <= 10 && t.vb >= t.vf + t.vs + 6);
    CHECK(t.hmm == 580 && t.vmm >= 1 && t.vmm * w >= 580u * h - w && t.vmm * w <= 580u * h);   /* the physical size follows the aspect */
    CHECK(t.clk_khz <= 655350u);
    /* the blank text descriptor: what keeps a maker's code out of the desktop's label */
    CHECK(e[72] == 0 && e[73] == 0 && e[72 + 3] == 0xfe && memcmp(&e[72 + 5], "\n            ", 13) == 0);
    /* with a screen's identity the second descriptor is detailed timing 2 (a strictly smaller mode) or a dummy; under our own the same 18 bytes are in the extension */
    CHECK(gpu_edid_build(tv, w, h, 60000, "SNY:82d9:TV") == 128u && tv[126] == 0);
    if (dec_dtd(&tv[72], &t2)) {
        CHECK((u64)t2.ha * t2.va < (u64)w * h);
        hz = (double)t2.clk_khz * 1000.0 / ((double)(t2.ha + t2.hb) * (t2.va + t2.vb));
        CHECK(hz > 59.0 && hz <= 60.001);
        CHECK(e[126] == 1 && e[128] == 0x02 && e[129] == 0x03 && e[130] == 7 && memcmp(&e[135], &tv[72], 18) == 0);
        for (sum = 0, i = 128; i < 256; i++) sum += e[i];
        CHECK((sum & 255u) == 0);
    } else {
        CHECK(tv[72 + 3] == 0x10 && w * h <= 800u * 600u && e[126] == 0);
    }
    CHECK(memcmp(&e[54], &tv[54], 18) == 0 && memcmp(&e[90], &tv[90], 18) == 0 && memcmp(&e[20], &tv[20], 34) == 0);   /* the modes do not depend on the identity */
    /* range limits: vertical 24-75, horizontal 30-160 kHz, pixel clock covers the native one */
    CHECK(e[90 + 3] == 0xfd && e[90 + 5] == 24 && e[90 + 6] == 75 && e[90 + 7] == 20 && e[90 + 8] == 160 && e[90 + 10] == 0);
    CHECK((u32)e[90 + 9] * 10000u >= t.clk_khz);
    CHECK((double)t.clk_khz * 1000.0 / ht / 1000.0 <= 160.0 && (double)t.clk_khz * 1000.0 / ht / 1000.0 >= 20.0);   /* the line rate is inside the limits */
    CHECK(memcmp(&e[108 + 5], "InnerOS\n     ", 13) == 0 && e[108 + 3] == 0xfc);
    /* standard timings: (hres/8 - 31, aspect << 6 | (hz - 60)) */
    for (i = 0; i < 8; i++) {
        u32 hres = ((u32)e[38 + 2 * i] + 31u) * 8u;

        CHECK(e[38 + 2 * i] > 1 && hres >= 800 && hres <= 1920 && (e[38 + 2 * i + 1] & 63) == 0);
    }
    CHECK(e[38] == 209 && e[39] == 0xc0);                                       /* 1920x1080 16:9 */
}

/* The scale KWin 6.8 gives a display it has no setting for (OutputConfigurationStore::chooseScale: 96 dots an inch, in steps of 5 %, 100 % below 120 %), and the size it gives a Proton
 * game's fullscreen window there: the display's, in whole logical pixels (X11Window::fullscreenMonitorsArea), times the scale.  One line more, and Xwayland copies every frame. */
static void check_desktop_scale(u32 w, u32 h, double want)
{
    u8 e[256];
    struct dtd t;
    double x, y, scale;

    gpu_edid_build(e, w, h, 0, NULL);
    CHECK(dec_dtd(&e[54], &t) == 1);
    x = w / (t.hmm / 25.4) / 96;
    y = h / (t.vmm / 25.4) / 96;
    CHECK((int)e[21] == (int)t.hmm / 10 && abs((int)e[22] * 10 - (int)t.vmm) <= 5);           /* both sizes are the same one */
    scale = round((x < y ? x : y) * 20) / 20;
    if (scale < 1.2)
        scale = 1;
    CHECK(fabs(scale - want) < 1e-9);
    CHECK(round(round(w / scale) * scale) == w && round(round(h / scale) * scale) == h);
}

int main(void)
{
    /* the console's modes */
    check_desktop_scale(3840, 2160, 1.75);
    check_desktop_scale(2560, 1440, 1);
    check_desktop_scale(1920, 1080, 1);
    check_desktop_scale(1280, 720, 1);
    static const u32 modes[][2] = { { 3840, 2160 }, { 2560, 1440 }, { 1920, 1080 }, { 1920, 1200 }, { 1680, 1050 }, { 1600, 900 }, { 1366, 768 }, { 1280, 1024 }, { 1280, 720 }, { 1024, 768 },
                                    { 800, 600 }, { 640, 480 }, { 1920, 540 }, { 3840, 1600 }, { 1024, 600 } };
    unsigned i;
    u8 a[256], b[256];

    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if ((u64)modes[i][0] * modes[i][1] <= 3840ull * 2160ull)
            check_mode(modes[i][0], modes[i][1]);
    check_high(3840, 2160, 119880, NULL);
    check_high(3840, 2160, 119880, "SNY:82d9:TV");
    check_high(2560, 1440, 119880, "SNY:82d9:TV");
    check_high(1920, 1080, 119880, NULL);
    check_high(1920, 1200, 119880, "SNY:82d9:TV");
    gpu_edid_build(a, 32, 32, 0, NULL);                                         /* the smallest legal scanout: still a valid block */
    { u32 s = 0, k; for (k = 0; k < 128; k++) s += a[k]; CHECK((s & 255u) == 0 && a[54 + 2] == 32); }
    /* a pure function of the mode */
    gpu_edid_build(a, 1920, 1080, 0, NULL);
    gpu_edid_build(b, 1920, 1080, 0, "");
    CHECK(memcmp(a, b, 128) == 0);
    gpu_edid_build(b, 1280, 720, 0, NULL);
    CHECK(memcmp(a, b, 128) != 0);
    /* a real display's identity: its maker and name; product and serial stay 1, and the modes are ours */
    gpu_edid_build(b, 1920, 1080, 0, "SNY:82d9:SONY TV  *30 and more");
    CHECK(b[8] == 0x4d && b[9] == 0xd9 && b[10] == 1 && b[11] == 0 && b[126] == 0);
    CHECK(b[108 + 3] == 0xfc && memcmp(&b[108 + 5], "SONY TV  *30 ", 13) == 0);
    CHECK(memcmp(a, b, 8) == 0 && memcmp(&a[12], &b[12], 72 - 12) == 0 && memcmp(&a[90], &b[90], 108 + 5 - 90) == 0);
    { u32 s = 0, k; for (k = 0; k < 128; k++) s += b[k]; CHECK((s & 255u) == 0); }
    /* anything that is not "PPP:XXXX:name" is our own identity */
    {
        static const char *const bad[] = { "SNY", "sny:82d9:TV", "SNY:82g9:TV", "SNY:82d9:", "PS5 VideoOut 1920x1080 60.000 Hz" };

        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            gpu_edid_build(b, 1920, 1080, 0, bad[i]);
            CHECK(memcmp(a, b, 128) == 0);
        }
    }
    CHECK(a[8] == 0x39 && a[9] == 0xf3 && a[10] == 1 && a[11] == 0);
    /* the exact well-known timing of 1920x1080 CVT-RB: htotal 2080, vtotal 1111, 138.5 MHz */
    gpu_edid_build(a, 1920, 1080, 0, NULL);
    CHECK(a[54] == 0x1a && a[55] == 0x36 && a[56] == 0x80 && a[57] == 160 && a[58] == 0x70 && a[59] == 0x38 && a[60] == 31 && a[61] == 0x40);
    if (fails)
        return 1;
    printf("gpu_edid_host: ok\n");
    return 0;
}
