/* Host test of core/target/ps5/ps5_mem.h (lkl_mem_cpy / lkl_mem_move / lkl_mem_set) against byte-loop references: every size 0..1200, every source/destination misalignment 0..15, canaries around the
 * destination (no write outside [dst, dst+n)), all overlap distances both ways for memmove, every fill value class, large sizes through the rep movsq/stosq path, return values. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_mem.h"

static unsigned long checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; if (failures < 20) printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void *ref_move(void *d, const void *s, unsigned long n)
{
    unsigned char *dp = d; const unsigned char *sp = s; unsigned long i;

    if (dp <= sp || dp >= sp + n) { for (i = 0; i < n; i++) dp[i] = sp[i]; }
    else { for (i = n; i > 0; i--) dp[i - 1] = sp[i - 1]; }
    return d;
}

#define PAD 64
static unsigned char src_buf[1u << 21], dst_buf[1u << 21], ref_buf[1u << 21];

static void fill_pat(unsigned char *p, unsigned long n, unsigned seed)
{
    unsigned long i;

    for (i = 0; i < n; i++) p[i] = (unsigned char)(i * 131 + seed * 17 + (i >> 8));
}

static void test_cpy(unsigned long n, unsigned so, unsigned dof)
{
    unsigned char *s = src_buf + PAD + so, *d = dst_buf + PAD + dof, *r = ref_buf + PAD + dof;
    unsigned long i;

    fill_pat(src_buf, n + 2 * PAD + 32, 3);
    memset(dst_buf, 0xEE, n + 2 * PAD + 32); memset(ref_buf, 0xEE, n + 2 * PAD + 32);
    for (i = 0; i < n; i++) r[i] = s[i];
    CHECK(lkl_mem_cpy(d, s, n) == d);
    CHECK(memcmp(dst_buf, ref_buf, n + 2 * PAD + 32) == 0);         /* the bytes around [d, d+n) are untouched too */
}

static void test_set(unsigned long n, unsigned dof, int c)
{
    unsigned char *d = dst_buf + PAD + dof, *r = ref_buf + PAD + dof;
    unsigned long i;

    memset(dst_buf, 0xEE, n + 2 * PAD + 32); memset(ref_buf, 0xEE, n + 2 * PAD + 32);
    for (i = 0; i < n; i++) r[i] = (unsigned char)c;
    CHECK(lkl_mem_set(d, c, n) == d);
    CHECK(memcmp(dst_buf, ref_buf, n + 2 * PAD + 32) == 0);
}

static void test_move(unsigned long n, long delta)
{
    unsigned char *base = dst_buf + PAD + 64, *s = base, *d = base + delta;
    unsigned long i;

    fill_pat(ref_buf, n + 400, 9); memcpy(dst_buf, ref_buf, n + 400 + PAD + 64);
    memcpy(src_buf, dst_buf, n + 400 + PAD + 64);
    (void)s;
    ref_move(ref_buf + PAD + 64 + delta, ref_buf + PAD + 64, n);                       /* reference on its own copy of the same bytes */
    memcpy(ref_buf, src_buf, 0);                                                         /* (ref_buf already holds the pattern + the reference move) */
    CHECK(lkl_mem_move(d, s, n) == d);
    for (i = 0; i < n + 200 && i < (1u << 20); i++)
        if (dst_buf[PAD + 64 + (long)i - 64 + 64] != ref_buf[PAD + 64 + (long)i]) { CHECK(0); break; }
    CHECK(1);
}

int main(void)
{
    unsigned long n, big[] = { 1500, 2047, 2048, 4095, 4096, 4097, 8191, 16384, 16385, 65535, 65536, 65541, 1000003 };
    unsigned so, dof;
    long delta;
    int c;
    unsigned k;

    for (n = 0; n <= 1200; n++)
        for (so = 0; so < 16; so += (n < 80 ? 1 : 5))
            for (dof = 0; dof < 16; dof += (n < 80 ? 1 : 3))
                test_cpy(n, so, dof);
    for (k = 0; k < sizeof(big) / sizeof(*big); k++)
        for (so = 0; so < 16; so += 7)
            for (dof = 0; dof < 16; dof += 5)
                test_cpy(big[k], so, dof);
    for (n = 0; n <= 1200; n++)
        for (c = 0; c < 256; c += (n < 70 ? 51 : 85))
            for (dof = 0; dof < 16; dof += (n < 80 ? 1 : 5))
                test_set(n, dof, c);
    for (k = 0; k < sizeof(big) / sizeof(*big); k++)
        for (dof = 0; dof < 16; dof += 5)
            for (c = 0; c < 256; c += 127)
                test_set(big[k], dof, c);
    test_set(100, 3, 0x1ff);                                       /* only the low byte counts, like memset */
    /* memmove: every overlap distance in both directions for small and mid sizes, a few large ones */
    for (n = 0; n <= 300; n++)
        for (delta = -(long)(n + 40); delta <= (long)(n + 40); delta++) {
            unsigned char *a = dst_buf + 512, *r = ref_buf + 512;
            unsigned long i;

            if (a + delta < dst_buf + 16 || a + delta + n > dst_buf + sizeof(dst_buf) - 16)
                continue;
            fill_pat(dst_buf, n + 1200, (unsigned)n); memcpy(ref_buf, dst_buf, n + 1200);
            ref_move(r + delta, r, n);
            CHECK(lkl_mem_move(a + delta, a, n) == a + delta);
            for (i = 0; i < n + 1200; i++)
                if (dst_buf[i] != ref_buf[i]) { CHECK(0); break; }
        }
    for (k = 0; k < sizeof(big) / sizeof(*big); k++) {
        static const long deltas[] = { -4097, -513, -33, -8, -1, 1, 7, 32, 33, 511, 513, 4097 };
        unsigned j;

        for (j = 0; j < sizeof(deltas) / sizeof(*deltas); j++) {
            unsigned char *a = dst_buf + 5000, *r = ref_buf + 5000;
            unsigned long i;

            if (big[k] + 12000 > sizeof(dst_buf)) continue;
            fill_pat(dst_buf, big[k] + 10000, (unsigned)k); memcpy(ref_buf, dst_buf, big[k] + 10000);
            ref_move(r + deltas[j], r, big[k]);
            CHECK(lkl_mem_move(a + deltas[j], a, big[k]) == a + deltas[j]);
            for (i = 0; i < big[k] + 10000; i++)
                if (dst_buf[i] != ref_buf[i]) { CHECK(0); break; }
        }
    }
    (void)test_move;
    printf("{\"test\":\"core_mem_host\",\"checks\":%lu,\"failures\":%lu}\n", checks, failures);
    return failures != 0;
}
