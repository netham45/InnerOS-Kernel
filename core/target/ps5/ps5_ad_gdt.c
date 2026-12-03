/*
 * ps5_ad_gdt.c - see ps5_ad_gdt.h and docs/ps5_ad/gdt.md.  Position independent, no libc, no kernel call except through `struct ps5_gdt_raw`.
 * Never sleeps (Sony's entries only enter a critical section); no stack beyond the call.
 */
#include "ps5_ad_gdt.h"
#include "ps5_fw.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;

static struct ps5_gdt_raw raw;
static struct ps5_gdt_stats stats;

void ps5_ad_gdt_bind(const struct ps5_bases *b)
{
    raw.update_fsbase = (void (*)(void *, ps5_u32))ps5_fw_text(PS5_FW_PS5_FUNC_GDT_UPDATE_FSBASE, b);
    raw.update_gsbase = (void (*)(void *, ps5_u32))ps5_fw_text(PS5_FW_PS5_FUNC_GDT_UPDATE_GSBASE, b);
}

void ps5_ad_gdt_bind_raw(const struct ps5_gdt_raw *r)
{
    raw = *r;
}

const struct ps5_gdt_raw *ps5_ad_gdt_raw_get(void)
{
    return &raw;
}

void ps5_ad_gdt_stats(struct ps5_gdt_stats *out)
{
    PS5_STATS_READ(out, stats);
}

/* td == curthread is Sony's own condition (a different thread: no effect, as in FreeBSD); a NULL thread is refused here so the raw entry never compares gs:0 with it. */
void ps5_ki_update_gdt_fsbase(void *td, ps5_u32 base)
{
    if (td == 0) {
        PS5_STAT_INC(stats.refused);
        return;
    }
    PS5_STAT_INC(stats.fs_calls);
    raw.update_fsbase(td, base);
}

void ps5_ki_update_gdt_gsbase(void *td, ps5_u32 base)
{
    if (td == 0) {
        PS5_STAT_INC(stats.refused);
        return;
    }
    PS5_STAT_INC(stats.gs_calls);
    raw.update_gsbase(td, base);
}

#if PS5_GDT_VERIFY_PROLOGUE
static int prologue_ok(const void *fn)
{
    ps5_u32 len, i;
    const ps5_u8 *want = ps5_fw_bytes(PS5_FW_PS5_BYTES_GDT_PROLOGUE_BYTES, &len);
    const ps5_u8 *p = (const ps5_u8 *)fn;

    for (i = 0; i < len; i++)
        if (p[i] != want[i])
            return 0;
    return 1;
}

void ps5_ad_gdt_install(struct lkl_kimports *imp)
{
    PS5_STAT_SET(stats.prologue_mismatch, 0);
    if (prologue_ok((const void *)raw.update_fsbase))
        *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_fsbase;
    else
        PS5_STAT_OR(stats.prologue_mismatch, 1u);
    if (prologue_ok((const void *)raw.update_gsbase))
        *(ps5_u64a *)&imp->update_gdt_gsbase = (ps5_u64)ps5_ki_update_gdt_gsbase;
    else
        PS5_STAT_OR(stats.prologue_mismatch, 2u);
}
#else
/* Production: Sony text is not read here by choice: a conservative decision, NOT a known requirement (kernel text can be read: ps5/KNOWN_FACTS.md 58; the g0 crash is unexplained, docs/PS5_FIRST_CORE_RUN.md 'g0 re-examined'); the loader already validated the firmware identity. */
void ps5_ad_gdt_install(struct lkl_kimports *imp)
{
    PS5_STAT_SET(stats.prologue_mismatch, 0);
    *(ps5_u64a *)&imp->update_gdt_fsbase = (ps5_u64)ps5_ki_update_gdt_fsbase;
    *(ps5_u64a *)&imp->update_gdt_gsbase = (ps5_u64)ps5_ki_update_gdt_gsbase;
}
#endif
