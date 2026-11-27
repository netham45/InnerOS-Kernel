/*
 * ps5_ad_thread2_host.c - host tests of core/target/ps5/ps5_ad_thread2.c against a scripted model of the Sony 10.60 entries it calls
 * (docs/ps5_ad/thread2.md): cpu_copy_thread 0xa50c70, thread_single 0xb89350, proc_set_cred 0x2f57a0, crhold 0x2f7590, crfree 0x2f57c0,
 * mtx_lock_flags_ 0x4eec40, mtx_unlock_flags_ 0x4ef1d0.  The model implements what the disassembly shows and counts every call that breaks a contract the
 * adapters are there to enforce (wrong layout, lock not held, wrong mode, double free); the test fails on any violation.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_thread2.h"
#include "ps5_bound_table.h"
#include "lkl_keep.h"

static int ring_lines;
static char last_line[256];
int lkl_printf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(last_line, sizeof(last_line), fmt, ap);
    va_end(ap);
    ring_lines++;
    return 0;
}
void *ps5_host_curthread;

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned char u8;

#define F64(b, o) (*(u64 *)((u8 *)(b) + (o)))
#define F32(b, o) (*(u32 *)((u8 *)(b) + (o)))

/* ---- the model: threads laid out as cpu_thread_alloc (0xa50ae0) does ---- */
#define KSTK_PAGES 2u
#define KSTK_BYTES (KSTK_PAGES << 14)
static u32 g_ext = 0x340;                                   /* cpu_max_ext_state_size (u32, 0x39f5f08) */
static u32 g_ext_rounded(void) { return (g_ext + 63u) & ~63u; }

struct mtd { u8 td[0x900] __attribute__((aligned(64))); u8 stack[KSTK_BYTES] __attribute__((aligned(16384))); };
static struct mtd T[6];         /* 0: the lkl thread (curthread), 1: td0 (parent), 2: td (new thread), 3: spare */

static u64 area_of(struct mtd *m) { return (u64)m->stack + KSTK_BYTES - g_ext_rounded(); }   /* A */
static u8 *pcb_of(struct mtd *m) { return (u8 *)F64(m->td, 0x3f8); }
static u8 *frame_of(struct mtd *m) { return (u8 *)F64(m->td, 0x460); }
static void make_td(struct mtd *m, void *proc)
{
    u64 a = area_of(m);

    memset(m->td, 0, sizeof(m->td));
    F64(m->td, 0x8) = (u64)proc;
    F64(m->td, 0x3f8) = a - 0x1c0;
    F64(m->td, 0x460) = a - 0x2d0;
    F64(m->td, 0x470) = (u64)m->stack;
    F32(m->td, 0x478) = KSTK_PAGES;
}

static u8 P[2][0x1000] __attribute__((aligned(64)));        /* 0: process of the lkl thread and of the siblings, 1: the stopped child */

struct mcred { u32 rc; u32 freed; u32 uid; u32 pad; } __attribute__((aligned(8)));
static struct mcred C[4];

static int violations;
static char order[64]; static int norder;
static void note(char c) { if (norder < 62) { order[norder++] = c; order[norder] = 0; } }
static int lock_opts_seen, lock_file_seen, lock_line_seen;

static void *cur(void) { return ps5_host_curthread; }

/* mtx_lock_flags_/mtx_unlock_flags_: word 4 = unowned, owner = thread | flags (0x4eec70-0x4eec7b, 0x4ef213-0x4ef223) */
static void m_lock(void *w, int opts, const char *file, int line)
{
    u64 *word = w;

    note('L');
    lock_opts_seen |= opts; lock_file_seen |= file != NULL; lock_line_seen |= line;
    if (*word != 4 || cur() == NULL) violations++;          /* the model has no contention: the stopped child's lock is free */
    else *word = (u64)cur();
}
static void m_unlock(void *w, int opts, const char *file, int line)
{
    u64 *word = w;

    note('U');
    lock_opts_seen |= opts; lock_file_seen |= file != NULL; lock_line_seen |= line;
    if ((*word & ~7ull) != (u64)cur()) violations++;
    else *word = 4;
}
static void *m_crhold(void *c)
{
    struct mcred *cr = c;

    note('H');
    if (cr->rc == 0 || cr->freed) violations++;
    cr->rc++;
    return c;
}
static void m_crfree(void *c)
{
    struct mcred *cr = c;

    note('F');
    if (cr == NULL || cr->rc == 0 || cr->freed) { violations++; return; }
    if (--cr->rc == 0) cr->freed = 1;
}
static void *m_proc_set_cred(void *p, void *newcred)        /* 0x2f57a0-0x2f57b8 */
{
    u64 *word = (u64 *)((u8 *)p + 0x148);
    void *old = (void *)F64(p, 0x40);

    note('S');
    if ((*word & ~7ull) != (u64)cur()) violations++;        /* the kernel's only caller holds p + 0x148 (0x55d73e-0x55d7c2) */
    F64(p, 0x40) = (u64)newcred;
    if (newcred) F32(p, 0x20c)++;
    return old;
}

static int c_copy_calls, c_single_calls;
static void *last_copy_td, *last_copy_td0;
static void m_cpu_copy_thread(void *tdv, void *td0v)       /* 0xa50c70-0xa50d5b */
{
    struct mtd *td = (struct mtd *)tdv, *td0 = (struct mtd *)td0v;
    u8 *pcb2, *pcb0;
    u32 sz = g_ext;                                         /* edx is NOT rounded: only the source address is (0xa50cb8-0xa50cd4) */

    note('C');
    c_copy_calls++;
    last_copy_td = tdv; last_copy_td0 = td0v;
    /* the contracts: both threads have the thread_alloc layout for the CURRENT ext size, else the copies below overrun */
    if (F64(td->td, 0x3f8) != area_of(td) - 0x1c0 || F64(td0->td, 0x3f8) != area_of(td0) - 0x1c0 ||
        F64(td->td, 0x460) != area_of(td) - 0x2d0 || F64(td0->td, 0x460) != area_of(td0) - 0x2d0) { violations++; return; }
    pcb2 = pcb_of(td); pcb0 = pcb_of(td0);
    memcpy(pcb2, pcb0, 0x1c0);                              /* bcopy(td0->td_pcb, pcb2, 0x1c0) */
    F32(pcb2, 0x100) &= 0xffffffe3u;                        /* pcb_flags &= ~0x1c */
    F64(pcb2, 0x148) = (u64)pcb2 + 0x1c0;                   /* pcb_save = pcb + 0x1c0 */
    memcpy((u8 *)(pcb2 + 0x1c0), (u8 *)area_of(td0), sz);   /* user FPU area of td0 -> pcb2 + 0x1c0 */
    F32(pcb2, 0x100) |= 1;
    memcpy(frame_of(td), frame_of(td0), 0x110);             /* td->td_frame = td0->td_frame */
    F64(frame_of(td), 0xf8) &= ~0x100ull;                   /* tf_rflags &= ~PSL_T */
    F64(pcb2, 0x18) = 0x2b1438; F64(pcb2, 0x20) = 0;        /* r12 = fork_return thunk, rbp = 0 */
    F64(pcb2, 0x28) = (u64)frame_of(td) - 8;                /* rsp */
    F64(pcb2, 0x30) = (u64)td;                              /* rbx = td */
    F64(pcb2, 0x38) = 0x2b0fd0;                             /* rip = fork_trampoline thunk */
    F32(td->td, 0x480) = 1;                                 /* md_spinlock_count */
    F64(td->td, 0x488) = 0x202;                             /* md_saved_flags */
}

static int single_mode_seen, single_result_force = -1;
static int m_thread_single(void *p, int mode)               /* 0xb89350-0xb89956 */
{
    u64 *word = (u64 *)((u8 *)p + 0x148);

    note('T');
    c_single_calls++;
    single_mode_seen = mode;
    if (mode != 1) violations++;
    if ((*word & ~7ull) != (u64)cur() || F64(cur(), 8) != (u64)p) violations++;
    if (single_result_force >= 0) return single_result_force;
    if (!(F32(p, 0xb0) & 0x80)) return 0;                   /* 0xb8937b-0xb89386: never threaded */
    if (F64(p, 0x398) != 0 && F64(p, 0x398) != (u64)cur()) return 1;   /* 0xb8938c-0xb893a1 */
    F32(p, 0xb0) |= 0x400 | 0x80000;
    F64(p, 0x398) = (u64)cur();
    F32(p, 0xb40) = 1;                                      /* the siblings exit (thread_suspend_check -> thread_exit) */
    F64(p, 0x398) = 0;                                      /* 0xb89424-0xb8942f: unthread */
    F32(p, 0xb0) &= 0xfff7fb7fu;
    F32(p, 0x334) = 0;                                      /* p_exitthreads drained */
    return 0;
}

static const struct ps5_ad_thread2_raw model = {
    m_cpu_copy_thread, m_thread_single, m_proc_set_cred, m_crhold, m_crfree, m_lock, m_unlock, &g_ext,
};

static void reset_log(void) { order[0] = 0; norder = 0; ring_lines = 0; last_line[0] = 0; }

static long kabi(const char *s, const char *f)
{
#define X(s_, f_, v) if (!strcmp(s, #s_) && !strcmp(f, #f_)) return v;
    PS5_BOUND_KABI_OFFSETS(X)
#undef X
    return -1;
}

int main(void)
{
    struct ps5_ad_thread2_stats st;
    struct ps5_ad_thread2_raw got;
    struct lkl_kimports imp;
    struct ps5_bases b;
    int i;

    /* ---- the constants against the generated survey table (kabi offsets) and the independently typed disassembly values ---- */
    CHECK(kabi("proc", "p_ucred") == PS5_T2_P_UCRED && PS5_T2_P_UCRED == 0x40);
    CHECK(kabi("proc", "p_mtx") + kabi("mtx", "mtx_lock") == PS5_T2_P_LOCK && PS5_T2_P_LOCK == 0x148);
    CHECK(kabi("thread", "td_ucred") == PS5_T2_TD_UCRED && PS5_T2_TD_UCRED == 0x140);
    CHECK(kabi("thread", "td_proc") == PS5_T2_TD_PROC && PS5_T2_TD_PROC == 0x8);
    CHECK(kabi("thread", "td_pcb") == PS5_T2_TD_PCB && PS5_T2_TD_PCB == 0x3f8);
    CHECK(kabi("thread", "td_frame") == PS5_T2_TD_FRAME && PS5_T2_TD_FRAME == 0x460);
    CHECK(kabi("thread", "td_kstack") == PS5_T2_TD_KSTACK && PS5_T2_TD_KSTACK == 0x470);
    CHECK(kabi("thread", "td_kstack_pages") == PS5_T2_TD_KSTACK_PAGES && PS5_T2_TD_KSTACK_PAGES == 0x478);
#define X(s_, v) if (!strcmp(#s_, "trapframe")) CHECK((v) == PS5_T2_FRAME_BELOW_PCB);
    PS5_BOUND_KABI_SIZES(X)
#undef X
    CHECK(PS5_T2_PCB_SIZE == 0x1c0 && PS5_T2_PAGE_SHIFT == 14 && PS5_T2_FPU_ALIGN == 64 && PS5_T2_SINGLE_EXIT == 1 && PS5_T2_EINVAL == 22);
    CHECK(PS5_T2_MTX_FLAGS == 7);
    /* the raw entries the bound table carries for the three imports are the ones the adapters call */
#define X(f_, sp, off, v, ad) if (!strcmp(#f_, "cpu_copy_thread")) CHECK((off) == 0xa50c70ull && PS5_RAW_CPU_COPY_THREAD == (off)); \
    if (!strcmp(#f_, "thread_single")) CHECK((off) == 0xb89350ull && PS5_RAW_THREAD_SINGLE == (off)); \
    if (!strcmp(#f_, "endpoint_cred_set")) CHECK((off) == 0x2f57a0ull && PS5_RAW_PROC_SET_CRED == (off)); \
    if (!strcmp(#f_, "crhold")) CHECK((off) == 0x2f7590ull && PS5_RAW_CRHOLD == (off)); \
    if (!strcmp(#f_, "crfree")) CHECK((off) == 0x2f57c0ull && PS5_RAW_CRFREE == (off)); \
    if (!strcmp(#f_, "mtx_lock_flags_")) CHECK((off) == 0x4eec40ull && PS5_RAW_MTX_LOCK == (off)); \
    if (!strcmp(#f_, "mtx_unlock_flags_")) CHECK((off) == 0x4ef1d0ull && PS5_RAW_MTX_UNLOCK == (off));
    PS5_BOUND_KIMPORTS(X)
#undef X
    CHECK(PS5_RAW_EXT_STATE_SIZE == 0x39f5f08ull);

    /* ---- bind: text + raw offset, one data word ---- */
    b.text = 0x10000000ull; b.data = b.text;
    ps5_ad_thread2_bind(&b);
    ps5_ad_thread2_get_raw(&got);
    CHECK((u64)got.cpu_copy_thread == b.text + 0xa50c70ull);
    CHECK((u64)got.thread_single == b.text + 0xb89350ull);
    CHECK((u64)got.proc_set_cred == b.text + 0x2f57a0ull);
    CHECK((u64)got.crhold == b.text + 0x2f7590ull);
    CHECK((u64)got.crfree == b.text + 0x2f57c0ull);
    CHECK((u64)got.mtx_lock == b.text + 0x4eec40ull);
    CHECK((u64)got.mtx_unlock == b.text + 0x4ef1d0ull);
    CHECK((u64)got.ext_state_size == b.text + 0x39f5f08ull);
    ps5_ad_thread2_bind_raw(&model);

    /* ---- install ---- */
    memset(&imp, 0, sizeof(imp));
    ps5_ad_thread2_install(&imp);
    CHECK((void *)imp.cpu_copy_thread == (void *)ps5_ki_cpu_copy_thread);
    CHECK((void *)imp.thread_single == (void *)ps5_ki_thread_single);
    CHECK((void *)imp.endpoint_cred_set == (void *)ps5_ki_endpoint_cred_set);
    CHECK(imp.crhold == NULL && imp.fork1 == NULL);                     /* nothing else is touched */

    /* ================= cpu_copy_thread ================= */
    make_td(&T[0], P[0]); make_td(&T[1], P[0]); make_td(&T[2], P[0]); make_td(&T[3], P[0]);
    ps5_host_curthread = T[0].td;
    for (i = 0; i < 0x1c0; i++) pcb_of(&T[1])[i] = (u8)(0x10 + i);
    F32(pcb_of(&T[1]), 0x100) = 0xffffffffu;                            /* flags: FPU bits must be rewritten */
    F64(pcb_of(&T[1]), 0x148) = 0xdeadbeef;
    for (i = 0; i < (int)g_ext_rounded(); i++) ((u8 *)area_of(&T[1]))[i] = (u8)(0x55 ^ i);
    for (i = 0; i < 0x110; i++) frame_of(&T[1])[i] = (u8)(0x80 + i);
    F64(frame_of(&T[1]), 0xf8) = 0x346;                                 /* rflags with PSL_T */
    memset(pcb_of(&T[2]), 0, 0x1c0); memset((u8 *)area_of(&T[2]), 0, g_ext_rounded()); memset(frame_of(&T[2]), 0, 0x110);
    reset_log();
    ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
    CHECK(c_copy_calls == 1 && last_copy_td == T[2].td && last_copy_td0 == T[1].td && ring_lines == 0 && !strcmp(order, "C"));
    CHECK(memcmp(pcb_of(&T[2]), pcb_of(&T[1]), 0x18) == 0 && memcmp(pcb_of(&T[2]) + 0x40, pcb_of(&T[1]) + 0x40, 0xc0) == 0);    /* copied, outside the fields the entry rewrites */
    CHECK(F32(pcb_of(&T[2]), 0x100) == ((0xffffffffu & 0xffffffe3u) | 1));
    CHECK(F64(pcb_of(&T[2]), 0x148) == (u64)pcb_of(&T[2]) + 0x1c0);
    CHECK(memcmp((u8 *)area_of(&T[2]), (u8 *)area_of(&T[1]), g_ext) == 0);
    CHECK((u64)pcb_of(&T[2]) + 0x1c0 == area_of(&T[2]));                /* the FPU area the entry fills is the thread's own */
    CHECK(memcmp(frame_of(&T[2]), frame_of(&T[1]), 0xf8) == 0 && F64(frame_of(&T[2]), 0xf8) == (0x346 & ~0x100ull));
    CHECK(F64(pcb_of(&T[2]), 0x28) == (u64)frame_of(&T[2]) - 8 && F64(pcb_of(&T[2]), 0x30) == (u64)T[2].td && F64(pcb_of(&T[2]), 0x38) == 0x2b0fd0);
    CHECK(F32(T[2].td, 0x480) == 1 && F64(T[2].td, 0x488) == 0x202);
    CHECK(F64(pcb_of(&T[1]), 0x148) == 0xdeadbeef);                     /* td0 untouched */
    CHECK(violations == 0);
    /* refusals: nothing reaches the entry, one ring line each */
    {
        struct { const char *what; void *a, *b; } bad[3];
        int nbad = 0, calls = c_copy_calls;

        bad[nbad].what = "null td"; bad[nbad].a = NULL; bad[nbad++].b = T[1].td;
        bad[nbad].what = "null td0"; bad[nbad].a = T[2].td; bad[nbad++].b = NULL;
        bad[nbad].what = "td == td0"; bad[nbad].a = T[1].td; bad[nbad++].b = T[1].td;
        for (i = 0; i < nbad; i++) {
            reset_log();
            ps5_ki_cpu_copy_thread(bad[i].a, bad[i].b);
            CHECK(c_copy_calls == calls && ring_lines == 1 && strstr(last_line, "cpu_copy_thread refused") != NULL);
        }
        {   /* layout violations of td and of td0, one field at a time (pcb, frame, kstack, pages) */
            static const struct { u32 off; u64 delta; } fld[] = { { 0x3f8, 0x10 }, { 0x460, 0x10 }, { 0x460, (u64)-0x110 }, { 0x470, 0x4000 }, { 0x3f8, (u64)-0x1c0 } };
            int k, which;

            for (which = 0; which < 2; which++)
                for (k = 0; k < (int)(sizeof(fld) / sizeof(fld[0])); k++) {
                    struct mtd *m = which ? &T[1] : &T[2];
                    u64 save = F64(m->td, fld[k].off);

                    F64(m->td, fld[k].off) = save + fld[k].delta;
                    reset_log();
                    ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
                    CHECK(c_copy_calls == calls && ring_lines == 1);
                    F64(m->td, fld[k].off) = save;
                }
            for (which = 0; which < 2; which++) {                       /* zero pages, wrong page count */
                struct mtd *m = which ? &T[1] : &T[2];
                u32 save = F32(m->td, 0x478);

                F32(m->td, 0x478) = 0;
                reset_log(); ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
                CHECK(c_copy_calls == calls && ring_lines == 1);
                F32(m->td, 0x478) = 3;
                reset_log(); ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
                CHECK(c_copy_calls == calls && ring_lines == 1);
                F32(m->td, 0x478) = save;
            }
            for (which = 0; which < 2; which++) {                       /* a thread whose layout is consistent but has no kernel stack pages: the pcb would lie below the stack */
                struct mtd *m = which ? &T[1] : &T[2];
                u8 save[0x900];
                u64 ks = (u64)m->stack, a0 = ks - g_ext_rounded();

                memcpy(save, m->td, sizeof(save));
                F32(m->td, 0x478) = 0; F64(m->td, 0x3f8) = a0 - 0x1c0; F64(m->td, 0x460) = a0 - 0x2d0;
                reset_log(); ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
                CHECK(c_copy_calls == calls && ring_lines == 1);
                memcpy(m->td, save, sizeof(save));
            }
            /* cpu_max_ext_state_size changed under the threads: the area A moves, the layout no longer matches */
            g_ext = 0x400;
            reset_log(); ps5_ki_cpu_copy_thread(T[2].td, T[1].td);
            CHECK(c_copy_calls == calls && ring_lines == 1);
            g_ext = 0x340;
        }
        reset_log();
        ps5_ki_cpu_copy_thread(T[2].td, T[1].td);                       /* and the intact pair still goes through */
        CHECK(c_copy_calls == calls + 1 && ring_lines == 0);
    }
    /* a round-up case: ext size 0x341 rounds to 0x380 on both sides of the model and the adapter */
    g_ext = 0x341;
    make_td(&T[4], P[0]); make_td(&T[5], P[0]);
    reset_log(); ps5_ki_cpu_copy_thread(T[5].td, T[4].td);
    CHECK(c_copy_calls == 3 && ring_lines == 0 && (u64)pcb_of(&T[5]) + 0x1c0 == area_of(&T[5]) && (area_of(&T[5]) & 63) == 0);
    g_ext = 0x340;
    CHECK(violations == 0);

    /* ================= thread_single ================= */
    make_td(&T[0], P[0]); make_td(&T[1], P[0]); make_td(&T[2], P[0]);
    ps5_host_curthread = T[0].td;
    memset(P[0], 0, sizeof(P[0]));
    F32(P[0], 0xb0) = 0x80 | 0x1000;                                    /* P_HADTHREADS + an unrelated bit */
    F32(P[0], 0xb40) = 3;                                               /* three threads */
    F32(P[0], 0x334) = 2;
    F64(P[0], 0x148) = (u64)T[0].td;                                    /* held by curthread */
    reset_log();
    CHECK(ps5_ki_thread_single(P[0], 1) == 0);
    CHECK(c_single_calls == 1 && single_mode_seen == 1 && !strcmp(order, "T") && ring_lines == 0);
    CHECK(F32(P[0], 0xb40) == 1 && F32(P[0], 0xb0) == 0x1000 && F64(P[0], 0x398) == 0 && F32(P[0], 0x334) == 0);
    CHECK(F64(P[0], 0x148) == (u64)T[0].td);                            /* the lock is still held on return */
    CHECK(ps5_ki_thread_single(P[0], 1) == 0 && c_single_calls == 2);   /* never threaded now: 0 */
    /* the raw answer is passed through */
    F32(P[0], 0xb0) |= 0x80; F64(P[0], 0x398) = (u64)T[3].td;
    CHECK(ps5_ki_thread_single(P[0], 1) == 1 && c_single_calls == 3);   /* someone else is single-threading */
    F64(P[0], 0x398) = 0;
    single_result_force = 7;
    CHECK(ps5_ki_thread_single(P[0], 1) == 7);                          /* no normalisation of what the entry answers */
    single_result_force = -1;
    {
        int calls = c_single_calls, mode;

        for (mode = -1; mode <= 4; mode++) {
            if (mode == 1) continue;
            reset_log();
            CHECK(ps5_ki_thread_single(P[0], mode) == 1 && c_single_calls == calls && ring_lines == 1 && strstr(last_line, "thread_single refused") != NULL);
        }
        reset_log();
        CHECK(ps5_ki_thread_single(NULL, 1) == 1 && c_single_calls == calls && ring_lines == 1);
        F64(P[0], 0x148) = 4;                                           /* lock free */
        reset_log();
        CHECK(ps5_ki_thread_single(P[0], 1) == 1 && c_single_calls == calls && ring_lines == 1);
        F64(P[0], 0x148) = (u64)T[3].td;                                /* lock held by another thread */
        reset_log();
        CHECK(ps5_ki_thread_single(P[0], 1) == 1 && c_single_calls == calls && ring_lines == 1);
        F64(P[0], 0x148) = (u64)T[0].td | 2;                            /* held by curthread, MTX_CONTESTED set: still held */
        F32(P[0], 0xb0) = 0x80;
        reset_log();
        CHECK(ps5_ki_thread_single(P[0], 1) == 0 && c_single_calls == calls + 1 && ring_lines == 0);
        F64(P[0], 0x148) = (u64)T[0].td | 1;                            /* recursed */
        CHECK(ps5_ki_thread_single(P[0], 1) == 0 && c_single_calls == calls + 2);
        F64(P[0], 0x148) = (u64)T[0].td;
        F64(T[0].td, 8) = (u64)P[1];                                    /* curthread belongs to another process */
        reset_log();
        CHECK(ps5_ki_thread_single(P[0], 1) == 1 && c_single_calls == calls + 2 && ring_lines == 1);
        F64(T[0].td, 8) = (u64)P[0];
        ps5_host_curthread = NULL;                                      /* no curthread */
        reset_log();
        CHECK(ps5_ki_thread_single(P[0], 1) == 1 && c_single_calls == calls + 2 && ring_lines == 1);
        ps5_host_curthread = T[0].td;
    }
    CHECK(violations == 0);

    /* ================= endpoint_cred_set ================= */
    memset(P[1], 0, sizeof(P[1])); make_td(&T[3], P[1]);
    memset(C, 0, sizeof(C));
    C[0].rc = 2; C[0].uid = 11;                                         /* the fork child's inherited credential: one reference of p_ucred, one of td_ucred */
    C[1].rc = 1; C[1].uid = 0;                                          /* the core's credential (proc_g.cred) */
    F64(P[1], 0x40) = (u64)&C[0];
    F64(T[3].td, 0x140) = (u64)&C[0];
    F64(P[1], 0x148) = 4;                                               /* unowned */
    F32(P[1], 0x20c) = 5;
    F32(T[3].td, 0x418) = 5;
    F64(T[3].td, 0x148) = 0x1234;                                       /* the other thread credential object: untouched */
    reset_log();
    CHECK(ps5_ki_endpoint_cred_set(P[1], T[3].td, &C[1]) == 0);
    CHECK(!strcmp(order, "LHSHUFF"));                                   /* lock, crhold, proc_set_cred, crhold, unlock, crfree(td old), crfree(p old) */
    CHECK(F64(P[1], 0x40) == (u64)&C[1] && F64(T[3].td, 0x140) == (u64)&C[1]);
    CHECK(C[1].rc == 3 && C[0].rc == 0 && C[0].freed == 1);             /* core + proc + thread; both old references dropped */
    CHECK(F64(P[1], 0x148) == 4);                                       /* unlocked */
    CHECK(F32(P[1], 0x20c) == 6 && F32(T[3].td, 0x418) == 5);           /* generation bumped by proc_set_cred, the thread's left to userret */
    CHECK(F64(T[3].td, 0x148) == 0x1234);
    CHECK(lock_opts_seen == 0 && lock_file_seen == 0 && lock_line_seen == 0);
    CHECK(ring_lines == 0 && violations == 0);
    /* thread cred and process cred were different objects (old p cred and old td cred each lose one reference) */
    memset(C, 0, sizeof(C));
    C[0].rc = 1; C[2].rc = 1; C[1].rc = 1;
    F64(P[1], 0x40) = (u64)&C[0]; F64(T[3].td, 0x140) = (u64)&C[2];
    reset_log();
    CHECK(ps5_ki_endpoint_cred_set(P[1], T[3].td, &C[1]) == 0);
    CHECK(C[0].freed == 1 && C[2].freed == 1 && C[1].rc == 3 && violations == 0);
    /* NULL old credentials are skipped, not freed */
    F64(P[1], 0x40) = 0; F64(T[3].td, 0x140) = 0; C[1].rc = 1;
    reset_log();
    CHECK(ps5_ki_endpoint_cred_set(P[1], T[3].td, &C[1]) == 0 && !strcmp(order, "LHSHU") && C[1].rc == 3 && violations == 0);
    {
        int calls;

        ps5_ad_thread2_stats(&st);
        calls = (int)st.cred_calls;
        F64(P[1], 0x40) = (u64)&C[2]; F64(T[3].td, 0x140) = (u64)&C[2]; C[2].rc = 2; C[2].freed = 0;
        reset_log();
        CHECK(ps5_ki_endpoint_cred_set(NULL, T[3].td, &C[1]) == PS5_T2_EINVAL && ring_lines == 1);
        CHECK(ps5_ki_endpoint_cred_set(P[1], NULL, &C[1]) == PS5_T2_EINVAL && ring_lines == 2);
        CHECK(ps5_ki_endpoint_cred_set(P[1], T[3].td, NULL) == PS5_T2_EINVAL && ring_lines == 3);
        CHECK(ps5_ki_endpoint_cred_set(P[0], T[3].td, &C[1]) == PS5_T2_EINVAL && ring_lines == 4);   /* td is not a thread of p */
        ps5_host_curthread = T[3].td;
        CHECK(ps5_ki_endpoint_cred_set(P[1], T[3].td, &C[1]) == PS5_T2_EINVAL && ring_lines == 5);   /* td is running */
        ps5_host_curthread = T[0].td;
        CHECK(F64(P[1], 0x40) == (u64)&C[2] && F64(T[3].td, 0x140) == (u64)&C[2] && C[2].rc == 2 && F64(P[1], 0x148) == 4);   /* nothing was touched */
        ps5_ad_thread2_stats(&st);
        CHECK((int)st.cred_calls == calls && strstr(last_line, "endpoint_cred_set refused") != NULL);
    }
    CHECK(violations == 0);

    /* ---- counters ---- */
    ps5_ad_thread2_stats(&st);
    CHECK(st.copy_calls == 3 && st.copy_refused == 3 + 10 + 4 + 2 + 1);   /* null/null/same, 5 fields x 2 threads, pages 0 and 3 x 2 threads, consistent zero-page layout x 2, ext size moved */
    CHECK(st.single_calls == 6 && st.single_refused == 5 + 1 + 1 + 1 + 1 + 1);   /* modes -1 0 2 3 4 (5), NULL p, lock free, lock other, other process, no curthread */
    CHECK(st.cred_calls == 3 && st.cred_refused == 5);
    CHECK(violations == 0);

    printf("ps5_ad_thread2_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
