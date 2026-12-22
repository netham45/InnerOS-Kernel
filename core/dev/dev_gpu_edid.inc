/*
 * dev_gpu_edid.inc - the EDID of the virtio-gpu scanout (VIRTIO_GPU_F_EDID, docs/PS5_GPU_EDID.md); included by dev_gpu.c.
 *
 * An EDID 1.4 base block (and, for our own identity, one CTA-861 extension) for the CURRENT mode of scanout 0, generated from (w, h): no table, no libc, integer arithmetic only.
 *   - detailed timing 1  the preferred mode = the current mode at 60 Hz, CVT reduced-blanking v1 timings (pixel clock up to 655.35 MHz: 3840x2160 uses 533 MHz);
 *   - detailed timing 2  the next standard mode below it (1920x1080, 1280x720, 1024x768, 800x600), or a dummy descriptor when nothing is smaller;
 *   - range limits       24-75 Hz, 20-160 kHz, default GTF, continuous-frequency flag set: the Linux EDID parser (drm_add_edid_modes) adds the DMT / GTF modes inside the range, so the guest lists
 *                        every standard mode up to the native one (1440p, 1080p, 1600x900, 1280x720, ...), the native one marked preferred;
 *   - standard timings   1920x1080, 1280x720, 1600x900, 1680x1050, 1280x800, 1440x900, 1024x768, 800x600 at 60 Hz;
 *   - identity           the maker code and monitor name the presenter's outer compositor reports (identity string "PPP:XXXX:name", PPP three capital letters, XXXX hex), else "InnerOS"
 *                        (EDID limits the name to 13 characters).  Product and serial are always 1, so the desktop keeps its settings while the maker stays the same.
 *   - our own identity   the desktop (KWin) labels a display "<maker> <name>", the maker being the pnp.ids name, else the text of a 0xfe descriptor, else the three letters.  To be
 *                        labelled "InnerOS" alone the maker code is one nobody has ("NOS") and descriptor 2 is a blank 0xfe text; detailed timing 2 then moves, unchanged, to the
 *                        extension.  (edid-decode --check reports that blank text; a text it accepts would be shown.)
 * Physical size 600 mm wide (the aspect of the mode gives the height) so the guest's DPI stays near 90-120 whatever the pixel size.
 * Pure function of (w, h, identity): the mode changes (lkl_dev_gpu_display, the presenter's configure) raise the DISPLAY config event, after which the Linux driver fetches the EDID again.
 */
#define EDID_LEN 128u

static void
edid_dtd(u8 *d, u32 w, u32 h)
{
    /* CVT-RB v1 at 60 Hz: hblank 160 (front porch 48, sync 32, back porch 80), vfront 3, vsync by aspect, vblank >= 460 us and >= vfront + vsync + 6 */
    const u32 hblank = 160, hfront = 48, hsync = 32;
    const u32 vfront = 3;
    u32 vsync, vbi, vminbi, vblank, htotal, vtotal, clk, hmm, vmm;
    u64 clk_hz;

    if (w * 3u == h * 4u)
        vsync = 4;
    else if (w * 9u == h * 16u)
        vsync = 5;
    else if (w * 10u == h * 16u)
        vsync = 6;
    else if (w * 4u == h * 5u || w * 9u == h * 15u)
        vsync = 7;
    else
        vsync = 10;
    vbi = (u32)((460000ull * h) / 16206667ull) + 1u;          /* 460 us / the estimated line time of a 60 Hz frame whose blanking is 460 us */
    vminbi = vfront + vsync + 6u;
    vblank = vbi > vminbi ? vbi : vminbi;
    htotal = w + hblank;
    vtotal = h + vblank;
    clk_hz = (u64)htotal * vtotal * 60ull;
    clk = (u32)(clk_hz / 250000ull) * 25u;                       /* CVT steps of 0.25 MHz, in the EDID's 10 kHz units */
    if (clk > 65535u)
        clk = 65535u;
    hmm = 600u;
    vmm = (u32)((u64)hmm * h / w);
    d[0] = (u8)clk;
    d[1] = (u8)(clk >> 8);
    d[2] = (u8)w;
    d[3] = (u8)hblank;
    d[4] = (u8)((w >> 8) << 4 | (hblank >> 8));
    d[5] = (u8)h;
    d[6] = (u8)vblank;
    d[7] = (u8)((h >> 8) << 4 | (vblank >> 8));
    d[8] = (u8)hfront;
    d[9] = (u8)hsync;
    d[10] = (u8)((vfront & 15u) << 4 | (vsync & 15u));
    d[11] = (u8)((hfront >> 8) << 6 | (hsync >> 8) << 4 | (vfront >> 4) << 2 | (vsync >> 4));
    d[12] = (u8)hmm;
    d[13] = (u8)vmm;
    d[14] = (u8)((hmm >> 8) << 4 | (vmm >> 8));
    d[15] = 0;
    d[16] = 0;
    d[17] = 0x1a;                                                /* digital separate sync, +hsync, -vsync (CVT-RB) */
}

static void
edid_text(u8 *d, u8 tag, const char *s)
{
    u32 i = 0;

    d[0] = d[1] = d[2] = 0;
    d[3] = tag;
    d[4] = 0;
    for (; i < 13u && s[i] != 0; i++)
        d[5 + i] = (u8)s[i];
    if (i < 13u)
        d[5 + i++] = 0x0a;
    for (; i < 13u; i++)
        d[5 + i] = 0x20;
}

/* One standard timing: hres in pixels (a multiple of 8, 256 .. 2288), the aspect (0 16:10, 1 4:3, 2 5:4, 3 16:9), 60 Hz. */
static void
edid_std(u8 *d, u32 hres, u32 aspect)
{
    d[0] = (u8)(hres / 8u - 31u);
    d[1] = (u8)(aspect << 6);                                    /* vertical frequency 60 Hz = 0 */
}

/* The screen's maker word (EDID bytes 8/9, big endian) and name out of "PPP:XXXX:name" (PPP three capitals, XXXX hex).  0 = not an identity (the outputs are untouched). */
static int
edid_identity(const char *id, u32 *mfg, const char **name)
{
    u32 i, m = 0;

    if (id == 0)
        return 0;
    for (i = 0; i < 3u; i++) {
        if (id[i] < 'A' || id[i] > 'Z')
            return 0;
        m = m << 5 | (u32)(id[i] - '@');
    }
    if (id[3] != ':')
        return 0;
    for (i = 4; i < 8u; i++) {
        u32 c = (u8)id[i];

        if (c - '0' > 9u && (c | 0x20u) - 'a' >= 6u)
            return 0;
    }
    if (id[8] != ':' || id[9] == 0)
        return 0;
    *mfg = m;
    *name = id + 9;
    return 1;
}

static void
edid_checksum(u8 *block)
{
    u32 i, sum = 0;

    for (i = 0; i < 127u; i++)
        sum += block[i];
    block[127] = (u8)(256u - (sum & 255u)) & 0xffu;
}

/* Builds the EDID into out[2 * EDID_LEN] for the current mode w x h (32 .. 4095 per side: the callers' bounds are 32 and 3840x2160 pixels) and the display identity (NULL or "" = our own);
 * returns its length, one block or two. */
static u32
gpu_edid_build(u8 *out, u32 w, u32 h, const char *identity)
{
    u32 mfg = 0x39f3u, own;                                          /* "NOS" */
    const char *name = "InnerOS";
    static const struct { u16 w, h; } below[] = { { 1920, 1080 }, { 1280, 720 }, { 1024, 768 }, { 800, 600 } };
    static const u8 chroma[10] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };    /* sRGB primaries */
    static const struct { u16 hres; u8 aspect; } std[8] = {
        { 1920, 3 }, { 1280, 3 }, { 1600, 3 }, { 1680, 0 }, { 1280, 0 }, { 1440, 0 }, { 1024, 1 }, { 800, 1 } };
    u32 i, area = w * h, second = 0xffffffffu, len = EDID_LEN;
    u32 vmm = (u32)((u64)600u * h / w);
    u32 cmx;

    for (i = 0; i < EDID_LEN; i++)
        out[i] = 0;
    out[1] = out[2] = out[3] = out[4] = out[5] = out[6] = 0xff;     /* 00 FF FF FF FF FF FF 00 */
    own = !edid_identity(identity, &mfg, &name);
    out[8] = (u8)(mfg >> 8);                                         /* manufacturer */
    out[9] = (u8)mfg;
    out[10] = 1;                                                     /* product 1 */
    out[12] = 1;                                                     /* serial 1 */
    out[16] = 1;                                                     /* week 1 */
    out[17] = 36;                                                    /* 1990 + 36 */
    out[18] = 1;                                                     /* EDID 1.4 */
    out[19] = 4;
    out[20] = 0xa2;                                                  /* digital, 8 bits per colour, HDMI-a */
    out[21] = 60;                                                    /* cm */
    cmx = (vmm + 5u) / 10u;
    out[22] = (u8)(cmx > 255u ? 255u : cmx);
    out[23] = 120;                                                   /* gamma 2.2 */
    out[24] = 0x07;                                                  /* RGB 4:4:4, sRGB, preferred timing = the first descriptor, continuous frequency */
    for (i = 0; i < 10u; i++)
        out[25 + i] = chroma[i];
    out[35] = 0x21;                                                  /* established: 640x480@60, 800x600@60 */
    out[36] = 0x08;                                                  /* 1024x768@60 */
    for (i = 0; i < 8u; i++)
        edid_std(&out[38 + 2 * i], std[i].hres, std[i].aspect);
    edid_dtd(&out[54], w, h);
    for (i = 0; i < sizeof(below) / sizeof(below[0]); i++)
        if ((u32)below[i].w * below[i].h < area) {
            second = i;
            break;
        }
    if (own) {
        edid_text(&out[72], 0xfe, "");                               /* see "our own identity" above */
    } else if (second != 0xffffffffu) {
        edid_dtd(&out[72], below[second].w, below[second].h);
    } else {
        out[72 + 3] = 0x10;                                          /* dummy descriptor */
    }
    out[90 + 3] = 0xfd;                                              /* range limits */
    out[90 + 5] = 24;                                                /* vertical 24 .. 75 Hz */
    out[90 + 6] = 75;
    out[90 + 7] = 20;                                                /* horizontal 20 .. 160 kHz (640x480 CVT-RB is 29.6 kHz) */
    out[90 + 8] = 160;
    out[90 + 9] = 66;                                                /* max pixel clock 660 MHz (the 3840x2160 CVT-RB clock is 533 MHz) */
    out[90 + 10] = 0;                                                /* default GTF */
    out[90 + 11] = 0x0a;
    for (i = 12; i < 18u; i++)
        out[90 + i] = 0x20;
    edid_text(&out[108], 0xfc, name);
    if (own && second != 0xffffffffu) {
        u8 *ext = out + EDID_LEN;

        for (i = 0; i < EDID_LEN; i++)
            ext[i] = 0;
        ext[0] = 0x02;                                               /* CTA-861 extension */
        ext[1] = 0x03;                                               /* revision 3 */
        ext[2] = 7;                                                  /* detailed timings from byte 7, after one data block */
        ext[3] = 0x80;                                               /* underscans IT formats; RGB only, no audio */
        ext[4] = 0xe2;                                               /* video capability data block: selectable RGB range, never overscans */
        ext[6] = 0x4a;
        edid_dtd(&ext[7], below[second].w, below[second].h);
        edid_checksum(ext);
        out[126] = 1;
        len += EDID_LEN;
    }
    edid_checksum(out);
    return len;
}
