/* Host test of the boot-time hardware report and the memory-type event formatter (core/target/ps5/ps5_hwdiag_fmt.c; the RDMSR reader ps5_hwdiag.c only runs on
 * the console).  Build with tests/ps5_hwdiag_host.py. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps5_hwdiag_fmt.c"

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ps5_hwdiag host failed: %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

/* The PAT value kernel_1060.bin programs at 0x8e2306 (movabs rax, 0x1050600070406): PA0 WB, PA1 WT, PA2 UC-, PA3 UC, PA4 WB, PA5 WP, PA6 WC, PA7 UC. */
#define SONY_PAT 0x0001050600070406ull

int main(void)
{
    static struct ps5_hwdiag d;
    char out[600];
    int n;
    unsigned line;

    /* PAT decoding: index 3 is what the DMAP of direct memory uses (entry 0x1000001fb = PWT | PCD, console g20) and it must read UC; the core's own PTEs
     * (no PWT/PCD/PAT) read WB. */
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 0), "WB"));
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 1), "WT"));
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 2), "UC-"));
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 3), "UC"));
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 5), "WP"));
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, 6), "WC"));
    CHECK(!strcmp(ps5_pat_type(0x0200ull, 1), "??"));
    CHECK(ps5_pte_pat_index(0x1000001fbull, 1) == 3);
    CHECK(ps5_pte_pat_index(0x1000001fbull & ~0x18ull, 1) == 0);
    CHECK(ps5_pte_pat_index(0x1000ull | 0x1000001fbull, 1) == 7);           /* PAT bit of a 1 GiB leaf is bit 12 */
    CHECK(ps5_pte_pat_index(0x80ull, 0) == 4);                              /* ... and bit 7 of a 4 KiB PTE */
    CHECK(!strcmp(ps5_pat_type(SONY_PAT, ps5_pte_pat_index(0x1000001fbull, 1)), "UC"));

    memset(&d, 0, sizeof(d));
    d.cpu = 5; d.pat = SONY_PAT; d.mtrrcap = 0x508; d.nvar = 8; d.mcg_cap = 0x117; d.nbanks = 23; d.mcg_status = 0;
    d.mtrr_var[0] = 0x6; d.mtrr_var[1] = 0xff80000800ull;           /* pair 0 in use (mask V = bit 11) */
    d.mtrr_var[2] = 0x1000006; d.mtrr_var[3] = 0x0;                 /* pair 1 unused: not printed */
    d.mtrr_fix[0] = 0x0606060606060606ull; d.mtrr_fix[10] = 0x1ull;
    d.bank[3].status = 0xfe20000000000151ull; d.bank[3].addr = 0x123456000ull; d.bank[3].misc = 0xd01a000000000000ull;
    d.bank[9].status = 0x8000000000000000ull;                       /* VAL only */
    d.bank[10].status = 0x7fffffffffffffffull;                      /* VAL clear: ignored */

    n = ps5_hwdiag_format(out, sizeof(out), &d, "init", 0);
    CHECK(n > 0 && n == (int)strlen(out));
    CHECK(strstr(out, "ps5: hwdiag init cpu=5 pat=1050600070406 pat_types=WB/WT/UC-/UC/WB/WP/WC/UC mtrrcap=508 mcg_cap=117 banks=23 mcg_status=0 valid=2"));
    printf("SUMMARY %s\n", out);
    n = ps5_hwdiag_format(out, sizeof(out), &d, "init", 1);
    CHECK(n > 0);
    CHECK(strstr(out, "ps5: mtrr init cpu=5 var=8 v0=6:ff80000800 fix=606060606060606,"));
    CHECK(!strstr(out, " v1="));
    CHECK(out[n - 1] == '1' && out[n] == 0);                         /* the last fixed register ends the line */
    printf("MTRR %s\n", out);
    n = ps5_hwdiag_format(out, sizeof(out), &d, "init", 2);
    CHECK(n > 0 && strstr(out, "ps5: mca init cpu=5 bank=3 status=fe20000000000151 addr=123456000 misc=d01a000000000000 flags=VAL,OVER,UC,EN,MISCV,ADDRV,PCC"));
    printf("BANK3 %s\n", out);
    n = ps5_hwdiag_format(out, sizeof(out), &d, "init", 3);
    CHECK(n > 0 && strstr(out, "bank=9 status=8000000000000000 addr=0 misc=0 flags=VAL"));
    CHECK(strstr(out, "OVER") == NULL);
    CHECK(ps5_hwdiag_format(out, sizeof(out), &d, "init", 4) == 0);   /* no third valid bank */
    CHECK(ps5_hwdiag_format(out, 16, &d, "init", 0) == 0);            /* a short buffer yields nothing, never an overrun */
    CHECK(ps5_hwdiag_format(out, sizeof(out), &d, NULL, 0) == 0);

    /* No error anywhere: one summary, one mtrr line, no bank lines. */
    memset(d.bank, 0, sizeof(d.bank));
    n = ps5_hwdiag_format(out, sizeof(out), &d, "init", 0);
    CHECK(n > 0 && strstr(out, "valid=0"));
    CHECK(ps5_hwdiag_format(out, sizeof(out), &d, "init", 2) == 0);

    /* The worst-case line lengths fit the 640-byte buffer ps5_hwdiag_report uses and the 1100-byte gasp carry. */
    memset(&d, 0xff, sizeof(d));
    d.cpu = 15; d.nbanks = 32; d.nvar = 8; d.mtrrcap = 0xffffffffffffffffull;
    for (line = 0; line < 2u + 32u; line++) {
        char big[640];

        n = ps5_hwdiag_format(big, sizeof(big), &d, "init", line);
        CHECK(n > 0 && n < (int)sizeof(big));
    }

    /* `pf core mt` event: the DMAP switch step as the frontend will see it. */
    n = ps5_mt_format(out, sizeof(out), 7, 123456789, 4, "dmap-switch", "stored", 0x200000000ull, 0xc0000000ull, 0x1000001fbull, 0x1000001e3ull, 1, SONY_PAT);
    CHECK(n > 0 && out[0] == '\n' && out[n - 1] == '\n' && n == (int)strlen(out));
    CHECK(strstr(out, "pf core mt k=7 tsc=123456789 cpu=4 op=dmap-switch step=stored pa=200000000 bytes=c0000000 old=1000001fb new=1000001e3 oldt=UC newt=WB"));
    printf("MT %s", out + 1);
    CHECK(ps5_mt_format(out, 100, 7, 1, 4, "a", "b", 0, 0, 0, 0, 1, SONY_PAT) == 0);
    puts("ps5_hwdiag host: OK");
    return 0;
}
