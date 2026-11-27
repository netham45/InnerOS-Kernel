/*
 * ppm_regions.c - pixel statistics of a binary PPM (P6) capture of the outer compositor (grim -t ppm), for the B9 desktop test (scripts/core-b9.py).
 * Built and run on the FreeBSD side next to ppm_count; unlike ppm_count --stats it keeps its colour tables in hash sets, so a photographic wallpaper (hundreds of
 * thousands of colours) costs one pass.
 *
 *   ppm_regions FILE [--outside 0xRRGGBB]
 *       {"w":W,"h":H,"distinct":N,"capped":0|1,"background":RGB (most common colour),"other":pixels differing from it,"hash":FNV-1a of the pixel data,
 *        "bbox":[x0,y0,x1,y1],"wall":BAND,"panel":BAND}        (colours are decimal 0xRRGGBB values)
 *       BAND = {"y0":..,"y1":..,"x0":..,"x1":..,"pixels":N,"dom":RGB,"dom_pm":permille of the band's pixels that have the band's most common colour,
 *               "distinct":N,"capped":0|1,"mean":[R,G,B]}
 *       bbox  = the rectangle holding every pixel that is not the --outside colour (the empty outer screen's colour: the nested desktop's window is the only thing that
 *               is not); the whole image when --outside is not given
 *       wall  = rows 20 %..55 % of the bbox height, columns 10 %..90 % of its width (the desktop's wallpaper area: nothing but the wallpaper and, in the middle, windows
 *               the test opened later)
 *       panel = the bbox's bottom rows over its full width: from the strongest horizontal edge found in rows y1-96..y1-24 (the panel's top: the mean over the width of the
 *               largest per-channel difference between two neighbouring rows; "edge_row", "edge_x10" = that mean x 10) down to y1-4; no edge (< 3.0) -> rows y1-72..y1-4.
 *               The Plasma panel is 44 px high at the bottom of the nested desktop, opaque or translucent: the edge is there either way
 *   ppm_regions --diff A B
 *       {"w":W,"h":H,"diff_pixels":N (any channel differs),"diff_big":N (a channel differs by >= 24)}
 * Exit status: 0 ok, 2 usage/open, 3 not a P6 file, 4 short pixel data, 5 the two images differ in size.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TABLE_BITS = 18, TABLE_SIZE = 1 << TABLE_BITS, TABLE_LIMIT = TABLE_SIZE / 2 };

struct colours {
    uint32_t *key;
    uint32_t *count;       /* 0 = empty slot (a colour is only inserted together with its first count) */
    unsigned distinct;
    int capped;
};

static int
colours_init(struct colours *t)
{
    t->key = malloc(TABLE_SIZE * sizeof(*t->key));
    t->count = calloc(TABLE_SIZE, sizeof(*t->count));
    t->distinct = 0;
    t->capped = 0;
    return t->key != NULL && t->count != NULL;
}

static void
colours_clear(struct colours *t)
{
    memset(t->count, 0, TABLE_SIZE * sizeof(*t->count));
    t->distinct = 0;
    t->capped = 0;
}

static void
colours_add(struct colours *t, uint32_t c)
{
    uint32_t slot = (c * 2654435761u) >> (32 - TABLE_BITS);

    for (;;) {
        if (t->count[slot] == 0) {
            if (t->distinct >= TABLE_LIMIT) {
                t->capped = 1;
                return;
            }
            t->key[slot] = c;
            t->count[slot] = 1;
            t->distinct++;
            return;
        }
        if (t->key[slot] == c) {
            t->count[slot]++;
            return;
        }
        slot = (slot + 1) & (TABLE_SIZE - 1);
    }
}

static uint32_t
colours_dominant(const struct colours *t, uint64_t *best)
{
    uint32_t dom = 0;
    uint32_t i;

    *best = 0;
    for (i = 0; i < TABLE_SIZE; i++)
        if (t->count[i] > *best) {
            *best = t->count[i];
            dom = t->key[i];
        }
    return dom;
}

static int
read_ppm(const char *path, int *w, int *h, unsigned char **px)
{
    FILE *f = fopen(path, "rb");
    int maxv;
    size_t n;

    if (f == NULL)
        return 2;
    if (fscanf(f, "P6 %d %d %d", w, h, &maxv) != 3 || fgetc(f) == EOF || *w <= 0 || *h <= 0 || maxv != 255) {
        fclose(f);
        return 3;
    }
    n = (size_t)*w * (size_t)*h * 3;
    *px = malloc(n);
    if (*px == NULL || fread(*px, 1, n, f) != n) {
        fclose(f);
        return 4;
    }
    fclose(f);
    return 0;
}

static uint32_t
rgb_at(const unsigned char *px, size_t i)
{
    return ((uint32_t)px[3 * i] << 16) | ((uint32_t)px[3 * i + 1] << 8) | px[3 * i + 2];
}

static void
band(const char *name, const unsigned char *px, int w, int y0, int y1, int x0, int x1, struct colours *t, int last, const char *extra)
{
    unsigned long long sum[3] = {0, 0, 0};
    uint64_t best, pixels = 0;
    uint32_t dom;
    int x, y;

    colours_clear(t);
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            size_t i = (size_t)y * w + x;

            colours_add(t, rgb_at(px, i));
            sum[0] += px[3 * i];
            sum[1] += px[3 * i + 1];
            sum[2] += px[3 * i + 2];
            pixels++;
        }
    dom = colours_dominant(t, &best);
    printf("\"%s\":{\"y0\":%d,\"y1\":%d,\"x0\":%d,\"x1\":%d,\"pixels\":%llu,\"dom\":%u,\"dom_pm\":%llu,\"distinct\":%u,\"capped\":%d,\"mean\":[%llu,%llu,%llu]%s}%s",
           name, y0, y1, x0, x1, (unsigned long long)pixels, dom, pixels ? (unsigned long long)(best * 1000 / pixels) : 0ull, t->distinct, t->capped,
           pixels ? sum[0] / pixels : 0ull, pixels ? sum[1] / pixels : 0ull, pixels ? sum[2] / pixels : 0ull, extra, last ? "" : ",");
}

/* The row boundary in [ya, yb) with the largest mean (over x0..x1) of the per-channel difference between the row and the one above it; *strength_x10 = that mean x 10. */
static int
find_edge(const unsigned char *px, int w, int x0, int x1, int ya, int yb, unsigned *strength_x10)
{
    int best_row = ya, x, y, k;
    unsigned long long best = 0;

    *strength_x10 = 0;
    if (x1 <= x0)
        return ya;
    for (y = ya + 1; y < yb; y++) {
        unsigned long long sum = 0;

        for (x = x0; x < x1; x++) {
            int m = 0;

            for (k = 0; k < 3; k++) {
                int d = px[3 * ((size_t)y * w + x) + k] - px[3 * ((size_t)(y - 1) * w + x) + k];

                if (d < 0)
                    d = -d;
                if (d > m)
                    m = d;
            }
            sum += m;
        }
        if (sum > best) {
            best = sum;
            best_row = y;
        }
    }
    *strength_x10 = (unsigned)(best * 10 / (unsigned long long)(x1 - x0));
    return best_row;
}

int
main(int argc, char **argv)
{
    int w, h, rc;
    unsigned char *px;
    struct colours t;

    if (argc == 4 && !strcmp(argv[1], "--diff")) {
        int w2, h2;
        unsigned char *px2;
        unsigned long long diff = 0, big = 0;
        size_t i, n;

        if ((rc = read_ppm(argv[2], &w, &h, &px)) != 0 || (rc = read_ppm(argv[3], &w2, &h2, &px2)) != 0)
            return rc;
        if (w != w2 || h != h2)
            return 5;
        n = (size_t)w * h;
        for (i = 0; i < n; i++) {
            int k, d = 0, m = 0;

            for (k = 0; k < 3; k++) {
                int a = px[3 * i + k] - px2[3 * i + k];

                if (a < 0)
                    a = -a;
                d |= a != 0;
                if (a > m)
                    m = a;
            }
            diff += d;
            big += m >= 24;
        }
        printf("{\"w\":%d,\"h\":%d,\"diff_pixels\":%llu,\"diff_big\":%llu}\n", w, h, diff, big);
        return 0;
    }
    if (argc != 2 && !(argc == 4 && !strcmp(argv[2], "--outside")))
        return 2;
    if ((rc = read_ppm(argv[1], &w, &h, &px)) != 0)
        return rc;
    if (!colours_init(&t))
        return 4;
    {
        unsigned long long hash = 1469598103934665603ull;
        uint64_t best;
        uint32_t bg;
        size_t i, n = (size_t)w * h;
        int bx0 = 0, by0 = 0, bx1 = w, by1 = h, bw, bh, y0, y1;

        if (argc == 4) {
            uint32_t outside = (uint32_t)strtoul(argv[3], NULL, 0);
            int x, y;

            bx0 = w;
            by0 = h;
            bx1 = by1 = 0;
            for (y = 0; y < h; y++)
                for (x = 0; x < w; x++)
                    if (rgb_at(px, (size_t)y * w + x) != outside) {
                        if (x < bx0) bx0 = x;
                        if (x + 1 > bx1) bx1 = x + 1;
                        if (y < by0) by0 = y;
                        if (y + 1 > by1) by1 = y + 1;
                    }
            if (bx1 <= bx0 || by1 <= by0)
                bx0 = by0 = bx1 = by1 = 0;
        }
        bw = bx1 - bx0;
        bh = by1 - by0;
        for (i = 0; i < n * 3; i++)
            hash = (hash ^ px[i]) * 1099511628211ull;
        for (i = 0; i < n; i++)
            colours_add(&t, rgb_at(px, i));
        bg = colours_dominant(&t, &best);
        printf("{\"w\":%d,\"h\":%d,\"distinct\":%u,\"capped\":%d,\"background\":%u,\"other\":%llu,\"hash\":%llu,\"bbox\":[%d,%d,%d,%d],", w, h, t.distinct, t.capped, bg,
               (unsigned long long)(n - best), hash, bx0, by0, bx1, by1);
        {
            char extra[96];
            unsigned edge_x10;
            int edge_row, ya;

            band("wall", px, w, by0 + bh * 20 / 100, by0 + bh * 55 / 100, bx0 + bw / 10, bx0 + bw * 9 / 10, &t, 0, "");
            y1 = by1 - 4 < by0 ? by1 : by1 - 4;
            ya = by1 - 96 < by0 ? by0 : by1 - 96;
            /* the edge is searched up to 24 rows above the bottom (the test's own lower bound): Plasma 6's floating panel ends 8 px above the window's bottom and its lower edge
             * against the wallpaper is the strongest one in the last 96 rows; the panel's TOP edge is what is wanted */
            edge_row = find_edge(px, w, bx0, bx1, ya, by1 - 24 > ya ? by1 - 24 : y1, &edge_x10);
            y0 = edge_x10 >= 30 ? edge_row : (by1 - 72 < by0 ? by0 : by1 - 72);
            if (y1 < y0)
                y1 = y0;
            snprintf(extra, sizeof(extra), ",\"edge_row\":%d,\"edge_x10\":%u", edge_row, edge_x10);
            band("panel", px, w, y0, y1, bx0, bx1, &t, 1, extra);
        }
        printf("}\n");
    }
    return 0;
}
