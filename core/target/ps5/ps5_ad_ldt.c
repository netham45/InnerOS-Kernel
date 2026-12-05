/*
 * ps5_ad_ldt.c - see ps5_ad_ldt.h and docs/ps5_ad/ldt.md.  Position independent, no libc, no kernel call except through `struct ps5_ldt_raw`.
 * May sleep (the allocator allocates with M_WAITOK; dt_lock is a sleep mutex): call from a thread context that may, as the import's contract says.
 */
#include "ps5_ad_ldt.h"
#include "ps5_fw.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;
typedef ps5_u32 __attribute__((may_alias)) ps5_u32a;

static struct ps5_ldt_raw raw;
static struct ps5_ldt_stats stats;

void ps5_ad_ldt_bind(const struct ps5_bases *b)
{
    raw.alloc = (void *(*)(void *, int))ps5_fw_text(PS5_FW_PS5_FUNC_LDT_ALLOC, b);
    raw.store = (int (*)(void *, int, int, const void *))ps5_fw_text(PS5_FW_PS5_FUNC_LDT_STORE, b);
    raw.mtx_lock = (void (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, b);
    raw.mtx_unlock = (void (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, b);
    raw.dt_lock = (void *)ps5_fw_text(PS5_FW_PS5_DATA_LDT_DT_LOCK, b);
    raw.max_ldt = (const volatile int *)ps5_fw_text(PS5_FW_PS5_DATA_LDT_MAX_LDT, b);
}

void ps5_ad_ldt_bind_raw(const struct ps5_ldt_raw *r)
{
    raw = *r;
}

const struct ps5_ldt_raw *ps5_ad_ldt_raw_get(void)
{
    return &raw;
}

void ps5_ad_ldt_stats(struct ps5_ldt_stats *out)
{
    PS5_STATS_READ(out, stats);
}

/* user_segment_descriptor: sd_type:5 = bits 40..44 (type + S), sd_dpl:2 = bits 45..46, sd_p = bit 47.  Same switch as amd64_set_ldt (sys_machdep.c):
 * 0 = system null; 1..15 = every other system type (EACCES); 16..31 = memory segments (28..31 = conforming code: must be present); then a PRESENT descriptor must be DPL 3. */
static int check(ps5_u64 d)
{
    unsigned type = (unsigned)(d >> 40) & 0x1f, dpl = (unsigned)(d >> 45) & 3, p = (unsigned)(d >> 47) & 1;

    if (type == 0)
        return 0;                                           /* amd64_set_ldt clears sd_p of a system-null entry BEFORE the DPL check */
    if (type < 16)
        return PS5_LDT_EACCES;
    if (type >= 28 && p == 0)
        return PS5_LDT_EACCES;
    if (p != 0 && dpl != 3)
        return PS5_LDT_EACCES;
    return 0;
}

int ps5_ki_ldt_set(void *td, ps5_u32 start, ps5_u32 num, const ps5_u64 *descs)
{
    ps5_u64 chunk[PS5_LDT_CHUNK];
    void *proc, *pcb;
    ps5_u32 i, n, max;
    int err = 0;

    PS5_STAT_INC(stats.calls);
    max = (ps5_u32)*raw.max_ldt;
    if (td == 0 || descs == 0 || num == 0 || start >= max || num > max - start) {         /* overflow-safe: start < max here */
        PS5_STAT_INC(stats.refused_range);
        return PS5_LDT_EINVAL;
    }
    for (i = 0; i < num; i++)
        if ((err = check(descs[i])) != 0) {
            PS5_STAT_INC(stats.refused_access);
            return err;
        }
    proc = *(void *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC));
    pcb = *(void *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB));
    __atomic_fetch_or((ps5_u32 *)((char *)pcb + ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS)),
                      ps5_fw(PS5_FW_PS5_CONST_LDT_PCBF_FULL_IRET), __ATOMIC_SEQ_CST);
    raw.mtx_lock(raw.dt_lock, 0, 0, 0);
    if (raw.alloc(proc, 0) == 0) {                          /* dt_lock is held again on return, also on failure */
        raw.mtx_unlock(raw.dt_lock, 0, 0, 0);
        PS5_STAT_INC(stats.alloc_failed);
        return PS5_LDT_ENOMEM;
    }
    for (i = 0; i < num; i += n) {
        ps5_u32 k;

        n = num - i < PS5_LDT_CHUNK ? num - i : PS5_LDT_CHUNK;
        for (k = 0; k < n; k++) {
            chunk[k] = descs[i + k];
            if (((chunk[k] >> 40) & 0x1f) == 0)
                chunk[k] &= ~(1ull << 47);                  /* a system-null entry is stored not-present (amd64_set_ldt edits its copy the same way) */
        }
        err = raw.store(td, (int)(start + i), (int)n, chunk);
        PS5_STAT_INC(stats.stores);
        if (err != 0)
            break;
    }
    raw.mtx_unlock(raw.dt_lock, 0, 0, 0);
    return err;
}

#if PS5_LDT_VERIFY_PROLOGUE
static int prologue_ok(const void *fn, enum ps5_fw_id id)
{
    ps5_u32 len, i;
    const ps5_u8 *want = ps5_fw_bytes(id, &len);
    const ps5_u8 *p = (const ps5_u8 *)fn;

    for (i = 0; i < len; i++)
        if (p[i] != want[i])
            return 0;
    return 1;
}

void ps5_ad_ldt_install(struct lkl_kimports *imp)
{
    if (prologue_ok((const void *)raw.alloc, PS5_FW_PS5_BYTES_LDT_ALLOC_PROLOGUE_BYTES) &&
        prologue_ok((const void *)raw.store, PS5_FW_PS5_BYTES_LDT_STORE_PROLOGUE_BYTES))
        *(ps5_u64a *)&imp->ldt_set = (ps5_u64)ps5_ki_ldt_set;
}
#else
/* Production: Sony text is not read here by choice: a conservative decision, NOT a known requirement (kernel text can be read: ps5/KNOWN_FACTS.md 58; the g0 crash is unexplained, docs/PS5_FIRST_CORE_RUN.md 'g0 re-examined'); the loader already validated the firmware identity. */
void ps5_ad_ldt_install(struct lkl_kimports *imp)
{
    *(ps5_u64a *)&imp->ldt_set = (ps5_u64)ps5_ki_ldt_set;
}
#endif
