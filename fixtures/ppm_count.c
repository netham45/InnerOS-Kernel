/*
 * ppm_count.c - count pixels of given colours in a binary PPM (P6) screenshot.  ppm_count FILE 0xRRGGBB [0xRRGGBB ...]  ->  {"w":W,"h":H,"counts":[n,...]}
 * Used on the FreeBSD side to read a compositor screenshot (grim -t ppm).
 *   ppm_count FILE --stats  ->  {"w":W,"h":H,"distinct":N,"background":0xRRGGBB,"other":pixels differing from the most common colour,"hash":FNV-1a of the pixel data}
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    FILE *f;
    int w, h, maxv, i;
    unsigned long long *cnt;
    uint32_t *want;
    long px, n;
    unsigned char rgb[3];

    if (argc < 3 || (f = fopen(argv[1], "rb")) == NULL)
        return 2;
    if (fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3 || fgetc(f) == EOF)
        return 3;
    if (!strcmp(argv[2], "--stats")) {
        enum { SLOTS = 4096 };
        static uint32_t col[SLOTS];
        static unsigned long long num[SLOTS];
        unsigned long long hash = 1469598103934665603ull, total = 0, best = 0;
        uint32_t bgc = 0;
        int distinct = 0;

        for (px = 0; px < (long)w * h; px++) {
            uint32_t c;
            int k;

            if (fread(rgb, 1, 3, f) != 3)
                break;
            for (k = 0; k < 3; k++)
                hash = (hash ^ rgb[k]) * 1099511628211ull;
            c = ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
            for (k = 0; k < distinct && col[k] != c; k++)
                ;
            if (k == distinct) {
                if (distinct == SLOTS)
                    continue;
                col[distinct++] = c;
            }
            num[k]++;
            total++;
        }
        for (i = 0; i < distinct; i++)
            if (num[i] > best) { best = num[i]; bgc = col[i]; }
        printf("{\"w\":%d,\"h\":%d,\"distinct\":%d,\"background\":%u,\"other\":%llu,\"hash\":%llu}\n", w, h, distinct, bgc, total - best, hash);
        return 0;
    }
    n = argc - 2;
    cnt = calloc((size_t)n, sizeof(*cnt));
    want = calloc((size_t)n, sizeof(*want));
    for (i = 0; i < n; i++)
        want[i] = (uint32_t)strtoul(argv[i + 2], NULL, 0);
    for (px = 0; px < (long)w * h; px++) {
        uint32_t c;

        if (fread(rgb, 1, 3, f) != 3)
            break;
        c = ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
        for (i = 0; i < n; i++)
            if (c == want[i])
                cnt[i]++;
    }
    printf("{\"w\":%d,\"h\":%d,\"counts\":[", w, h);
    for (i = 0; i < n; i++)
        printf("%s%llu", i ? "," : "", cnt[i]);
    printf("]}\n");
    return 0;
}
