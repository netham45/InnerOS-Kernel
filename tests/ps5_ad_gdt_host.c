/*
 * ps5_ad_gdt_host.c - host test of core/target/ps5/ps5_ad_gdt.c (package gdt): the adapters over a model of Sony's update_gdt_fsbase / update_gdt_gsbase
 * (0x4b8cf0 / 0x4b8c80: if (td == curthread) { pcb_flags |= FULL_IRET; critical_enter; patch the base bits of the per-CPU GDT descriptor; critical_exit }),
 * the bind (text + raw offsets), and the install gate (prologue bytes).  Driven by tests/ps5_ad_gdt_host.py (mutation).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "ps5_ad_gdt.h"
#include "ps5_fw.h"
#include "ps5_fw_golden.h"
#include "lkl_kimports.h"

void lkl_printf(const char *fmt, ...) { (void)fmt; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the model of the Sony entries ----------------------------------------------------------------------------------------------------- */
static char cur_td_obj[0x800], other_td_obj[0x800];
static void *curthread = cur_td_obj;
static ps5_u64 gdt[8];                  /* the current CPU's GDT: [2] = GUFS32, [3] = GUGS32 */
static int crit_depth, crit_max, crit_balance_errors;
#define PCB_FLAGS 0x100
#define TD_PCB    0x3f8
static char pcbs[2][0x400];

static ps5_u32 *pcb_flags_of(void *td) { char *pcb = *(char **)((char *)td + TD_PCB); return (ps5_u32 *)(pcb + PCB_FLAGS); }

static void sony_update(ps5_u64 *desc, void *td, ps5_u32 base)
{
    ps5_u64 rdx, rbx, rcx;

    if (td != curthread)
        return;
    *pcb_flags_of(td) |= 1u;
    crit_depth++; if (crit_depth > crit_max) crit_max = crit_depth;
    rdx = 0x00ffff000000ffffull & *desc;            /* 0x4b8cb3-0x4b8cbd */
    rcx = base & 0xffffffu;                         /* 0x4b8cc0, 0x4b8cc5 */
    rbx = (ps5_u64)(base >> 24) << 0x38;            /* 0x4b8cc2, 0x4b8ccb */
    rcx <<= 0x10;                                   /* 0x4b8ccf */
    *desc = rbx | (rdx | rcx);                      /* 0x4b8cd3-0x4b8cd9 */
    if (crit_depth <= 0) crit_balance_errors++;
    crit_depth--;
}
static void sony_fs(void *td, ps5_u32 base) { sony_update(&gdt[2], td, base); }
static void sony_gs(void *td, ps5_u32 base) { sony_update(&gdt[3], td, base); }

static ps5_u64 expect_desc(ps5_u64 old, ps5_u32 base)
{
    return (old & 0x00ffff000000ffffull) | ((ps5_u64)(base & 0xffffffu) << 16) | ((ps5_u64)(base >> 24) << 56);
}

int main(void)
{
    struct ps5_gdt_raw model = { sony_fs, sony_gs };
    struct ps5_gdt_stats st;
    if (ps5_fw_bind_golden() != 0) return 2;
    ps5_u64 rng = 0x1234567887654321ull;

    *(char **)(cur_td_obj + TD_PCB) = pcbs[0];
    *(char **)(other_td_obj + TD_PCB) = pcbs[1];
    ps5_ad_gdt_bind_raw(&model);

    gdt[2] = 0x00cff3000000ffffull | (0x7full << 40); gdt[3] = 0x00c0f3123456ffffull;
    for (int i = 0; i < 2000; i++) {
        ps5_u32 base;
        ps5_u64 old2 = gdt[2], old3 = gdt[3];

        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        base = (ps5_u32)rng;
        *pcb_flags_of(curthread) = 0;
        ps5_ki_update_gdt_fsbase(curthread, base);
        CHECK(gdt[2] == expect_desc(old2, base), "fs desc %#llx want %#llx (base %#x)", (unsigned long long)gdt[2], (unsigned long long)expect_desc(old2, base), base);
        CHECK(gdt[3] == old3, "gs descriptor touched by the fs call");
        CHECK(*pcb_flags_of(curthread) & 1, "PCB_FULL_IRET not set by the fs call");
        old2 = gdt[2];
        *pcb_flags_of(curthread) = 0;
        ps5_ki_update_gdt_gsbase(curthread, (ps5_u32)(rng >> 32));
        CHECK(gdt[3] == expect_desc(old3, (ps5_u32)(rng >> 32)), "gs desc %#llx", (unsigned long long)gdt[3]);
        CHECK(gdt[2] == old2, "fs descriptor touched by the gs call");
        CHECK(*pcb_flags_of(curthread) & 1, "PCB_FULL_IRET not set by the gs call");
    }
    CHECK(crit_depth == 0 && crit_balance_errors == 0 && crit_max == 1, "critical section depth %d max %d errors %d", crit_depth, crit_max, crit_balance_errors);

    /* another thread: nothing happens (FreeBSD semantics, the raw entry's own check) */
    {
        ps5_u64 g2 = gdt[2], g3 = gdt[3];

        *pcb_flags_of(other_td_obj) = 0;
        ps5_ki_update_gdt_fsbase(other_td_obj, 0xdeadbeef);
        ps5_ki_update_gdt_gsbase(other_td_obj, 0xcafebabe);
        CHECK(gdt[2] == g2 && gdt[3] == g3, "a non-current thread changed the GDT");
        CHECK(*pcb_flags_of(other_td_obj) == 0, "a non-current thread got PCB_FULL_IRET");
    }
    /* NULL thread: refused, nothing called */
    {
        ps5_u64 g2 = gdt[2], g3 = gdt[3];

        ps5_ad_gdt_stats(&st);
        ps5_u32 before = st.refused, fs0 = st.fs_calls, gs0 = st.gs_calls;
        ps5_ki_update_gdt_fsbase(0, 0x1000);
        ps5_ki_update_gdt_gsbase(0, 0x2000);
        ps5_ad_gdt_stats(&st);
        CHECK(st.refused == before + 2, "refused %u", st.refused);
        CHECK(st.fs_calls == fs0 && st.gs_calls == gs0, "a refused call reached the raw entry");
        CHECK(gdt[2] == g2 && gdt[3] == g3, "a NULL thread changed the GDT");
    }

    /* bind: text + raw offsets; install: prologue gate */
    {
        enum { TEXT_SIZE = 0x4c0000 };
#if PS5_GDT_VERIFY_PROLOGUE
        ps5_u32 pro_len;
        const ps5_u8 *pro = ps5_fw_bytes(PS5_FW_PS5_BYTES_GDT_PROLOGUE_BYTES, &pro_len);
#endif
#if PS5_GDT_VERIFY_PROLOGUE
        ps5_u8 *text = calloc(1, TEXT_SIZE);
#else   /* production build: the install must not touch the text at all (a conservative choice, not an XO requirement): the text is PROT_NONE here, any read faults */
        ps5_u8 *text = mmap(NULL, TEXT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
        struct ps5_bases b;
        struct lkl_kimports imp;
        const struct ps5_gdt_raw *rg;

        CHECK(text != NULL && text != MAP_FAILED, "alloc");
        b.text = (ps5_u64)(unsigned long)text; b.data = b.text;
        ps5_ad_gdt_bind(&b);
        rg = ps5_ad_gdt_raw_get();
        CHECK((ps5_u64)(unsigned long)rg->update_fsbase == ps5_fw_text(PS5_FW_PS5_FUNC_GDT_UPDATE_FSBASE, &b), "fsbase raw %p", (void *)rg->update_fsbase);
        CHECK((ps5_u64)(unsigned long)rg->update_gsbase == ps5_fw_text(PS5_FW_PS5_FUNC_GDT_UPDATE_GSBASE, &b), "gsbase raw %p", (void *)rg->update_gsbase);

#if !PS5_GDT_VERIFY_PROLOGUE
        memset(&imp, 0, sizeof(imp));
        ps5_ad_gdt_install(&imp);
        CHECK(imp.update_gdt_fsbase == (void *)ps5_ki_update_gdt_fsbase && imp.update_gdt_gsbase == (void *)ps5_ki_update_gdt_gsbase, "production install must be unconditional");
        ps5_ad_gdt_stats(&st);
        CHECK(st.prologue_mismatch == 0, "mismatch bits %u", st.prologue_mismatch);
        munmap(text, TEXT_SIZE);
    }
    printf("ps5_ad_gdt_host: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
#else
        memset(&imp, 0, sizeof(imp));
        ps5_ad_gdt_install(&imp);
        CHECK(imp.update_gdt_fsbase == NULL && imp.update_gdt_gsbase == NULL, "installed over a blank text");
        ps5_ad_gdt_stats(&st);
        CHECK(st.prologue_mismatch == 3, "mismatch bits %u", st.prologue_mismatch);

        memcpy(text + ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_FSBASE), pro, pro_len);
        memset(&imp, 0, sizeof(imp));
        ps5_ad_gdt_install(&imp);
        CHECK(imp.update_gdt_fsbase == (void *)ps5_ki_update_gdt_fsbase, "fs adapter not installed");
        CHECK(imp.update_gdt_gsbase == NULL, "gs adapter installed without its prologue");
        ps5_ad_gdt_stats(&st);
        CHECK(st.prologue_mismatch == 2, "mismatch bits %u", st.prologue_mismatch);

        memcpy(text + ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_GSBASE), pro, pro_len);
        memset(&imp, 0, sizeof(imp));
        ps5_ad_gdt_install(&imp);
        CHECK(imp.update_gdt_fsbase == (void *)ps5_ki_update_gdt_fsbase && imp.update_gdt_gsbase == (void *)ps5_ki_update_gdt_gsbase, "both adapters expected");
        ps5_ad_gdt_stats(&st);
        CHECK(st.prologue_mismatch == 0, "mismatch bits %u", st.prologue_mismatch);

        /* every prologue byte matters: flip each, the slot must stay NULL */
        for (unsigned k = 0; k < pro_len; k++) {
            text[ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_FSBASE) + k] ^= 0x10;
            memset(&imp, 0, sizeof(imp));
            ps5_ad_gdt_install(&imp);
            CHECK(imp.update_gdt_fsbase == NULL, "fs prologue byte %u not checked", k);
            text[ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_FSBASE) + k] ^= 0x10;
            text[ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_GSBASE) + k] ^= 0x10;
            memset(&imp, 0, sizeof(imp));
            ps5_ad_gdt_install(&imp);
            CHECK(imp.update_gdt_gsbase == NULL, "gs prologue byte %u not checked", k);
            text[ps5_fw(PS5_FW_PS5_FUNC_GDT_UPDATE_GSBASE) + k] ^= 0x10;
        }
        free(text);
    }
    printf("ps5_ad_gdt_host: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
#endif
}
