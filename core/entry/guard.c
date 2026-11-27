/*
 * guard.c - boot-time shadow of the tables that must never change while the core runs, compared when the core goes DEAD.
 *
 * lkl_core_host_ops (the LKL host operations), lkl_core_imports and lkl_core_kabi (the loader's FreeBSD tables) and the kernel's `lkl_ops`
 * pointer are written once (before or at BOOT) and then only read.  A stray write into the blob (the K6 r5 DEAD: the call through
 * lkl_ops->jmp_buf_set faulted with kernel-text bytes in the registers) leaves no trace in the ring, so the cause is unknowable.  The
 * shadow costs ~3 KiB of .bss, one memcpy per BOOT and nothing in steady state; the comparison runs once, on the first DEAD transition
 * (lkl_core_set_dead), and writes "core: GUARD ..." ring lines: either `ok` (the tables are intact: the corruption is elsewhere) or the
 * first differing 8-byte words with their offsets (the table, the offset and the bytes that were written).
 */
#include "lkl_keep.h"
#include "lkl_host.h"

/* The kernel's pointer to the host operations (kernel/arch/lkl/kernel/setup.c).  Weak: the host tests do not link the kernel. */
extern struct lkl_host_operations *lkl_ops __attribute__((weak));

static lkl_u8 shadow_ops[sizeof(struct lkl_host_operations)];
static lkl_u8 shadow_imp[sizeof(struct lkl_kimports)];
static lkl_u8 shadow_kab[sizeof(struct lkl_kabi)];
static struct lkl_host_operations *shadow_lkl_ops;
static volatile lkl_u32 armed;

void lkl_guard_arm(void)
{
    unsigned long i;
    const lkl_u8 *s;

    s = (const lkl_u8 *)&lkl_core_host_ops;
    for (i = 0; i < sizeof(shadow_ops); i++)
        shadow_ops[i] = s[i];
    s = (const lkl_u8 *)&lkl_core_imports;
    for (i = 0; i < sizeof(shadow_imp); i++)
        shadow_imp[i] = s[i];
    s = (const lkl_u8 *)&lkl_core_kabi;
    for (i = 0; i < sizeof(shadow_kab); i++)
        shadow_kab[i] = s[i];
    shadow_lkl_ops = &lkl_ops != 0 ? lkl_ops : 0;
    __atomic_store_n(&armed, 1, __ATOMIC_RELEASE);
}

static int put_hex(char *p, lkl_u64 v)
{
    static const char hx[] = "0123456789abcdef";
    int n = 0, i;

    for (i = 60; i >= 0; i -= 4) {
        if (n == 0 && i && !(v >> i))
            continue;
        p[n++] = hx[(v >> i) & 15];
    }
    return n;
}

static int put_str(char *m, int n, const char *s)
{
    while (*s)
        m[n++] = *s++;
    return n;
}

/* Compare one table with its shadow; log at most `budget` differing words.  Returns the number of differing words (all of them, logged or not). */
static unsigned diff_table(const char *name, const lkl_u8 *live, const lkl_u8 *shadow, unsigned long size, unsigned *budget)
{
    unsigned long off;
    unsigned ndiff = 0;
    char m[160];

    for (off = 0; off + 8 <= size; off += 8) {
        lkl_u64 a = *(const lkl_u64 *)(live + off), b = *(const lkl_u64 *)(shadow + off);
        int n;

        if (a == b)
            continue;
        ndiff++;
        if (*budget == 0)
            continue;
        (*budget)--;
        n = put_str(m, 0, "core: GUARD ");
        n = put_str(m, n, name);
        n = put_str(m, n, " off=0x");
        n += put_hex(m + n, off);
        n = put_str(m, n, " was=0x");
        n += put_hex(m + n, b);
        n = put_str(m, n, " now=0x");
        n += put_hex(m + n, a);
        m[n++] = '\n';
        lkl_host_log_write(m, n);
    }
    return ndiff;
}

/* Called once, on the first transition to DEAD.  Any context (wait-free ring writes only). */
void lkl_guard_report(void)
{
    unsigned budget = 12, nd = 0;
    char m[96];
    int n;

    if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE))
        return;
    nd += diff_table("host_ops", (const lkl_u8 *)&lkl_core_host_ops, shadow_ops, sizeof(shadow_ops), &budget);
    nd += diff_table("imports", (const lkl_u8 *)&lkl_core_imports, shadow_imp, sizeof(shadow_imp), &budget);
    nd += diff_table("kabi", (const lkl_u8 *)&lkl_core_kabi, shadow_kab, sizeof(shadow_kab), &budget);
    if (&lkl_ops != 0 && lkl_ops != shadow_lkl_ops) {
        n = put_str(m, 0, "core: GUARD lkl_ops was=0x");
        n += put_hex(m + n, (lkl_u64)(unsigned long)shadow_lkl_ops);
        n = put_str(m, n, " now=0x");
        n += put_hex(m + n, (lkl_u64)(unsigned long)lkl_ops);
        m[n++] = '\n';
        lkl_host_log_write(m, n);
        nd++;
    }
    n = put_str(m, 0, nd ? "core: GUARD tables CHANGED words=0x" : "core: GUARD tables ok words=0x");
    n += put_hex(m + n, nd);
    m[n++] = '\n';
    lkl_host_log_write(m, n);
}
