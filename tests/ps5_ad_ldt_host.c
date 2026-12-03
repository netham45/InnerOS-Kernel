/*
 * ps5_ad_ldt_host.c - host test of core/target/ps5/ps5_ad_ldt.c: the ldt_set adapter over a model of Sony's allocator 0x4b9390 / store 0x4b9620 / dt_lock
 * (docs/ps5_ad/ldt.md).  The model asserts the contracts the disassembly shows: the allocator is entered and left with dt_lock held, the store runs under it, the lock is
 * balanced on every path.  Driven by tests/ps5_ad_ldt_host.py (mutation).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "ps5_ad_ldt.h"
#include "ps5_fw.h"
#include "ps5_fw_golden.h"
#include "lkl_kimports.h"

void lkl_printf(const char *fmt, ...) { (void)fmt; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { MAXLDT = 1024 };
static int max_ldt = MAXLDT;
static int lock_held, lock_violations, alloc_calls, alloc_force_seen, fail_alloc, store_calls, store_unlocked, store_max_num, fail_store_at;
static ps5_u64 table[MAXLDT + 8];
struct proc_ldt_model { ps5_u64 *base; int refcnt; };
static struct proc_ldt_model pldt_obj;

static char td_obj[0x800], proc_obj[0x1000], pcb_obj[0x400];
#define PROC_LDT_SLOT (*(void **)(proc_obj + ps5_fw(PS5_FW_PS5_OFF_LDT_PROC_LDT)))
#define PCB_FLAGS     (*(ps5_u32 *)(pcb_obj + ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS)))

static void m_lock(void *w, int o, const char *f, int l) { (void)w; (void)o; (void)f; (void)l; if (lock_held) lock_violations++; lock_held = 1; }
static void m_unlock(void *w, int o, const char *f, int l) { (void)w; (void)o; (void)f; (void)l; if (!lock_held) lock_violations++; lock_held = 0; }
static void *m_alloc(void *proc, int force)
{
    alloc_calls++;
    alloc_force_seen |= force;
    if (!lock_held) lock_violations++;
    if (proc != proc_obj) lock_violations++;
    lock_held = 0;                                  /* it drops dt_lock around the allocation ... */
    if (fail_alloc) { lock_held = 1; return NULL; }
    lock_held = 1;                                  /* ... and holds it again before it publishes */
    if (PROC_LDT_SLOT == NULL) {
        pldt_obj.base = table; pldt_obj.refcnt = 1;
        PROC_LDT_SLOT = &pldt_obj;
    }
    return PROC_LDT_SLOT;
}
static int m_store(void *td, int start, int num, const void *descs)
{
    store_calls++;
    if (num > store_max_num) store_max_num = num;
    if (!lock_held) store_unlocked++;
    if (fail_store_at && store_calls == fail_store_at) return 14;
    if (td != td_obj || start < 0 || num <= 0 || start + num > MAXLDT) lock_violations++;
    else memcpy(&((struct proc_ldt_model *)PROC_LDT_SLOT)->base[start], descs, (size_t)num * 8);
    return 0;
}

#define D(type, dpl, p) (0x00cf00000000ffffull | ((ps5_u64)(type) << 40) | ((ps5_u64)(dpl) << 45) | ((ps5_u64)(p) << 47))
#define MEMRW 18
#define MEMERA 27
#define MEMERC 30
#define SYSNULL 0

int main(void)
{
    struct ps5_ldt_raw model = { m_alloc, m_store, m_lock, m_unlock, (void *)0x1000, &max_ldt };
    struct ps5_ldt_stats st;
    ps5_u64 d[200];
    int i;

    if (ps5_fw_bind_golden() != 0) return 2;
    ps5_ad_ldt_bind_raw(&model);
    *(void **)(td_obj + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)) = proc_obj;
    *(void **)(td_obj + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB)) = pcb_obj;

    /* three valid descriptors, a null in the middle; first use allocates; neighbours untouched; PCB_FULL_IRET set */
    d[0] = D(MEMRW, 3, 1); d[1] = 0; d[2] = D(MEMERA, 3, 1);
    CHECK(PROC_LDT_SLOT == NULL, "model: LDT preexists");
    CHECK(ps5_ki_ldt_set(td_obj, 20, 3, d) == 0, "valid set refused");
    CHECK(PROC_LDT_SLOT != NULL && alloc_force_seen == 0, "LDT not allocated with force 0");
    CHECK(table[20] == d[0] && table[21] == 0 && table[22] == d[2], "stored %#llx %#llx %#llx", (unsigned long long)table[20], (unsigned long long)table[21], (unsigned long long)table[22]);
    CHECK(table[19] == 0 && table[23] == 0, "wrote outside the range");
    CHECK(PCB_FLAGS & ps5_fw(PS5_FW_PS5_CONST_LDT_PCBF_FULL_IRET), "PCB_FULL_IRET not set");
    CHECK(!lock_held && lock_violations == 0, "dt_lock: held=%d violations=%d", lock_held, lock_violations);

    /* one-entry overwrite */
    d[0] = D(MEMERA, 3, 1);
    CHECK(ps5_ki_ldt_set(td_obj, 20, 1, d) == 0 && table[20] == d[0] && table[22] == D(MEMERA, 3, 1), "overwrite");

    /* system-null with the present bit set is stored not-present; a non-system null of all zeros stays zero */
    d[0] = D(SYSNULL, 0, 1);
    CHECK(ps5_ki_ldt_set(td_obj, 40, 1, d) == 0 && (table[40] >> 47 & 1) == 0 && (table[40] & 0xffff) == 0xffff, "system-null not cleared: %#llx", (unsigned long long)table[40]);
    CHECK(d[0] == D(SYSNULL, 0, 1), "the caller's array was edited");

    /* what FreeBSD refuses: every system type (1..15), DPL 0/1/2 present, a non-present conforming code segment */
    for (i = 1; i < 16; i++) {
        d[0] = D(i, 3, 1);
        CHECK(ps5_ki_ldt_set(td_obj, 50, 1, d) == PS5_LDT_EACCES, "system type %d accepted", i);
    }
    for (i = 0; i < 3; i++) {
        d[0] = D(MEMRW, i, 1);
        CHECK(ps5_ki_ldt_set(td_obj, 50, 1, d) == PS5_LDT_EACCES, "present DPL %d accepted", i);
    }
    d[0] = D(MEMERC, 3, 0);
    CHECK(ps5_ki_ldt_set(td_obj, 50, 1, d) == PS5_LDT_EACCES, "non-present conforming code accepted");
    d[0] = D(MEMRW, 0, 0);
    CHECK(ps5_ki_ldt_set(td_obj, 50, 1, d) == 0, "a NOT present DPL 0 data segment must be accepted (FreeBSD checks DPL only when present)");
    d[0] = D(MEMERC, 3, 1);
    CHECK(ps5_ki_ldt_set(td_obj, 51, 1, d) == 0, "present conforming code refused");
    CHECK(table[50] == D(MEMRW, 0, 0) && table[51] == D(MEMERC, 3, 1), "accepted entries not stored");
    /* a refusal anywhere in the batch stores nothing */
    for (i = 0; i < 10; i++) d[i] = D(MEMRW, 3, 1);
    d[7] = D(MEMRW, 0, 1);
    memset(&table[100], 0, 80);
    CHECK(ps5_ki_ldt_set(td_obj, 100, 10, d) == PS5_LDT_EACCES, "batch with a DPL-0 entry accepted");
    CHECK(table[100] == 0 && table[106] == 0, "a refused batch was partly stored");

    /* ranges */
    d[0] = D(MEMRW, 3, 1);
    CHECK(ps5_ki_ldt_set(td_obj, 0, 0, d) == PS5_LDT_EINVAL, "empty range");
    CHECK(ps5_ki_ldt_set(td_obj, MAXLDT, 1, d) == PS5_LDT_EINVAL, "start == max");
    CHECK(ps5_ki_ldt_set(td_obj, MAXLDT + 5000, 1, d) == PS5_LDT_EINVAL, "start beyond max");
    CHECK(ps5_ki_ldt_set(td_obj, MAXLDT - 1, 2, d) == PS5_LDT_EINVAL, "range crossing max");
    CHECK(ps5_ki_ldt_set(td_obj, 0xffffffffu, 2, d) == PS5_LDT_EINVAL, "overflowing start");
    CHECK(ps5_ki_ldt_set(td_obj, 1, 0xffffffffu, d) == PS5_LDT_EINVAL, "overflowing num");
    CHECK(ps5_ki_ldt_set(td_obj, MAXLDT - 1, 1, d) == 0 && table[MAXLDT - 1] == d[0], "last entry");
    CHECK(ps5_ki_ldt_set(NULL, 0, 1, d) == PS5_LDT_EINVAL && ps5_ki_ldt_set(td_obj, 0, 1, NULL) == PS5_LDT_EINVAL, "NULL td / descs");
    max_ldt = 16;
    CHECK(ps5_ki_ldt_set(td_obj, 16, 1, d) == PS5_LDT_EINVAL && ps5_ki_ldt_set(td_obj, 15, 1, d) == 0, "the LIVE max_ldt_segment is not honoured");
    max_ldt = MAXLDT;

    /* more than one chunk: 200 descriptors, stored identically, in 64-entry raw calls, with a system-null at a chunk boundary */
    for (i = 0; i < 200; i++) d[i] = D(MEMRW, 3, 1) + (ps5_u64)i;
    d[63] = D(SYSNULL, 0, 1); d[64] = D(SYSNULL, 0, 1);
    store_calls = 0; store_max_num = 0;
    CHECK(ps5_ki_ldt_set(td_obj, 200, 200, d) == 0, "200-entry set");
    CHECK(store_calls == 4 && store_max_num == 64, "store calls %d max %d, want 4 / 64 (64+64+64+8)", store_calls, store_max_num);
    for (i = 0; i < 200; i++) {
        ps5_u64 want = d[i];
        if (((want >> 40) & 0x1f) == 0) want &= ~(1ull << 47);
        CHECK(table[200 + i] == want, "entry %d = %#llx want %#llx", i, (unsigned long long)table[200 + i], (unsigned long long)want);
    }
    CHECK(store_unlocked == 0 && !lock_held && lock_violations == 0, "lock discipline: unlocked stores %d held %d violations %d", store_unlocked, lock_held, lock_violations);

    /* a store error is returned, stops the batch, and releases dt_lock */
    store_calls = 0; fail_store_at = 2;
    CHECK(ps5_ki_ldt_set(td_obj, 200, 200, d) == 14, "a store error was not returned");
    CHECK(store_calls == 2 && !lock_held && lock_violations == 0, "after a store error: calls %d held %d violations %d", store_calls, lock_held, lock_violations);
    fail_store_at = 0;

    /* the conforming-code boundary: types 16..27 are accepted not present (DPL checked only when present), 28..31 are not */
    for (i = 16; i < 32; i++) {
        d[0] = D(i, 3, 0);
        CHECK(ps5_ki_ldt_set(td_obj, 60, 1, d) == (i >= 28 ? PS5_LDT_EACCES : 0), "type %d not present: %s", i, i >= 28 ? "accepted" : "refused");
    }

    /* allocation failure: ENOMEM, dt_lock released, nothing stored */
    PROC_LDT_SLOT = NULL; memset(table, 0, sizeof(table));
    fail_alloc = 1; store_calls = 0;
    d[0] = D(MEMRW, 3, 1);
    CHECK(ps5_ki_ldt_set(td_obj, 1, 1, d) == PS5_LDT_ENOMEM, "allocation failure not reported as ENOMEM");
    CHECK(!lock_held && store_calls == 0 && lock_violations == 0, "after a failed allocation: held %d stores %d violations %d", lock_held, store_calls, lock_violations);
    fail_alloc = 0;
    ps5_ad_ldt_stats(&st);
    CHECK(st.alloc_failed == 1 && st.refused_range >= 8 && st.refused_access >= 18, "stats %u %u %u", st.alloc_failed, st.refused_range, st.refused_access);

    /* bind: text + raw offsets; install: both prologues gate */
    {
        enum { TEXT_SIZE = 0x4c0000 };
#if PS5_LDT_VERIFY_PROLOGUE
        ps5_u32 ap_len, sp_len;
        const ps5_u8 *ap = ps5_fw_bytes(PS5_FW_PS5_BYTES_LDT_ALLOC_PROLOGUE_BYTES, &ap_len);
        const ps5_u8 *sp = ps5_fw_bytes(PS5_FW_PS5_BYTES_LDT_STORE_PROLOGUE_BYTES, &sp_len);
#endif
#if PS5_LDT_VERIFY_PROLOGUE
        ps5_u8 *text = calloc(1, 0x4000000);
#else   /* production build: the install must not touch the text at all (a conservative choice, not an XO requirement): the text is PROT_NONE here, any read faults */
        ps5_u8 *text = mmap(NULL, 0x4000000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#endif
        struct ps5_bases b;
        struct lkl_kimports imp;
        const struct ps5_ldt_raw *r;

        b.text = b.data = (ps5_u64)(unsigned long)text;
        ps5_ad_ldt_bind(&b);
        r = ps5_ad_ldt_raw_get();
        CHECK((ps5_u64)(unsigned long)r->alloc == ps5_fw_text(PS5_FW_PS5_FUNC_LDT_ALLOC, &b), "alloc binding");
        CHECK((ps5_u64)(unsigned long)r->store == ps5_fw_text(PS5_FW_PS5_FUNC_LDT_STORE, &b), "store binding");
        CHECK((ps5_u64)(unsigned long)r->mtx_lock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, &b) &&
              (ps5_u64)(unsigned long)r->mtx_unlock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, &b), "mutex binding");
        CHECK((ps5_u64)(unsigned long)r->dt_lock == ps5_fw_text(PS5_FW_PS5_DATA_LDT_DT_LOCK, &b), "dt_lock binding");
        CHECK((ps5_u64)(unsigned long)r->max_ldt == ps5_fw_text(PS5_FW_PS5_DATA_LDT_MAX_LDT, &b), "max_ldt binding");
#if !PS5_LDT_VERIFY_PROLOGUE
        memset(&imp, 0, sizeof(imp));
        ps5_ad_ldt_install(&imp);
        CHECK(imp.ldt_set == (void *)ps5_ki_ldt_set, "production install must be unconditional");
        munmap(text, 0x4000000);
    }
    printf("ps5_ad_ldt_host: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
#else
        memset(&imp, 0, sizeof(imp));
        ps5_ad_ldt_install(&imp);
        CHECK(imp.ldt_set == NULL, "installed over blank text");
        memcpy(text + ps5_fw(PS5_FW_PS5_FUNC_LDT_ALLOC), ap, ap_len);
        memset(&imp, 0, sizeof(imp));
        ps5_ad_ldt_install(&imp);
        CHECK(imp.ldt_set == NULL, "installed with only the allocator prologue");
        memcpy(text + ps5_fw(PS5_FW_PS5_FUNC_LDT_STORE), sp, sp_len);
        ps5_ad_ldt_install(&imp);
        CHECK(imp.ldt_set == (void *)ps5_ki_ldt_set, "not installed with both prologues");
        for (unsigned k = 0; k < ap_len; k++) {
            text[ps5_fw(PS5_FW_PS5_FUNC_LDT_ALLOC) + k] ^= 0x20;
            memset(&imp, 0, sizeof(imp)); ps5_ad_ldt_install(&imp);
            CHECK(imp.ldt_set == NULL, "alloc prologue byte %u not checked", k);
            text[ps5_fw(PS5_FW_PS5_FUNC_LDT_ALLOC) + k] ^= 0x20;
            text[ps5_fw(PS5_FW_PS5_FUNC_LDT_STORE) + k] ^= 0x20;
            memset(&imp, 0, sizeof(imp)); ps5_ad_ldt_install(&imp);
            CHECK(imp.ldt_set == NULL, "store prologue byte %u not checked", k);
            text[ps5_fw(PS5_FW_PS5_FUNC_LDT_STORE) + k] ^= 0x20;
        }
        free(text);
    }
    printf("ps5_ad_ldt_host: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
#endif
}
