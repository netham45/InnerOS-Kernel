/*
 * core_vec_ldt_host.c - kernel/arch/lkl/kernel/ldt_desc.h (compiled as is) against an independent bitfield reference of arch/x86's fill_ldt()/LDT_empty()/
 * write_ldt() checks: random user_desc values must give the same 8-byte descriptor, the same clear/refuse decisions, and the usable/selector
 * classifiers must match a table.  Mutants of the header: tests/core_vec_ldt_mutation.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ldt_desc.h"

unsigned int lkl_ldt_entries = LKL_LDT_DEFAULT_ENTRIES;      /* the runtime table size (ldt.c): the tests set it */
static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 40) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* arch/x86/include/asm/desc_defs.h desc_struct, little-endian bitfield order */
struct ref_desc {
    uint16_t limit0, base0;
    unsigned base1 : 8, type : 4, s : 1, dpl : 2, p : 1;
    unsigned limit1 : 4, avl : 1, l : 1, d : 1, g : 1, base2 : 8;
} __attribute__((packed));
_Static_assert(sizeof(struct ref_desc) == 8, "ref");

struct ref_ud {                 /* uapi/asm/ldt.h user_desc */
    unsigned entry_number, base_addr, limit;
    unsigned seg_32bit : 1, contents : 2, read_exec_only : 1, limit_in_pages : 1, seg_not_present : 1, useable : 1, lm : 1;
};

static void ref_fill(struct ref_desc *desc, const struct ref_ud *info)
{
    desc->limit0 = info->limit & 0x0ffff;
    desc->base0 = (info->base_addr & 0x0000ffff);
    desc->base1 = (info->base_addr & 0x00ff0000) >> 16;
    desc->type = (info->read_exec_only ^ 1) << 1;
    desc->type |= info->contents << 2;
    desc->type |= 1;
    desc->s = 1;
    desc->dpl = 0x3;
    desc->p = info->seg_not_present ^ 1;
    desc->limit1 = (info->limit & 0xf0000) >> 16;
    desc->avl = info->useable;
    desc->d = info->seg_32bit;
    desc->g = info->limit_in_pages;
    desc->base2 = (info->base_addr & 0xff000000) >> 24;
    desc->l = 0;
}

static int ref_empty(const struct ref_ud *i)
{
    return i->base_addr == 0 && i->limit == 0 && i->contents == 0 && i->read_exec_only == 1 && i->seg_32bit == 0 && i->limit_in_pages == 0 &&
           i->seg_not_present == 1 && i->useable == 0;
}

static uint64_t rng = 0x243f6a8885a308d3ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void test_fill(void)
{
    long n;

    for (n = 0; n < 2000000; n++) {
        struct ref_ud r;
        struct lkl_user_desc u;
        struct ref_desc rd;
        uint64_t d;
        int oldmode = (int)(rnd() & 1), ref_clear, ref_refuse = 0;
        uint64_t x = rnd();

        memset(&r, 0, sizeof(r));
        r.entry_number = (unsigned)(rnd() % 1100);
        r.base_addr = (n & 3) == 0 ? 0 : (unsigned)rnd();
        r.limit = (n & 3) == 1 ? 0 : (unsigned)rnd();
        r.seg_32bit = x & 1; r.contents = (x >> 1) & 3; r.read_exec_only = (x >> 3) & 1; r.limit_in_pages = (x >> 4) & 1;
        r.seg_not_present = (x >> 5) & 1; r.useable = (x >> 6) & 1; r.lm = (x >> 7) & 1;
        if ((n & 7) == 5) { r.base_addr = 0; r.limit = 0; r.seg_32bit = 0; r.contents = 0; r.read_exec_only = 1; r.limit_in_pages = 0; r.seg_not_present = 1; r.useable = 0; }
        u.entry_number = r.entry_number; u.base_addr = r.base_addr; u.limit = r.limit;
        u.flags = r.seg_32bit | r.contents << 1 | r.read_exec_only << 3 | r.limit_in_pages << 4 | r.seg_not_present << 5 | r.useable << 6 | r.lm << 7;

        /* write_ldt(): the order of checks of arch/x86/kernel/ldt.c */
        if (r.entry_number >= lkl_ldt_entries - 1) ref_refuse = 1;                    /* LDT_ENTRIES is 8192 on x86; here everything below the core's 32-bit code entry (the last of FreeBSD's table): documented */
        if (!ref_refuse && r.contents == 3 && (oldmode || r.seg_not_present == 0)) ref_refuse = 1;
        ref_clear = (oldmode && !r.base_addr && !r.limit) || ref_empty(&r);
        if (!ref_refuse && !ref_clear && !r.seg_32bit) ref_refuse = 1;                /* x86 allows 16-bit segments: refused here, documented */
        CHECK((lkl_ldt_user_desc_check(&u, oldmode) != 0) == ref_refuse);
        if (ref_refuse)
            continue;
        d = lkl_ldt_fill(&u, oldmode);
        if (ref_clear) {
            CHECK(d == 0);
            continue;
        }
        ref_fill(&rd, &r);
        if (oldmode)
            rd.avl = 0;
        CHECK(memcmp(&d, &rd, 8) == 0);
        CHECK(lkl_ldt_desc_base(d) == r.base_addr);
        CHECK(lkl_ldt_desc_dpl(d) == 3 && lkl_ldt_desc_is_mem(d) && !lkl_ldt_desc_long(d));
        CHECK(lkl_ldt_desc_present(d) == !r.seg_not_present);
        CHECK(lkl_ldt_native(d) == (r.seg_not_present ? 0ull : d));
    }
}

static void test_classify(void)
{
    struct lkl_user_desc code = { 16, 0, 0xfffff, LKL_UD_SEG32 | (2u << 1) | LKL_UD_PAGES };           /* flat 32-bit code, exec+read */
    struct lkl_user_desc data = { 17, 0, 0xfffff, LKL_UD_SEG32 | LKL_UD_PAGES };                       /* flat data rw */
    struct lkl_user_desc rodata = { 18, 0x1000, 0xfff, LKL_UD_SEG32 | (1u << 3) };                     /* read-only data */
    struct lkl_user_desc xonly = { 19, 0, 0xfffff, LKL_UD_SEG32 | (2u << 1) | (1u << 3) | LKL_UD_PAGES };   /* exec-only code */
    unsigned long long c = lkl_ldt_fill(&code, 0), d = lkl_ldt_fill(&data, 0), ro = lkl_ldt_fill(&rodata, 0), xo = lkl_ldt_fill(&xonly, 0);

    CHECK(lkl_ldt_desc_usable(c, LKL_SEG_CS) && !lkl_ldt_desc_usable(d, LKL_SEG_CS) && !lkl_ldt_desc_usable(ro, LKL_SEG_CS));
    CHECK(lkl_ldt_desc_usable(xo, LKL_SEG_CS) && !lkl_ldt_desc_usable(xo, LKL_SEG_DATA));             /* exec-only code is not loadable into ds/es/fs/gs */
    CHECK(lkl_ldt_desc_usable(d, LKL_SEG_SS) && !lkl_ldt_desc_usable(c, LKL_SEG_SS) && !lkl_ldt_desc_usable(ro, LKL_SEG_SS));
    CHECK(lkl_ldt_desc_usable(d, LKL_SEG_DATA) && lkl_ldt_desc_usable(ro, LKL_SEG_DATA) && lkl_ldt_desc_usable(c, LKL_SEG_DATA));
    CHECK(!lkl_ldt_desc_usable(0, LKL_SEG_DATA));                                                      /* null */
    CHECK(!lkl_ldt_desc_usable(d & ~(1ull << 47), LKL_SEG_DATA));                                       /* not present */
    CHECK(!lkl_ldt_desc_usable((d & ~(3ull << 45)) | (0ull << 45), LKL_SEG_DATA));                      /* DPL 0 */
    CHECK(!lkl_ldt_desc_usable((d & ~(3ull << 45)) | (2ull << 45), LKL_SEG_DATA));                      /* DPL 2 */
    CHECK(!lkl_ldt_desc_usable(d & ~(1ull << 44), LKL_SEG_DATA));                                       /* system descriptor */
    CHECK(!lkl_ldt_desc_usable(c | (1ull << 53), LKL_SEG_CS));                                          /* long-mode code: never from the LDT */
    /* selectors */
    CHECK(lkl_sel_is_ldt(7) && lkl_sel_is_ldt(0x87) && lkl_sel_is_ldt(511 * 8 + 7) && !lkl_sel_is_ldt(512 * 8 + 7));
    CHECK(!lkl_sel_is_ldt(0) && !lkl_sel_is_ldt(3) && !lkl_sel_is_ldt(0x23) && !lkl_sel_is_ldt(0x2b) && !lkl_sel_is_ldt(0x43) && !lkl_sel_is_ldt(0x63));
    CHECK(!lkl_sel_is_ldt(4) && !lkl_sel_is_ldt(5) && !lkl_sel_is_ldt(6) && !lkl_sel_is_ldt(0x10087));  /* RPL < 3, 32-bit junk */
    CHECK(lkl_sel_ldt_index(0x87) == 16 && lkl_ldt_sel_of(16) == 0x87 && lkl_ldt_sel_of(0) == 7);
    /* the selectors CoreSkeleton's P1 got from FreeBSD for slots 16/17/18 */
    CHECK(lkl_ldt_sel_of(16) == 0x87 && lkl_ldt_sel_of(17) == 0x8f && lkl_ldt_sel_of(18) == 0x97);
}

static void test_edges(void)
{
    struct lkl_user_desc u;

    memset(&u, 0, sizeof(u));
    u.entry_number = 63; u.flags = LKL_UD_SEG32;
    CHECK(lkl_ldt_user_desc_check(&u, 0) == 0);
    u.entry_number = 64;
    CHECK(lkl_ldt_user_desc_check(&u, 0) == 0);                                  /* the guest's range is the whole table below the core's code entry */
    u.entry_number = 510;
    CHECK(lkl_ldt_user_desc_check(&u, 0) == 0);
    u.entry_number = 511;
    CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    u.entry_number = 512;
    CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    u.entry_number = 0xffffffffu;
    CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    u.entry_number = 3; u.flags = LKL_UD_SEG32 | (3u << 1);                      /* contents 3 present */
    CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    u.flags |= LKL_UD_NOTPRES;                                                   /* contents 3 + not present: the marker, allowed (func 0x11 only) */
    CHECK(lkl_ldt_user_desc_check(&u, 0) == 0 && lkl_ldt_user_desc_check(&u, 1) != 0);
    u.flags = 0;                                                                 /* 16-bit data: refused */
    u.limit = 5;
    CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    memset(&u, 0, sizeof(u));                                                    /* oldmode (func 1): base 0 and limit 0 clear whatever the kind */
    CHECK(lkl_ldt_user_desc_check(&u, 1) == 0 && lkl_ldt_fill(&u, 1) == 0 && lkl_ldt_user_desc_check(&u, 0) != 0);
    memset(&u, 0, sizeof(u));                                                    /* the empty encoding clears whatever the kind */
    u.flags = (1u << 3) | LKL_UD_NOTPRES;
    CHECK(lkl_ldt_user_desc_check(&u, 0) == 0 && lkl_ldt_fill(&u, 0) == 0);
    u.flags |= 1u << 7;                                                          /* lm ignored, as arch/x86 does for 32-bit callers */
    CHECK(lkl_ldt_user_desc_empty(&u));
}

static void test_tls_alias(void)
{
    struct lkl_user_desc u;
    int empty = -1;

    memset(&u, 0, sizeof(u));
    u.entry_number = 0xffffffffu; u.base_addr = 0x1000; u.limit = 0xffffffffu; u.flags = 0x41;       /* what Wine's alloc_fs_sel passes */
    CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 0);
    u.entry_number = 12; CHECK(lkl_tls_user_desc_check(&u, &empty) == 0);
    u.entry_number = 13; CHECK(lkl_tls_user_desc_check(&u, &empty) == 0);
    u.entry_number = 14; CHECK(lkl_tls_user_desc_check(&u, &empty) == 0);
    u.entry_number = 11; CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);
    u.entry_number = 15; CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);
    u.entry_number = 0; CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);
    u.entry_number = 12; u.flags = 0x40;                                                       /* 16-bit */
    CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);
    u.flags = 1u << 3 | LKL_UD_NOTPRES; u.base_addr = 0; u.limit = 0;                            /* LDT_empty: clears the slot */
    CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 1);
    u.entry_number = 0xffffffffu; u.flags = 0x41; u.base_addr = 4; u.limit = 4; u.flags |= 3u << 1;      /* contents 3 present */
    CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);
    /* arch/x86 tls_desc_okay(): present 32-bit data only, the empty and all-zero forms clear */
    memset(&u, 0, sizeof(u)); u.entry_number = 13;
    CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 1);                                /* the all-zero form */
    u.entry_number = 0xffffffffu; u.base_addr = 0x1000; u.limit = 0xfffff; u.flags = LKL_UD_SEG32 | LKL_UD_PAGES | LKL_UD_USEABLE;
    CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 0);
    u.flags = LKL_UD_SEG32 | (2u << 1); CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);          /* contents 2: code */
    u.flags = LKL_UD_SEG32 | (1u << 1); CHECK(lkl_tls_user_desc_check(&u, &empty) == 0);          /* contents 1: expand-down data */
    u.flags = LKL_UD_SEG32 | LKL_UD_NOTPRES; CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);     /* non-empty not-present */
    u.flags = LKL_UD_SEG32 | (1u << 3); CHECK(lkl_tls_user_desc_check(&u, &empty) == 0);          /* read-only data */
    u.flags = 0; CHECK(lkl_tls_user_desc_check(&u, &empty) != 0);                                 /* 16-bit */
    u.base_addr = 0; u.limit = 0; u.flags = LKL_UD_SEG32 | LKL_UD_PAGES;                         /* base 0 limit 0 with real flags: a descriptor, not a clear request */
    CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 0);
    u.flags = LKL_UD_SEG32; CHECK(lkl_tls_user_desc_check(&u, &empty) == 0 && empty == 0);
    /* the TLS selectors and the descriptor helpers */
    CHECK(lkl_tls_slot_of_sel(0x63) == 0 && lkl_tls_slot_of_sel(0x6b) == 1 && lkl_tls_slot_of_sel(0x73) == 2 && lkl_tls_slot_of_sel(0x7b) == -1 && lkl_tls_slot_of_sel(0x5b) == -1 &&
          lkl_tls_slot_of_sel(0x64) == -1 && lkl_tls_slot_of_sel(0x23) == -1 && lkl_tls_slot_of_sel(0) == -1 && lkl_tls_slot_of_sel(LKL_LINUX_SEL_TLS(2)) == 2);
    CHECK(LKL_NATIVE_UFSSEL == 0x13 && LKL_NATIVE_UGSSEL == 0x1b);
    {
        struct lkl_user_desc g, r;
        static const struct { unsigned base, limit, flags; int flat; } cases[] = {
            { 0xf7d00000u, 0xfffff, LKL_UD_SEG32 | LKL_UD_PAGES | LKL_UD_USEABLE, 1 },        /* glibc's TLS */
            { 0x7d404060u, 0xfffff, LKL_UD_SEG32 | LKL_UD_PAGES, 1 },
            { 0x1000, 0xfff, LKL_UD_SEG32 | LKL_UD_USEABLE, 0 },                              /* Wine's TEB: byte granular */
            { 0x1000, 0xffffe, LKL_UD_SEG32 | LKL_UD_PAGES, 0 },
            { 0x1000, 0xfffff, LKL_UD_SEG32 | LKL_UD_PAGES | LKL_UD_RO(~0u) * 8, 0 },        /* read-only */
            { 0x1000, 0xfffff, LKL_UD_SEG32 | LKL_UD_PAGES | (1u << 1), 0 },                  /* expand-down */
            { 0x1000, 0xfffff, LKL_UD_SEG32 | LKL_UD_USEABLE, 0 },                            /* limit 0xfffff but byte granular: 1 MiB, not flat */
            { 0x1000, 0xfffff, LKL_UD_PAGES, 0 },                                             /* 16-bit (D = 0): only fill() can build it, the check refuses it */
            { 0xdeadbeefu, 0x12345, LKL_UD_SEG32 | LKL_UD_PAGES | LKL_UD_USEABLE | (1u << 1), 0 },
        };
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            memset(&g, 0, sizeof(g)); g.entry_number = 12; g.base_addr = cases[i].base; g.limit = cases[i].limit; g.flags = cases[i].flags;
            CHECK((g.flags & LKL_UD_SEG32) ? lkl_tls_user_desc_check(&g, &empty) == 0 : lkl_tls_user_desc_check(&g, &empty) != 0);
            CHECK(lkl_tls_desc_flat(lkl_ldt_fill(&g, 0)) == cases[i].flat);
            memset(&r, 0xff, sizeof(r)); lkl_ldt_unfill(lkl_ldt_fill(&g, 0), &r);              /* fill_user_desc() inverts fill_ldt() (entry_number is the caller's) */
            CHECK(r.base_addr == g.base_addr && r.limit == g.limit && r.flags == g.flags);
        }
        memset(&r, 0xff, sizeof(r)); lkl_ldt_unfill(0, &r);                                  /* a cleared entry reads back as the empty form */
        CHECK(r.base_addr == 0 && r.limit == 0 && r.flags == ((1u << 3) | LKL_UD_NOTPRES));
        CHECK(!lkl_tls_desc_flat(0));
    }
    /* the core's alias area */
    CHECK(LKL_LDT_CS32_DESC == 0x00cffb000000ffffULL && lkl_ldt_desc_usable(LKL_LDT_CS32_DESC, LKL_SEG_CS));
    CHECK(LKL_LDT_ALIAS_CS32 == LKL_LDT_ENTRIES - 1 && LKL_LDT_USER_ENTRIES == LKL_LDT_ALIAS_CS32 && LKL_LDT_ALIAS_TLS_LAST + 1 == LKL_LDT_ALIAS_CS32);
    CHECK(LKL_LINUX_SEL_CS32 == 0x23 && LKL_LINUX_SEL_TLS0 == (LKL_TLS_ENTRY_MIN * 8 + 3) && !lkl_sel_is_ldt(LKL_LINUX_SEL_CS32) && !lkl_sel_is_ldt(LKL_LINUX_SEL_TLS0));
    CHECK(lkl_ldt_sel_of(LKL_LDT_ALIAS_CS32) == 511 * 8 + 7);
}

static void test_iret_flags(void)
{
    /* only CF PF AF ZF SF TF DF OF AC come from the frame; IOPL/NT/RF/VM/IF/VIF/VIP/ID stay; bit 1 is set */
    CHECK(lkl_iret_flags(0x202, 0x40dd5) == 0x40fd7);
    CHECK(lkl_iret_flags(0x202, 0) == 0x202);
    CHECK(lkl_iret_flags(0x202, ~0ULL) == (0x202 | 0x40dd5));
    CHECK(lkl_iret_flags(0x3202, 0x202) == 0x3202);                              /* the task's IOPL stays, IF stays */
    CHECK(lkl_iret_flags(0x202, 0x3000) == 0x202);                               /* a popped IOPL is ignored */
    CHECK(lkl_iret_flags(0x202, 0x4000) == 0x202);                               /* NT */
    CHECK(lkl_iret_flags(0x202, 0x10000) == 0x202);                              /* RF */
    CHECK(lkl_iret_flags(0x202, 0x20000) == 0x202);                              /* VM */
    CHECK(lkl_iret_flags(0x202, 0x200000) == 0x202);                             /* ID */
    CHECK(lkl_iret_flags(0x202, 0x100000) == 0x202 && lkl_iret_flags(0x202, 0x80000) == 0x202);   /* VIP, VIF */
    CHECK(lkl_iret_flags(0, 0) == 2);
    CHECK(lkl_iret_flags(0x40dd5, 0) == 2);                                      /* the arithmetic bits are replaced, not merged */
    for (unsigned b = 0; b < 32; b++) {
        unsigned long long m = 1ULL << b, r = lkl_iret_flags(0x202, m);
        CHECK(((r ^ 0x202) != 0) == ((m & 0x40dd5ULL) != 0 && !(0x202 & m)));
    }
}

/* The table size is the tunable the loader read: every constant of the layout follows it. */
static void test_runtime_limit(void)
{
    static const unsigned n_list[] = { 512, 1024, 2048, 8192, 130, 129, 128, 127, 64, 4 };
    unsigned saved = lkl_ldt_entries;
    struct lkl_user_desc u;

    CHECK(lkl_ldt_clamp(0) == 512 && lkl_ldt_clamp(1) == 4 && lkl_ldt_clamp(3) == 4 && lkl_ldt_clamp(4) == 4 && lkl_ldt_clamp(5) == 5);
    CHECK(lkl_ldt_clamp(512) == 512 && lkl_ldt_clamp(8192) == 8192 && lkl_ldt_clamp(8193) == 8192 && lkl_ldt_clamp(0xffffffffu) == 8192);
    for (unsigned k = 0; k < sizeof(n_list) / sizeof(n_list[0]); k++) {
        unsigned n = n_list[k], user, last, cs32;

        lkl_ldt_entries = n;
        user = LKL_LDT_USER_ENTRIES; last = LKL_LDT_ALIAS_TLS_LAST; cs32 = LKL_LDT_ALIAS_CS32;
        CHECK(user == n - 1 && cs32 == n - 1 && last == n - 2);                       /* guest entries 0..n-2 (the code alias is the last), aliases from n-2 downwards */
        CHECK(cs32 > last && last + 1 == user);                                       /* both ends share [0, n-1): guest | free | aliases */
        /* selectors */
        CHECK(lkl_sel_is_ldt(lkl_ldt_sel_of(n - 1)) && !lkl_sel_is_ldt(lkl_ldt_sel_of(n)) && lkl_sel_is_ldt(lkl_ldt_sel_of(0)));
        CHECK(lkl_ldt_sel_of(cs32) == cs32 * 8 + 7);
        /* modify_ldt writes stop at the user limit, whatever the table size */
        memset(&u, 0, sizeof(u)); u.flags = LKL_UD_SEG32;
        u.entry_number = user ? user - 1 : 0;
        CHECK(user == 0 || lkl_ldt_user_desc_check(&u, 0) == 0);
        u.entry_number = user;                       CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
        u.entry_number = n - 1;                      CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
        u.entry_number = n;                          CHECK(lkl_ldt_user_desc_check(&u, 0) != 0);
    }
    lkl_ldt_entries = 8192;
    CHECK(LKL_LDT_ALIAS_TLS_LAST + 1 == 8191 && LKL_LDT_ALIAS_CS32 == 8191 && LKL_LDT_USER_ENTRIES == 8191);
    lkl_ldt_entries = 512;
    CHECK(LKL_LDT_ALIAS_TLS_LAST + 1 == 511 && LKL_LDT_ALIAS_CS32 == 511 && LKL_LDT_USER_ENTRIES == 511);
    lkl_ldt_entries = saved;
}

int main(void)
{
    test_fill();
    test_classify();
    test_edges();
    test_tls_alias();
    test_iret_flags();
    test_runtime_limit();
    printf("{\"test\":\"core_vec_ldt_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail ? 1 : 0);
    return g_fail ? 1 : 0;
}
