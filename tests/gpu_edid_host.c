/* Host test of the scanout EDID generator (core/dev/dev_gpu_edid.inc): an independent decoder checks the 128-byte EDID 1.4 block for every mode the scanout can have (header, checksum, version, the preferred detailed
 * timing = the mode at 59-60 Hz, the second timing strictly smaller, the range limits cover the native line rate and pixel clock, the monitor name, the standard timings decode, no descriptor overlaps). */
#include <stdio.h>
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

static void check_mode(u32 w, u32 h)
{
    u8 e[128];
    struct dtd t, t2;
    u32 sum = 0, i, vt, ht;
    double hz;

    gpu_edid_build(e, w, h, NULL);
    for (i = 0; i < 128; i++) sum += e[i];
    CHECK((sum & 255u) == 0);                                                   /* checksum */
    CHECK(e[0] == 0 && e[1] == 0xff && e[6] == 0xff && e[7] == 0 && e[18] == 1 && e[19] == 4);
    CHECK((e[20] & 0x80) != 0);                                                 /* digital */
    CHECK(e[126] == 0);
    CHECK(((e[8] << 8 | e[9]) >> 10 & 31) == 12 && ((e[8] << 8 | e[9]) >> 5 & 31) == 11 && ((e[8] << 8 | e[9]) & 31) == 12);   /* "LKL" */
    CHECK((e[24] & 0x02) != 0 && (e[24] & 0x01) != 0);                         /* preferred timing in the first descriptor, continuous frequency */
    CHECK(dec_dtd(&e[54], &t) == 1);
    CHECK(t.ha == w && t.va == h);                                              /* the preferred mode is the current mode */
    ht = t.ha + t.hb;
    vt = t.va + t.vb;
    hz = (double)t.clk_khz * 1000.0 / ((double)ht * vt);
    CHECK(hz > 59.0 && hz <= 60.001);                                           /* 60 Hz (the clock is rounded down to CVT's 0.25 MHz) */
    CHECK(t.hb == 160 && t.hf == 48 && t.hs == 32);                             /* reduced blanking */
    CHECK(t.vf == 3 && t.vs >= 4 && t.vs <= 10 && t.vb >= t.vf + t.vs + 6);
    CHECK(t.hmm == 600 && t.vmm >= 1 && t.vmm * w >= 600u * h - w && t.vmm * w <= 600u * h);   /* the physical size follows the aspect */
    CHECK(t.clk_khz <= 655350u);
    /* the second descriptor: a strictly smaller mode or a dummy (tag 0x10) */
    if (dec_dtd(&e[72], &t2)) {
        CHECK((u64)t2.ha * t2.va < (u64)w * h);
        hz = (double)t2.clk_khz * 1000.0 / ((double)(t2.ha + t2.hb) * (t2.va + t2.vb));
        CHECK(hz > 59.0 && hz <= 60.001);
    } else {
        CHECK(e[72 + 3] == 0x10 && w * h <= 800u * 600u);
    }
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

int main(void)
{
    static const u32 modes[][2] = { { 3840, 2160 }, { 2560, 1440 }, { 1920, 1080 }, { 1920, 1200 }, { 1680, 1050 }, { 1600, 900 }, { 1366, 768 }, { 1280, 1024 }, { 1280, 720 }, { 1024, 768 },
                                    { 800, 600 }, { 640, 480 }, { 1920, 540 }, { 3840, 1600 }, { 1024, 600 } };
    unsigned i;
    u8 a[128], b[128];

    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if ((u64)modes[i][0] * modes[i][1] <= 3840ull * 2160ull)
            check_mode(modes[i][0], modes[i][1]);
    gpu_edid_build(a, 32, 32, NULL);                                            /* the smallest legal scanout: still a valid block */
    { u32 s = 0, k; for (k = 0; k < 128; k++) s += a[k]; CHECK((s & 255u) == 0 && a[54 + 2] == 32); }
    /* a pure function of the mode */
    gpu_edid_build(a, 1920, 1080, NULL);
    gpu_edid_build(b, 1920, 1080, "");
    CHECK(memcmp(a, b, 128) == 0);
    gpu_edid_build(b, 1280, 720, NULL);
    CHECK(memcmp(a, b, 128) != 0);
    /* a real display's identity: its manufacturer, product and name; every other byte but the checksum is ours */
    gpu_edid_build(b, 1920, 1080, "SNY:82d9:SONY TV  *30 and more");
    CHECK(b[8] == 0x4d && b[9] == 0xd9 && b[10] == 0xd9 && b[11] == 0x82);
    CHECK(b[108 + 3] == 0xfc && memcmp(&b[108 + 5], "SONY TV  *30 ", 13) == 0);
    CHECK(memcmp(a, b, 8) == 0 && memcmp(&a[12], &b[12], 108 + 5 - 12) == 0 && a[126] == b[126]);
    { u32 s = 0, k; for (k = 0; k < 128; k++) s += b[k]; CHECK((s & 255u) == 0); }
    /* anything that is not "PPP:XXXX:name" is our own identity */
    {
        static const char *const bad[] = { "SNY", "sny:82d9:TV", "SNY:82g9:TV", "SNY:82d9:", "PS5 VideoOut 1920x1080 60.000 Hz" };

        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            gpu_edid_build(b, 1920, 1080, bad[i]);
            CHECK(memcmp(a, b, 128) == 0);
        }
    }
    CHECK(a[8] == 0x31 && a[9] == 0x6c && a[10] == 1 && a[11] == 0);
    /* the exact well-known timing of 1920x1080 CVT-RB: htotal 2080, vtotal 1111, 138.5 MHz */
    gpu_edid_build(a, 1920, 1080, NULL);
    CHECK(a[54] == 0x1a && a[55] == 0x36 && a[56] == 0x80 && a[57] == 160 && a[58] == 0x70 && a[59] == 0x38 && a[60] == 31 && a[61] == 0x40);
    if (fails)
        return 1;
    printf("gpu_edid_host: ok\n");
    return 0;
}
