/*
 * core_wine_patch_host.c - kernel/arch/lkl/kernel/wine_patch.h (compiled as is) against an assembler oracle: the Wine 11.0 sequences below are assembled by
 * the host assembler from their source text (dlls/ntdll/unix/signal_x86_64.c:3176-3180, :1805-1809; dlls/wow64cpu/cpu.c:208-214), never written as bytes,
 * and the matchers must accept exactly them: every single-byte change of a template byte is refused (the FS disp32 only where it leaves the TEB data
 * range or alignment), and the CS replacement must be byte-identical to the assembled `mov $sel,%edx; xchg %ax,%ax`.  Mutants of the header:
 * tests/core_wine_patch_mutation.py.
 */
#include <stdio.h>
#include <string.h>
#include "wine_patch.h"

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 40) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

extern const unsigned char fs_dx[], fs_dx_end[], fs_ax[], fs_ax_end[], fs_other[], fs_other_end[];
extern const unsigned char cs_tail[], cs_tail_end[], cs_tail_rex_b[], cs_tail_rex_b_end[];
extern const unsigned char repl_fff[], repl_1fff[], repl_7[];
__asm__(
".section .rodata\n"
"fs_dx:\n movw 0x338(%r13),%dx\n testw %dx,%dx\n jz 1f\n movw %dx,%fs\n1:\nfs_dx_end:\n"
"fs_ax:\n movw 0x338(%r13),%ax\n testw %ax,%ax\n jz 1f\n movw %ax,%fs\n1:\nfs_ax_end:\n"
"fs_other:\n movw 0x7d4(%r13),%dx\n testw %dx,%dx\n jz 1f\n movw %dx,%fs\n1:\nfs_other_end:\n"
"cs_tail:\n movl 0xb8(%r13),%edx\n movl %edx,(%rsp)\n movl 0xbc(%r13),%edx\n movl %edx,4(%rsp)\n movl 0xc4(%r13),%r14d\n xchgq %r14,%rsp\n ljmp *(%r14)\ncs_tail_end:\n"
"cs_tail_rex_b:\n movl 0xb8(%r13),%edx\n movl %edx,(%rsp)\n movl 0xbc(%r13),%edx\n movl %edx,4(%rsp)\n movl 0xc4(%r13),%r14d\n .byte 0x49,0x87,0xe6\n ljmp *(%r14)\ncs_tail_rex_b_end:\n"
"repl_fff:\n movl $0xfff,%edx\n xchg %ax,%ax\n"
"repl_1fff:\n movl $0x1fff,%edx\n xchg %ax,%ax\n"
"repl_7:\n movl $0x7,%edx\n xchg %ax,%ax\n"
".text\n");

/* The assembler emits `xchgq %r14,%rsp` as one of its two encodings; the 49 87 e6 one is the other (same instruction, operands swapped in ModRM). */
static void t_cs(void)
{
    unsigned char b[64];
    size_t n = (size_t)(cs_tail_end - cs_tail), i;

    CHECK(n == LKL_WP_CS_BEFORE + LKL_WP_CS_INSN);
    CHECK((size_t)(cs_tail_rex_b_end - cs_tail_rex_b) == n);
    CHECK(lkl_wp_match_cs(cs_tail));
    CHECK(lkl_wp_match_cs(cs_tail_rex_b));
    CHECK(!memcmp(cs_tail + LKL_WP_CS_BEFORE - LKL_WP_CS_LOAD_OFF, lkl_wp_cs_original(), LKL_WP_CS_LOAD_LEN));
    for (i = 0; i < n; i++) {
        for (unsigned v = 0; v < 256; v++) {                      /* a lone byte change never makes the other xchg encoding either */
            memcpy(b, cs_tail, n);
            if (v == b[i]) continue;
            b[i] = (unsigned char)v;
            CHECK(!lkl_wp_match_cs(b));
        }
    }
}

static void t_cs_replacement(void)
{
    unsigned char out[LKL_WP_CS_LOAD_LEN];

    lkl_wp_cs_replacement(0xfff, out);
    CHECK(!memcmp(out, repl_fff, sizeof(out)));
    lkl_wp_cs_replacement(0x1fff, out);
    CHECK(!memcmp(out, repl_1fff, sizeof(out)));
    lkl_wp_cs_replacement(7, out);
    CHECK(!memcmp(out, repl_7, sizeof(out)));
    for (unsigned n = 4; n <= 8192; n++) {                         /* every alias selector of every table size: (N-1) << 3 | 7 fits the imm16 */
        unsigned sel = ((n - 1) << 3) | 7u;
        lkl_wp_cs_replacement(sel, out);
        CHECK(out[0] == 0xba && (unsigned)(out[1] | out[2] << 8 | out[3] << 16 | out[4] << 24) == sel && out[5] == 0x66 && out[6] == 0x90);
    }
}

static void t_fs_one(const unsigned char *seq, size_t n)
{
    unsigned char b[32];

    CHECK(n == LKL_WP_FS_BEFORE + LKL_WP_FS_INSN);
    CHECK(lkl_wp_match_fs(seq) == 0x338);
    for (size_t i = 0; i < n; i++) {
        for (unsigned v = 0; v < 256; v++) {
            long d;

            memcpy(b, seq, n);
            if (v == b[i]) continue;
            b[i] = (unsigned char)v;
            d = lkl_wp_match_fs(b);
            if (i >= 4 && i < 8) {                                  /* disp32: accepted only inside GdiTebBatch and 4-aligned */
                unsigned long want = (unsigned long)b[4] | (unsigned long)b[5] << 8 | (unsigned long)b[6] << 16 | (unsigned long)b[7] << 24;
                long expect = want >= LKL_WP_TEB_DATA_LO && want < LKL_WP_TEB_DATA_HI && !(want & 3u) ? (long)want : -1;
                CHECK(d == expect);
            } else {
                CHECK(d == -1);                                     /* includes the register bytes: one alone never turns dx into ax */
            }
        }
    }
}

static void t_fs(void)
{
    unsigned char b[32];

    t_fs_one(fs_dx, (size_t)(fs_dx_end - fs_dx));
    t_fs_one(fs_ax, (size_t)(fs_ax_end - fs_ax));
    CHECK(lkl_wp_match_fs(fs_other) == 0x7d4);                      /* the last DWORD of GdiTebBatch */
    /* mixed registers (load %dx, test %ax): refused */
    memcpy(b, fs_dx, LKL_WP_FS_BEFORE + LKL_WP_FS_INSN);
    b[10] = 0xc0;
    CHECK(lkl_wp_match_fs(b) == -1);
    memcpy(b, fs_dx, LKL_WP_FS_BEFORE + LKL_WP_FS_INSN);
    b[14] = 0xe0;
    CHECK(lkl_wp_match_fs(b) == -1);
    /* the range edges */
    for (unsigned long d = 0; d < 0x1000; d++) {
        memcpy(b, fs_dx, LKL_WP_FS_BEFORE + LKL_WP_FS_INSN);
        b[4] = (unsigned char)d; b[5] = (unsigned char)(d >> 8); b[6] = 0; b[7] = 0;
        CHECK(lkl_wp_match_fs(b) == (d >= 0x2f0 && d < 0x7d8 && !(d & 3) ? (long)d : -1));
    }
    memcpy(b, fs_dx, LKL_WP_FS_BEFORE + LKL_WP_FS_INSN);
    b[7] = 0x80;                                                    /* negative disp32 */
    CHECK(lkl_wp_match_fs(b) == -1);
}

int main(void)
{
    t_cs();
    t_cs_replacement();
    t_fs();
    printf("{\"test\":\"core_wine_patch_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
