/*
 * ps5_ad_signal_host.c - host tests of core/target/ps5/ps5_ad_signal.c against a scripted model of the Sony 10.60 entries (docs/ps5_ad/signal.md):
 *   tdsignal 0x5877a0(td, sig)       producer without locking: the model counts a violation when the proc lock word (proc+0x148) does not name curthread,
 *                                    or sig is outside 1..128 (the real producer drops it silently);
 *   sigaction 0x583680(td, uap)      the syscall body: act/oact are USER addresses, translated only through the scratch window while it is mapped (anything
 *                                    else = a kernel pointer or an unmapped page = EFAULT + violation); it locks proc+0x148 itself (a lock already owned by
 *                                    curthread = self deadlock = violation); EINVAL rules, mask scrubbing and the 0x20-byte copyout as read from the disassembly.
 * Violations are counted and must stay 0.  Scratch model: one 16 KiB page, map/unmap balance and exclusivity enforced.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_signal.h"
#include "lkl_keep.h"

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void *ps5_host_curthread;

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

_Static_assert(sizeof(struct ps5_sig_uap) == 0x18 && offsetof(struct ps5_sig_uap, act) == 8 && offsetof(struct ps5_sig_uap, oact) == 0x10,
               "uap layout of 0x583680: [rsi] sig, [rsi+8] act, [rsi+0x10] oact");

/* the evidence constants pinned as literals, independent of the header under test (docs/ps5_ad/signal.md) */
_Static_assert(PS5_RAW_TDSIGNAL == 0x5877a0ull && PS5_RAW_SIGACTION == 0x583680ull, "raw entries");
_Static_assert(PS5_PROC_LOCK_WORD == 0x148 && PS5_MTX_FLAGMASK == 7 && PS5_TD_PROC == 8, "proc lock word, mtx flag mask, td_proc");
_Static_assert(PS5_SIG_NSIG == 128 && PS5_SIG_ACTSIZE == 0x20 && PS5_SIG_OFF_ACT == 0 && PS5_SIG_OFF_OLD == 0x20 && PS5_SIG_SCRATCH_USE == 0x40, "action staging");
_Static_assert(PS5_SIG_PAGE == 16384 && PS5_SIG_USER_LIMIT == 0x800000000000ull, "page and user limit");

static int violations;
#define VIOLATE(msg) do { violations++; printf("VIOLATION %s:%d: %s\n", __FILE__, __LINE__, msg); } while (0)

/* ---- the fake kernel objects ---- */
static unsigned char tdA[0x800] __attribute__((aligned(16)));      /* curthread */
static unsigned char tdB[0x800] __attribute__((aligned(16)));      /* another thread of the same process */
static unsigned char procP[0x1000] __attribute__((aligned(16)));
#define LOCK_WORD(p) (*(volatile unsigned long long *)((p) + 0x148))     /* literal: proc+0x148 (0x58374c), not the header's macro */
#define MTX_UNOWNED 4ull

/* ---- the scratch page model ---- */
static unsigned char page[2 * PS5_SIG_PAGE] __attribute__((aligned(PS5_SIG_PAGE)));
#define UVA_BASE 0x7e0000004000ull
static int map_calls, unmap_calls, outstanding, scratch_mode, scratch_errno = 12;
static void *scratch_ctx_seen;
static char scratch_ctx_token;

enum { SM_OK, SM_FAIL, SM_UVA_ODD, SM_CROSS, SM_HIGH, SM_OFFSET_MISMATCH, SM_KVA_NULL, SM_UVA_ZERO, SM_OFFSET_8, SM_NEARTOP };

static int m_map(void *ctx, void **kva, ps5_u64 *uva)
{
    scratch_ctx_seen = ctx;
    map_calls++;
    if (scratch_mode == SM_FAIL)
        return scratch_errno;
    if (outstanding != 0)
        VIOLATE("scratch mapped twice");
    outstanding++;
    *kva = page;
    *uva = UVA_BASE;
    switch (scratch_mode) {
    case SM_UVA_ODD:         *kva = page + 4; *uva = UVA_BASE + 4; break;          /* same offset, not 8-aligned */
    case SM_CROSS:           *kva = page + 0x3fe0; *uva = UVA_BASE + 0x3fe0; break; /* 0x40 bytes leave the 16 KiB page */
    case SM_HIGH:            *uva = 0x800000000000ull + 0x20; *kva = page + 0x20; break; /* same offset, a page above the user limit */
    case SM_OFFSET_MISMATCH: *kva = page + 0x40; break;
    case SM_KVA_NULL:        *kva = 0; break;
    case SM_UVA_ZERO:        *uva = 0; break;
    case SM_OFFSET_8:        *kva = page + 0x1008; *uva = UVA_BASE + 0x1008; break; /* valid, another offset: must work */
    case SM_NEARTOP:         *kva = page + 0x3fc0; *uva = UVA_BASE + 0x3fc0; break; /* valid: the used bytes end exactly at the page end */
    default: break;
    }
    return 0;
}
static void m_unmap(void *ctx)
{
    (void)ctx;
    unmap_calls++;
    if (outstanding != 1)
        VIOLATE("unmap without a map");
    outstanding = 0;
}

/* user address -> host pointer, only inside the live scratch window; NULL otherwise. */
static unsigned char *user_ptr(unsigned long long uva, unsigned long len)
{
    if (uva + len < uva || uva + len > PS5_SIG_USER_LIMIT)
        return NULL;
    if (!outstanding || uva < UVA_BASE || uva + len > UVA_BASE + PS5_SIG_PAGE)
        return NULL;
    return page + (uva - UVA_BASE);
}

/* ---- Sony sigaction body (0x583680) ---- */
struct sa { unsigned long long handler; unsigned int flags; unsigned int mask[4]; };   /* handler @0, flags @8, mask @0xc; sizeof 0x20 */
_Static_assert(sizeof(struct sa) == 0x20 && offsetof(struct sa, flags) == 8 && offsetof(struct sa, mask) == 0xc, "sigaction layout 0x5836df/0x5838a3");
static struct sa table[PS5_SIG_NSIG + 1];
static int sigaction_calls, sigaction_noptr_calls, last_sig;
static unsigned last_uap_pad;
static unsigned long long last_uap_act, last_uap_oact;
static void *last_sigaction_td;

static int m_sigaction(void *td, struct ps5_sig_uap *uap)
{
    struct sa local, old;
    unsigned char *u;
    int sig;
    unsigned char *proc = *(unsigned char **)((unsigned char *)td + PS5_TD_PROC);

    sigaction_calls++;
    last_sigaction_td = td;
    last_uap_pad = uap->pad;
    last_uap_act = uap->act;
    last_uap_oact = uap->oact;
    sig = (int)uap->sig;
    last_sig = sig;
    if (uap->act == 0 && uap->oact == 0)
        sigaction_noptr_calls++;
    if ((LOCK_WORD(proc) & ~PS5_MTX_FLAGMASK) == (unsigned long long)ps5_host_curthread) {
        VIOLATE("sigaction body entered with the proc lock already owned (it locks it non-recursively)");
        return 35;
    }
    LOCK_WORD(proc) = (unsigned long long)ps5_host_curthread;                       /* mtx_lock(proc+0x148) at 0x58374c */
    memset(&old, 0, sizeof(old));
    if (uap->act != 0) {
        u = user_ptr(uap->act, sizeof(local));                                      /* copyin(act, &local, 0x20) */
        if (u == NULL) {
            VIOLATE("copyin from an address that is not the mapped scratch window (kernel pointer or unmapped)");
            LOCK_WORD(proc) = MTX_UNOWNED;
            return 14;
        }
        memcpy(&local, u, sizeof(local));
    }
    if (uap->oact != 0 && user_ptr(uap->oact, sizeof(old)) == NULL) {
        VIOLATE("copyout target is not the mapped scratch window");
        LOCK_WORD(proc) = MTX_UNOWNED;
        return 14;
    }
    {
        int err = 0;

        if ((unsigned)(sig - 1) >= PS5_SIG_NSIG) {                                  /* 0x583700-0x583707 / 0x583728-0x583732 */
            err = 22;
        } else {
            if (uap->act != 0 && local.handler >= 2 && local.flags > 0x7f)          /* 0x58370d-0x583718 */
                err = 22;
            if (err == 0) {
                old.handler = table[sig].handler;
                old.flags = table[sig].flags;
                memcpy(old.mask, table[sig].mask, sizeof(old.mask));
                if (uap->act != 0) {
                    if ((sig == 9 || sig == 17) && local.handler != 0)              /* 0x583873-0x583892 */
                        err = 22;
                    else {
                        table[sig].handler = local.handler;
                        table[sig].flags = local.flags;
                        memcpy(table[sig].mask, local.mask, sizeof(local.mask));
                        table[sig].mask[0] &= 0xfffefeffu;                          /* 0x5838bd: SIGKILL (bit 8) and SIGSTOP (bit 16) cleared */
                    }
                }
            }
        }
        LOCK_WORD(proc) = MTX_UNOWNED;                                              /* mtx_unlock at 0x583b04 */
        if (err == 0 && uap->oact != 0)
            memcpy(user_ptr(uap->oact, sizeof(old)), &old, sizeof(old));            /* copyout(&old, oact, 0x20) at 0x583b4f */
        return err;
    }
}

/* ---- Sony tdsignal (0x5877a0) ---- */
static int ts_calls, ts_last_sig;
static void *ts_last_td;
static void m_tdsignal(void *td, int sig)
{
    unsigned char *proc = *(unsigned char **)((unsigned char *)td + PS5_TD_PROC);

    ts_calls++;
    ts_last_td = td;
    ts_last_sig = sig;
    if ((LOCK_WORD(proc) & ~PS5_MTX_FLAGMASK) != (unsigned long long)ps5_host_curthread)
        VIOLATE("tdsignal entered without the proc lock owned by curthread");
    if (sig < 1 || sig > 128)
        VIOLATE("tdsignal with a signal outside 1..128 (dropped silently by the real producer)");
}

static void bind(void)
{
    struct ps5_sig_raw r = { m_tdsignal, m_sigaction };
    struct ps5_sig_scratch s = { m_map, m_unmap, &scratch_ctx_token };

    ps5_ad_signal_bind_raw(&r, &s);
}

static void reset_model(void)
{
    memset(table, 0, sizeof(table));
    memset(page, 0xEE, sizeof(page));
    sigaction_calls = sigaction_noptr_calls = map_calls = unmap_calls = outstanding = scratch_mode = 0;
    ts_calls = 0;
    LOCK_WORD(procP) = MTX_UNOWNED;
}

static int act_call(int sig, unsigned long long handler, unsigned flags, unsigned m0, struct sa *oact)
{
    struct sa act;

    memset(&act, 0, sizeof(act));
    act.handler = handler;
    act.flags = flags;
    act.mask[0] = m0;
    return ps5_ki_kern_sigaction(tdA, sig, &act, oact, 0);
}

int main(void)
{
    struct ps5_ad_signal_stats st;
    struct lkl_kimports imp;
    struct sa old, act64[2];
    int i, r;

    memset(act64, 0, sizeof(act64));

    *(unsigned char **)(tdA + PS5_TD_PROC) = procP;
    *(unsigned char **)(tdB + PS5_TD_PROC) = procP;
    ps5_host_curthread = tdA;
    bind();
    reset_model();

    /* ---- kern_sigaction: the core's catch-all registration (proc_start.c catch_all_signals): handler, SA_NODEFER 0x10, empty mask, no oact ---- */
    {
        unsigned long long a[8];

        memset(a, 0, sizeof(a));
        a[0] = 0xffffffff90001000ull;
        ((unsigned *)a)[2] = 0x10;
        for (i = 1; i <= 126; i++) {
            if (i == 9 || i == 17)
                continue;
            r = ps5_ki_kern_sigaction(tdA, i, a, NULL, 0);
            CHECK(r == 0);
            CHECK(last_uap_act == UVA_BASE + PS5_SIG_OFF_ACT && last_uap_oact == 0 && last_uap_pad == 0);
        }
        for (i = 1; i <= 126; i++) {
            if (i == 9 || i == 17) {
                CHECK(table[i].handler == 0);
                continue;
            }
            CHECK(table[i].handler == 0xffffffff90001000ull && table[i].flags == 0x10 && table[i].mask[0] == 0 && table[i].mask[3] == 0);
        }
        CHECK(sigaction_calls == 124 && map_calls == 124 && unmap_calls == 124 && outstanding == 0);
        CHECK(scratch_ctx_seen == &scratch_ctx_token);
        CHECK(LOCK_WORD(procP) == MTX_UNOWNED);
    }

    /* ---- old action returned; mask scrubbing; padding; both pointers ---- */
    reset_model();
    memset(&old, 0x5a, sizeof(old));
    r = act_call(10, 0x1234500, 0x42, 0xffffffffu, &old);          /* first call: old action is all zero */
    CHECK(r == 0 && old.handler == 0 && old.flags == 0 && old.mask[0] == 0 && old.mask[1] == 0 && old.mask[2] == 0 && old.mask[3] == 0);
    CHECK(last_uap_act == UVA_BASE + 0 && last_uap_oact == UVA_BASE + 0x20);
    CHECK(table[10].mask[0] == 0xfffefeffu);
    r = act_call(10, 0x1234600, 0x02, 0x1, &old);                  /* old == what the first call stored (scrubbed mask) */
    CHECK(r == 0 && old.handler == 0x1234500 && old.flags == 0x42 && old.mask[0] == 0xfffefeffu);
    CHECK(((unsigned *)&old)[7] == 0);                              /* the 4 bytes after the mask: Sony zeroes the local before copyout */
    /* query only: act == NULL */
    memset(&old, 0x77, sizeof(old));
    r = ps5_ki_kern_sigaction(tdA, 10, NULL, &old, 0);
    CHECK(r == 0 && old.handler == 0x1234600 && old.flags == 2 && old.mask[0] == 1);
    CHECK(last_uap_act == 0 && last_uap_oact == UVA_BASE + 0x20);
    CHECK(table[10].handler == 0x1234600);                           /* unchanged by the query */
    /* SIG_IGN with flags above 0x7f: only checked for handler >= 2 */
    r = act_call(12, 1, 0xff, 0, NULL);
    CHECK(r == 0 && table[12].handler == 1 && table[12].flags == 0xff);
    r = act_call(12, 2, 0x80, 0, NULL);
    CHECK(r == 22 && table[12].handler == 1);                        /* EINVAL: nothing changed */

    /* ---- Sony's own EINVAL answers pass through; the scratch is always released; the old action is not copied out on error ---- */
    reset_model();
    memset(&old, 0x33, sizeof(old));
    r = act_call(9, 0x9999000, 0, 0, &old);                          /* SIGKILL with a handler */
    CHECK(r == 22 && table[9].handler == 0 && old.handler == 0x3333333333333333ull);
    CHECK(map_calls == 1 && unmap_calls == 1 && outstanding == 0);
    r = act_call(17, 0x9999000, 0, 0, &old);                         /* SIGSTOP */
    CHECK(r == 22);
    r = act_call(9, 0, 0, 0, NULL);                                  /* SIGKILL back to SIG_DFL is fine */
    CHECK(r == 0);
    r = act_call(0, 0x9999000, 0, 0, &old);
    CHECK(r == 22);
    r = act_call(129, 0x9999000, 0, 0, &old);
    CHECK(r == 22);
    r = act_call(128, 0x9999000, 0, 0, NULL);                        /* the last valid signal number */
    CHECK(r == 0 && table[128].handler == 0x9999000);
    r = act_call(-5, 0x9999000, 0, 0, &old);
    CHECK(r == 22);
    CHECK(outstanding == 0 && map_calls == unmap_calls);

    /* ---- act == NULL and oact == NULL: no user memory, no scratch ---- */
    reset_model();
    r = ps5_ki_kern_sigaction(tdA, 5, NULL, NULL, 0);
    CHECK(r == 0 && sigaction_calls == 1 && sigaction_noptr_calls == 1 && map_calls == 0 && unmap_calls == 0);
    r = ps5_ki_kern_sigaction(tdA, 0, NULL, NULL, 0);
    CHECK(r == 22 && map_calls == 0);
    r = ps5_ki_kern_sigaction(tdA, 129, NULL, NULL, 0);
    CHECK(r == 22);
    r = ps5_ki_kern_sigaction(tdA, 128, NULL, NULL, 0);
    CHECK(r == 0);

    /* ---- the td passed is the one the body receives; another thread of the process works the same ---- */
    reset_model();
    r = ps5_ki_kern_sigaction(tdB, 3, &act64[0], NULL, 0);          /* uninitialised action memory read as the caller's struct: only the copy matters */
    CHECK(r == 0 || r == 22);
    CHECK(last_sigaction_td == tdB);

    /* ---- refusals: flags, no thread, no scratch: nothing called, ENOSYS ---- */
    reset_model();
    r = ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 1);
    CHECK(r == LKL_ENOSYS);
    r = ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 2);
    CHECK(r == LKL_ENOSYS);
    r = ps5_ki_kern_sigaction(NULL, 5, &act64[0], NULL, 0);
    CHECK(r == LKL_ENOSYS);
    r = ps5_ki_kern_sigaction(tdA, 5, NULL, NULL, 1);
    CHECK(r == LKL_ENOSYS);
    CHECK(sigaction_calls == 0 && map_calls == 0);
    ps5_ad_signal_set_scratch(NULL);
    r = ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 0);
    CHECK(r == LKL_ENOSYS && sigaction_calls == 0);
    r = ps5_ki_kern_sigaction(tdA, 5, NULL, &old, 0);
    CHECK(r == LKL_ENOSYS && sigaction_calls == 0);
    r = ps5_ki_kern_sigaction(tdA, 5, NULL, NULL, 0);               /* needs no scratch */
    CHECK(r == 0 && sigaction_calls == 1);
    bind();                                                          /* scratch back */

    /* ---- scratch map failure: errno passed through, nothing called; geometry violations: refused, unmapped ---- */
    reset_model();
    scratch_mode = SM_FAIL;
    r = ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 0);
    CHECK(r == 12 && sigaction_calls == 0 && map_calls == 1 && unmap_calls == 0);
    scratch_errno = 35;
    r = ps5_ki_kern_sigaction(tdA, 5, NULL, &old, 0);
    CHECK(r == 35 && sigaction_calls == 0);
    scratch_errno = 12;
    {
        int modes[] = { SM_UVA_ODD, SM_CROSS, SM_HIGH, SM_OFFSET_MISMATCH, SM_KVA_NULL, SM_UVA_ZERO };
        unsigned k;

        for (k = 0; k < sizeof(modes) / sizeof(modes[0]); k++) {
            reset_model();
            scratch_mode = modes[k];
            r = act_call(5, 0x1111000, 0x10, 0, &old);
            CHECK(r == LKL_ENOSYS);
            CHECK(sigaction_calls == 0 && map_calls == 1 && unmap_calls == 1 && outstanding == 0);
            CHECK(table[5].handler == 0);
        }
    }
    /* valid but unusual placements work */
    reset_model();
    scratch_mode = SM_OFFSET_8;
    r = act_call(6, 0x2222000, 0x10, 0, &old);
    CHECK(r == 0 && last_uap_act == UVA_BASE + 0x1008 && last_uap_oact == UVA_BASE + 0x1028 && table[6].handler == 0x2222000);
    scratch_mode = SM_NEARTOP;
    r = act_call(6, 0x3333000, 0x10, 0, &old);
    CHECK(r == 0 && old.handler == 0x2222000 && last_uap_oact == UVA_BASE + 0x3fe0 && table[6].handler == 0x3333000);
    CHECK(outstanding == 0);

    /* ---- the scratch holds exactly the 0x20-byte action; the caller's struct is not written through ---- */
    reset_model();
    {
        struct sa guard[3];
        unsigned long long g0, g2;

        memset(guard, 0xab, sizeof(guard));
        guard[1].handler = 0x7000;
        guard[1].flags = 0x10;
        memset(guard[1].mask, 0, sizeof(guard[1].mask));
        r = ps5_ki_kern_sigaction(tdA, 14, &guard[1], NULL, 0);
        CHECK(r == 0 && table[14].handler == 0x7000);
        g0 = guard[0].handler;
        g2 = guard[2].handler;
        CHECK(g0 == 0xababababababababull && g2 == 0xababababababababull);       /* neighbours untouched */
        CHECK(page[0x20] == 0xEE);                                                /* nothing written after the action (old area only written by the body) */
    }

    /* ---- tdsignal ---- */
    reset_model();
    LOCK_WORD(procP) = (unsigned long long)tdA;
    ps5_ki_tdsignal(tdA, 126);                                       /* the core's kick */
    CHECK(ts_calls == 1 && ts_last_td == tdA && ts_last_sig == 126);
    ps5_ki_tdsignal(tdB, 9);                                         /* another thread of the process, SIGKILL (proc_dead_sweep) */
    CHECK(ts_calls == 2 && ts_last_td == tdB && ts_last_sig == 9);
    ps5_ki_tdsignal(tdA, 1);
    ps5_ki_tdsignal(tdA, 128);
    CHECK(ts_calls == 4 && ts_last_sig == 128);
    LOCK_WORD(procP) = (unsigned long long)tdA | 1;                  /* MTX_RECURSED */
    ps5_ki_tdsignal(tdA, 10);
    LOCK_WORD(procP) = (unsigned long long)tdA | 2;                  /* MTX_CONTESTED */
    ps5_ki_tdsignal(tdA, 10);
    LOCK_WORD(procP) = (unsigned long long)tdA | 3;
    ps5_ki_tdsignal(tdA, 10);
    CHECK(ts_calls == 7);
    ts_calls = 0;
    LOCK_WORD(procP) = (unsigned long long)tdA;
    ps5_ki_tdsignal(tdA, 0);                                         /* out of range */
    ps5_ki_tdsignal(tdA, 129);
    ps5_ki_tdsignal(tdA, -1);
    ps5_ki_tdsignal(tdA, 0x10000001);
    ps5_ki_tdsignal(NULL, 10);
    CHECK(ts_calls == 0);
    LOCK_WORD(procP) = MTX_UNOWNED;                                  /* proc lock not held */
    ps5_ki_tdsignal(tdA, 10);
    LOCK_WORD(procP) = (unsigned long long)tdB;                      /* held by another thread */
    ps5_ki_tdsignal(tdA, 10);
    LOCK_WORD(procP) = (unsigned long long)tdB | 1;
    ps5_ki_tdsignal(tdA, 10);
    LOCK_WORD(procP) = 0;
    ps5_ki_tdsignal(tdA, 10);
    CHECK(ts_calls == 0);
    {
        unsigned char tdN[0x800];

        memset(tdN, 0, sizeof(tdN));                                 /* td without a proc */
        ps5_ki_tdsignal(tdN, 10);
        CHECK(ts_calls == 0);
    }
    ps5_host_curthread = tdB;                                        /* the lock owner decides, not the thread argument */
    LOCK_WORD(procP) = (unsigned long long)tdB;
    ps5_ki_tdsignal(tdA, 10);
    CHECK(ts_calls == 1 && ts_last_td == tdA);
    ps5_host_curthread = tdA;
    LOCK_WORD(procP) = MTX_UNOWNED;

    /* ---- stats ---- */
    ps5_ad_signal_stats(&st);
    CHECK(st.tdsignal_calls > 0 && st.tdsignal_refused == 10 && st.sigaction_calls > 100 && st.sigaction_refused == 14 && st.scratch_maps > 100);

    /* ---- install ---- */
    memset(&imp, 0, sizeof(imp));
    ps5_ad_signal_install(&imp);
    CHECK((void *)imp.tdsignal == (void *)ps5_ki_tdsignal && (void *)imp.kern_sigaction == (void *)ps5_ki_kern_sigaction);
    CHECK(imp.kern_wait6 == NULL && imp.fpugetregs == NULL);         /* nothing else touched */

    /* ---- bind: raw offsets are text + the documented constants ---- */
    {
        struct ps5_bases b;
        struct ps5_sig_scratch s = { m_map, m_unmap, NULL };

        reset_model();
        b.data = b.text = (unsigned long long)m_tdsignal - PS5_RAW_TDSIGNAL;
        ps5_ad_signal_bind(&b, &s);
        LOCK_WORD(procP) = (unsigned long long)tdA;
        ps5_ki_tdsignal(tdA, 14);
        CHECK(ts_calls == 1 && ts_last_sig == 14);
        LOCK_WORD(procP) = MTX_UNOWNED;
        b.data = b.text = (unsigned long long)m_sigaction - PS5_RAW_SIGACTION;
        ps5_ad_signal_bind(&b, NULL);                                /* no scratch: refuses with pointers, works without */
        CHECK(ps5_ki_kern_sigaction(tdA, 5, NULL, NULL, 0) == 0 && sigaction_calls == 1);
        CHECK(ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 0) == LKL_ENOSYS && sigaction_calls == 1);
        ps5_ad_signal_set_scratch(&s);
        CHECK(ps5_ki_kern_sigaction(tdA, 5, &act64[0], NULL, 0) != LKL_ENOSYS && sigaction_calls == 2);
    }

    CHECK(violations == 0);
    printf("ps5_ad_signal_host: %d checks, %d failures, %d violations\n", checks, failures, violations);
    return failures == 0 && violations == 0 ? 0 : 1;
}
