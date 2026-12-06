/*
 * ps5_ad_thread1_host.c - host test of core/target/ps5/ps5_ad_thread1.c against a scripted model of the Sony 10.60 thread entries
 * (docs/ps5_ad/thread1.md).  The model enforces the contracts proven from kernel_1060.bin and counts every violation:
 *   thread_alloc 0xb88bb0 / thread_alloc_charged 0xb88c20: 16 KiB-unit page count clamped like vm_thread_new, stale td_pflags in a recycled zone item,
 *       the charged variant bills the CURRENT process's uid word (proc+0x5c4) and answers td / NULL / -1;
 *   thread_free 0xb88b10: needs td_proc (a NULL td_proc is a fault), the thread must not be linked, uncharges td_proc's uid unless TDP_KTHREAD;
 *   thread_link 0xb881d0: proc lock (p+0x148 word) owned by the current thread, thread not linked twice, p_numthreads++ and td_state = 0;
 *   thread_cow_get 0xb88d50: both source references present, references taken;
 *   thread_lock_flags_ 0x4efaf0: non-recursive spin lock on *td->td_lock (word +0x18, unowned 4, owner = curthread).
 * Run through tests/ps5_ad_thread1_host.py (which also mutates the adapter and demands that this test fails).
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_thread1.h"
#include "ps5_fw.h"
#include "ps5_fw_golden.h"
#define PS5_TH1_TD_PROC ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)
#define PS5_TH1_TD_PFLAGS ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PFLAGS)
#define PS5_TH1_TDP_KTHREAD ps5_fw(PS5_FW_PS5_CONST_TH1_TDP_KTHREAD)
#define PS5_TH1_PROC_NUMTHREADS ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_NUMTHREADS)
#define PS5_TH1_PROC_UIDCHARGE ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_UIDCHARGE)
#define PS5_TH1_PROC_INFO ps5_fw(PS5_FW_PS5_OFF_TH1_PROC_INFO)
#define PS5_TH1_INFO_TYPE ps5_fw(PS5_FW_PS5_OFF_PROC_INFO_TYPE)
#define PS5_TH1_INFO_TYPE_SPECIAL ps5_fw(PS5_FW_PS5_CONST_TH1_INFO_TYPE_SPECIAL)
#define PS5_TH1_EPROCLIM ((int)ps5_fw(PS5_FW_PS5_CONST_TH1_EPROCLIM))
#include "lkl_keep.h"

static int checks, failures, printed;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int lkl_printf(const char *fmt, ...) { (void)fmt; printed++; return 0; }
void *ps5_host_curthread;

/* ---- the model ---- */
#define TD_BYTES   0x800
#define PROC_BYTES 0xc00
#define NTD        12
#define STALE_PFLAGS PS5_TH1_TDP_KTHREAD
static unsigned char tds[NTD][TD_BYTES] __attribute__((aligned(16)));
static unsigned char procs[4][PROC_BYTES] __attribute__((aligned(16)));
static unsigned char td_locks[4][0x20] __attribute__((aligned(16)));   /* struct mtx, lock word at +0x18 */
#define PA (procs[0])        /* the creator's endpoint process, uid word 0xffffffff (not charged yet) */
#define PB (procs[1])        /* same uid word as PA (the thread group's own process: a second process of the same uid) */
#define PC (procs[2])        /* a different uid */
#define PD (procs[3])        /* a process whose info object has the special type: Sony's charge routines take their special path (global cap, panic stub) */
#define CURTD (tds[NTD - 1]) /* the calling thread: td_proc = PA */
static unsigned char info_special[0x80], info_plain[0x80];

static int slot_live[NTD], slot_linked[NTD], slot_charged[NTD], slot_pages[NTD];
static unsigned uid_count[4];               /* per-uid thread charge, uid keys 0xffffffff, 1001 */
static unsigned uid_keys[4] = { 0xffffffffu, 1001, 0, 0 };
static int max_threads = 512;
static int violations, underflows;
static int n_alloc, n_alloc_charged, n_free, n_link, n_cow, n_lock;
static int last_pages, last_lock_opts, last_lock_line; static const char *last_lock_file; static void *last_lock_td;
static void *last_link_td, *last_link_p, *last_cow_new, *last_cow_src, *last_free_td;
static int next_slot, fail_nomem, fail_charge, stale_pflags = 1;
static int cred_refs, limit_refs;
static unsigned char the_cred[0x40], the_limit[0x100];

#define U32(base, off) (*(unsigned *)((unsigned char *)(base) + (off)))
#define PTR(base, off) (*(void **)((unsigned char *)(base) + (off)))
#define I32(base, off) (*(int *)((unsigned char *)(base) + (off)))
static struct ps5_thread1_stats stat_base;
static struct ps5_thread1_stats stat_now(void) { struct ps5_thread1_stats s; ps5_ad_thread1_stats(&s); return s; }
#define STAT(f) (stat_now().f - stat_base.f)      /* counter movement since the last setup() */

static int idx_of(void *td)
{
    unsigned char *c = td;

    if (c < &tds[0][0] || c >= &tds[NTD - 1][0] || (size_t)(c - &tds[0][0]) % TD_BYTES) return -1;
    return (int)((size_t)(c - &tds[0][0]) / TD_BYTES);
}
static unsigned *uid_slot(unsigned uid)
{
    int i;

    for (i = 0; i < 2; i++)
        if (uid_keys[i] == uid) return &uid_count[i];
    violations++;
    return &uid_count[3];
}
static void charge(unsigned uid, int d)
{
    unsigned *c = uid_slot(uid);

    if (d > 0) (*c)++;
    else if (*c == 0) underflows++;         /* 0x5caa4c-0x5caa53: Sony clamps at 0; the model records that a credit had no charge behind it */
    else (*c)--;
}
static int clamp_pages(int pages)           /* vm_thread_new 0x560836-0x56084b */
{
    if (pages <= 1) return 8;               /* kstack_pages default, any fixed model value */
    return pages < 0x20 ? pages : 0x20;
}
static int is_special(void *p)                /* 0x5ca5cd-0x5ca5e3 / 0x5caa63-0x5caa79: [p+0x578] != NULL and [[p+0x578]+0x60] == 0x2000100 */
{
    void *info = PTR(p, 0x578);

    return info != NULL && U32(info, 0x60) == 0x2000100u;
}
static void *take(int pages, int charged_flag)
{
    int i = next_slot++ % (NTD - 1);

    if (slot_live[i]) { violations++; return NULL; }
    memset(tds[i], 0xA5, TD_BYTES);
    PTR(tds[i], PS5_TH1_TD_PROC) = NULL;                                    /* an unattached zone item: thread_alloc never assigns td_proc */
    U32(tds[i], 0x400) = 0;                                                 /* thread_ctor: TDS_INACTIVE */
    U32(tds[i], PS5_TH1_TD_PFLAGS) = stale_pflags ? STALE_PFLAGS : 0;
    PTR(tds[i], 0) = td_locks[0];                                           /* td_lock: some spin mutex (sched lock) */
    slot_live[i] = 1; slot_linked[i] = 0; slot_charged[i] = charged_flag; slot_pages[i] = clamp_pages(pages);
    return tds[i];
}
static void *m_alloc(int pages)
{
    n_alloc++; last_pages = pages;
    if (fail_nomem) return NULL;
    return take(pages, 0);
}
static void *m_alloc_charged(int pages)
{
    void *cur = ps5_host_curthread, *curp = cur ? PTR(cur, PS5_TH1_TD_PROC) : NULL;
    void *td;

    n_alloc_charged++; last_pages = pages;
    if (curp == NULL) { violations++; return NULL; }
    if (is_special(curp)) { violations++; return NULL; }                  /* the special path: the adapter must never get here */
    if (fail_charge) return (void *)-1;                                     /* 0x5ca470 refused: no thread, nothing charged */
    if (fail_nomem) return NULL;                                            /* charge undone on the vm_thread_new failure path (0xb88cb4-0xb88cc4) */
    td = take(pages, 1);
    if (td) charge(U32(curp, PS5_TH1_PROC_UIDCHARGE), 1);
    return td;
}
static void m_free(void *td)
{
    int i = idx_of(td);
    void *p;

    n_free++; last_free_td = td;
    if (i < 0 || !slot_live[i]) { violations++; return; }                   /* double free / not a thread */
    p = PTR(td, PS5_TH1_TD_PROC);
    if (p == NULL) { violations++; return; }                                /* 0xb88b71: [NULL + 0x5c4] faults */
    if (slot_linked[i]) violations++;                                       /* still on its process's list */
    if (!(U32(td, PS5_TH1_TD_PFLAGS) & PS5_TH1_TDP_KTHREAD) && is_special(p)) { violations++; return; }
    if (!(U32(td, PS5_TH1_TD_PFLAGS) & PS5_TH1_TDP_KTHREAD))
        charge(U32(p, PS5_TH1_PROC_UIDCHARGE), -1);                         /* 0xb88b7d-0xb88b9e */
    slot_live[i] = 0;
}
/* the proc lock word p+0x148 (p_mtx 0x130 + mtx_lock 0x18, docs) must hold the calling thread */
static void m_link(void *td, void *p)
{
    int i = idx_of(td);

    n_link++; last_link_td = td; last_link_p = p;
    if (i < 0 || !slot_live[i] || slot_linked[i]) violations++;
    if (*(void **)((unsigned char *)p + 0x148) != ps5_host_curthread) violations++;
    if (i >= 0) slot_linked[i] = 1;
    U32(td, 0x400) = 0; PTR(td, PS5_TH1_TD_PROC) = p; U32(td, 0xe4) = 4;
    I32(p, PS5_TH1_PROC_NUMTHREADS)++;
}
static void m_cow_get(void *n, void *o)
{
    n_cow++; last_cow_new = n; last_cow_src = o;
    if (PTR(o, 0x140) == NULL || PTR(o, 0x148) == NULL) { violations++; return; }
    PTR(n, 0x140) = PTR(o, 0x140); cred_refs++;
    PTR(n, 0x148) = PTR(o, 0x148); limit_refs++;
    U32(n, 0x418) = U32(o, 0x418);
}
static void m_lock(void *td, int opts, const char *file, int line)
{
    unsigned char *m = PTR(td, 0);

    n_lock++; last_lock_td = td; last_lock_opts = opts; last_lock_file = file; last_lock_line = line;
    if (*(void **)(m + 0x18) != (void *)4) { violations++; return; }       /* held already: a spin lock is not recursive here (self-deadlock) */
    *(void **)(m + 0x18) = ps5_host_curthread;
}
static void unlock_word(void *lockword) { *(void **)lockword = (void *)4; }   /* the already-bound raw __mtx_unlock_spin_flags, not part of this package */

static void bind(void)
{
    struct ps5_thread1_raw r = { m_alloc, m_alloc_charged, m_free, m_link, m_cow_get, m_lock, &max_threads };

    ps5_ad_thread1_set_raw(&r);
}

static void setup(void)
{
    int i;

    memset(tds, 0, sizeof(tds)); memset(procs, 0, sizeof(procs)); memset(td_locks, 0, sizeof(td_locks));
    memset(slot_live, 0, sizeof(slot_live)); memset(slot_linked, 0, sizeof(slot_linked)); memset(slot_charged, 0, sizeof(slot_charged));
    memset(uid_count, 0, sizeof(uid_count));
    for (i = 0; i < 4; i++) *(void **)(td_locks[i] + 0x18) = (void *)4;
    U32(PA, PS5_TH1_PROC_UIDCHARGE) = 0xffffffffu;
    U32(PB, PS5_TH1_PROC_UIDCHARGE) = 0xffffffffu;
    U32(PC, PS5_TH1_PROC_UIDCHARGE) = 1001;
    U32(PD, PS5_TH1_PROC_UIDCHARGE) = 0xffffffffu;
    U32(info_special, PS5_TH1_INFO_TYPE) = PS5_TH1_INFO_TYPE_SPECIAL; PTR(PD, PS5_TH1_PROC_INFO) = info_special;
    U32(info_plain, PS5_TH1_INFO_TYPE) = 0x1234u; PTR(PB, PS5_TH1_PROC_INFO) = info_plain;
    I32(PA, PS5_TH1_PROC_NUMTHREADS) = 1;
    PTR(CURTD, PS5_TH1_TD_PROC) = PA;
    PTR(CURTD, 0x140) = the_cred; PTR(CURTD, 0x148) = the_limit; U32(CURTD, 0x418) = 77;
    PTR(CURTD, 0) = td_locks[1];
    ps5_host_curthread = CURTD;
    violations = underflows = 0;
    ps5_ad_thread1_stats(&stat_base);
    n_alloc = n_alloc_charged = n_free = n_link = n_cow = n_lock = 0;
    next_slot = 0; fail_nomem = fail_charge = 0; stale_pflags = 1; max_threads = 512; cred_refs = limit_refs = 0;
    last_pages = -12345;
}

int main(void)
{
    struct lkl_kimports imp;
    void *td = NULL, *t2 = NULL;
    int r, before_print;
    if (ps5_fw_bind_golden() != 0) return 2;

    /* ---- the proven constants, independent of the header's macros (a drifted macro would be followed by this model) ---- */
    CHECK(PS5_TH1_TD_PROC == 0x8 && PS5_TH1_TD_PFLAGS == 0xec && PS5_TH1_TDP_KTHREAD == 0x200000u);
    CHECK(PS5_TH1_PROC_NUMTHREADS == 0xb40 && PS5_TH1_PROC_UIDCHARGE == 0x5c4 && PS5_TH1_EPROCLIM == 67);
    CHECK(ps5_fw(PS5_FW_KIMPORTS_THREAD_ALLOC) == 0xb88bb0ull &&
          ps5_fw(PS5_FW_KIMPORTS_KERN_THR_ALLOC) == 0xb88c20ull &&
          ps5_fw(PS5_FW_KIMPORTS_THREAD_FREE) == 0xb88b10ull);
    CHECK(ps5_fw(PS5_FW_KIMPORTS_THREAD_LINK) == 0xb881d0ull &&
          ps5_fw(PS5_FW_KIMPORTS_THREAD_COW_GET) == 0xb88d50ull &&
          ps5_fw(PS5_FW_KIMPORTS_THREAD_LOCK_FLAGS_) == 0x4efaf0ull);
    CHECK(ps5_fw(PS5_FW_PS5_DATA_TH1_MAX_THREADS) == 0x1a9e1b8ull);
    CHECK(PS5_TH1_PROC_INFO == 0x578 && PS5_TH1_INFO_TYPE == 0x60 && PS5_TH1_INFO_TYPE_SPECIAL == 0x2000100u);
    {   /* bind: every entry is text base + raw offset; the data word is the same base (KNOWN_FACTS 55: data == text) */
        struct ps5_bases b = { 0xffffffff82200000ull, 0xffffffff82200000ull };
        const struct ps5_thread1_raw *g;

        ps5_ad_thread1_bind(&b);
        g = ps5_ad_thread1_raw_get();
        CHECK((ps5_u64)g->thread_alloc == ps5_fw_text(PS5_FW_KIMPORTS_THREAD_ALLOC, &b) &&
              (ps5_u64)g->thread_alloc_charged == ps5_fw_text(PS5_FW_KIMPORTS_KERN_THR_ALLOC, &b));
        CHECK((ps5_u64)g->thread_free == ps5_fw_text(PS5_FW_KIMPORTS_THREAD_FREE, &b) &&
              (ps5_u64)g->thread_link == ps5_fw_text(PS5_FW_KIMPORTS_THREAD_LINK, &b));
        CHECK((ps5_u64)g->thread_cow_get == ps5_fw_text(PS5_FW_KIMPORTS_THREAD_COW_GET, &b) &&
              (ps5_u64)g->thread_lock_flags == ps5_fw_text(PS5_FW_KIMPORTS_THREAD_LOCK_FLAGS_, &b));
        CHECK((ps5_u64)g->max_threads_per_proc == ps5_fw_text(PS5_FW_PS5_DATA_TH1_MAX_THREADS, &b));
    }
    bind();

    /* ---- install: the six slots hold the adapters and nothing else is touched ---- */
    memset(&imp, 0, sizeof(imp));
    ps5_ad_thread1_install(&imp);
    CHECK((void *)imp.thread_alloc == (void *)ps5_ki_thread_alloc && (void *)imp.thread_free == (void *)ps5_ki_thread_free);
    CHECK((void *)imp.thread_link == (void *)ps5_ki_thread_link && (void *)imp.kern_thr_alloc == (void *)ps5_ki_kern_thr_alloc);
    CHECK((void *)imp.thread_lock_flags_ == (void *)ps5_ki_thread_lock_flags_ && (void *)imp.thread_cow_get == (void *)ps5_ki_thread_cow_get);
    CHECK(imp.fork1 == NULL && imp.thread_cow_free == NULL && imp.tidhash_add == NULL && imp.mtx_unlock_spin_flags_ == NULL);

    /* ---- kern_thr_alloc: success path ---- */
    setup();
    r = ps5_ki_kern_thr_alloc(PA, 0, &td);
    CHECK(r == 0 && td != NULL && idx_of(td) >= 0);
    CHECK(n_alloc_charged == 1 && n_alloc == 0);                            /* the CHARGED Sony allocator, like thread_create */
    CHECK(last_pages == 0);                                                 /* pages forwarded unchanged: 0 = default kstack_pages */
    CHECK(slot_pages[idx_of(td)] == 8);
    CHECK(uid_count[0] == 1);                                               /* charged to the creator's uid word */
    CHECK((U32(td, PS5_TH1_TD_PFLAGS) & PS5_TH1_TDP_KTHREAD) == 0);         /* the stale TDP_KTHREAD of the recycled item is gone */
    CHECK(violations == 0);
    /* the thread is not owned until the core says so: same as the core's own sequence (td_proc = p right after the allocation) */
    PTR(td, PS5_TH1_TD_PROC) = PA;
    ps5_ki_thread_free(td);                                                 /* failure path of a started creation: credit matches the charge */
    CHECK(n_free == 1 && uid_count[0] == 0 && underflows == 0 && violations == 0);

    /* pages are in 16 KiB units and handed to Sony unchanged: Sony clamps */
    setup();
    CHECK(ps5_ki_kern_thr_alloc(PA, 3, &td) == 0 && last_pages == 3 && slot_pages[idx_of(td)] == 3);
    CHECK(ps5_ki_kern_thr_alloc(PA, 100, &t2) == 0 && last_pages == 100 && slot_pages[idx_of(t2)] == 32);
    CHECK(ps5_ki_kern_thr_alloc(PA, -5, &td) == 0 && last_pages == -5 && slot_pages[idx_of(td)] == 8);
    CHECK(ps5_ki_kern_thr_alloc(PA, 1, &td) == 0 && last_pages == 1 && slot_pages[idx_of(td)] == 8);
    CHECK(violations == 0 && uid_count[0] == 4);

    /* process thread limit: p_numthreads >= max_threads_per_proc is EPROCLIM before anything is allocated; the limit is read live */
    setup();
    max_threads = 5; I32(PA, PS5_TH1_PROC_NUMTHREADS) = 4;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == 0 && td != NULL);            /* 4 < 5 */
    CHECK(n_alloc_charged == 1);
    I32(PA, PS5_TH1_PROC_NUMTHREADS) = 5;
    td = (void *)0x1234;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == PS5_TH1_EPROCLIM && td == NULL);
    CHECK(PS5_TH1_EPROCLIM == 67 && n_alloc_charged == 1 && uid_count[0] == 1);   /* nothing allocated, nothing charged */
    max_threads = 1500;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == 0 && td != NULL);            /* the sysctl was raised */
    max_threads = 512; I32(PA, PS5_TH1_PROC_NUMTHREADS) = 600;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == PS5_TH1_EPROCLIM);
    I32(PA, PS5_TH1_PROC_NUMTHREADS) = -1;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == 0);                          /* signed compare, like jge */

    /* Sony's answers: -1 (charge refused) is EPERM, NULL is ENOMEM; the result stays NULL, nothing leaks */
    setup();
    fail_charge = 1; td = (void *)0x1234;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == LKL_EPERM && td == NULL && uid_count[0] == 0);
    fail_charge = 0; fail_nomem = 1; td = (void *)0x1234;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == LKL_ENOMEM && td == NULL && uid_count[0] == 0);
    fail_nomem = 0;
    CHECK(STAT(kern_charge_refused) == 1 && STAT(kern_nomem) == 1 && STAT(kern_alloc_ok) == 0);

    /* refusals: nothing is called, the result is NULL, one ring line each */
    setup();
    before_print = printed; td = (void *)0x1234;
    CHECK(ps5_ki_kern_thr_alloc(NULL, 0, &td) == LKL_EINVAL && td == NULL);
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, NULL) == LKL_EINVAL);
    CHECK(ps5_ki_kern_thr_alloc(PC, 0, &td) == LKL_EINVAL && td == NULL);    /* a process charged to another uid: the credit could not balance */
    ps5_host_curthread = NULL;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == LKL_EINVAL && td == NULL);    /* no current thread */
    ps5_host_curthread = CURTD;
    PTR(CURTD, PS5_TH1_TD_PROC) = NULL;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == LKL_EINVAL && td == NULL);    /* current thread without a process */
    PTR(CURTD, PS5_TH1_TD_PROC) = PA;
    CHECK(ps5_ki_kern_thr_alloc(PD, 0, &td) == LKL_EINVAL && td == NULL);    /* the target process is of the special charge type */
    PTR(CURTD, PS5_TH1_TD_PROC) = PD;
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == LKL_EINVAL && td == NULL);    /* the creator is */
    CHECK(ps5_ki_kern_thr_alloc(PD, 0, &td) == LKL_EINVAL && td == NULL);
    PTR(CURTD, PS5_TH1_TD_PROC) = PA;
    CHECK(n_alloc_charged == 0 && n_alloc == 0 && printed - before_print == 8 && violations == 0);
    CHECK(ps5_ki_kern_thr_alloc(PB, 0, &td) == 0 && td != NULL);            /* another process of the same uid word balances */
    PTR(td, PS5_TH1_TD_PROC) = PB; ps5_ki_thread_free(td);
    CHECK(uid_count[0] == 0 && underflows == 0 && violations == 0);
    CHECK(STAT(kern_refused) == 8 && STAT(kern_alloc_ok) == 1);

    /* a uid that was assigned (the creator and the target both 1001) is charged under that uid */
    setup();
    U32(PA, PS5_TH1_PROC_UIDCHARGE) = 1001;
    CHECK(ps5_ki_kern_thr_alloc(PC, 0, &td) == 0 && uid_count[1] == 1 && uid_count[0] == 0);
    PTR(td, PS5_TH1_TD_PROC) = PC; ps5_ki_thread_free(td);
    CHECK(uid_count[1] == 0 && underflows == 0 && violations == 0);

    /* ---- the NEW_THREAD sequence of core/proc/proc_thread.c over the adapters: balanced, no contract violation ---- */
    setup();
    CHECK(ps5_ki_kern_thr_alloc(PA, 0, &td) == 0);
    memset((unsigned char *)td + 0xe4, 0, 0x3b0 - 0xe4);                    /* range_zero(td_startzero, td_endzero) */
    PTR(td, PS5_TH1_TD_PROC) = PA;
    ps5_ki_thread_cow_get(td, CURTD);
    CHECK(n_cow == 1 && last_cow_new == td && last_cow_src == CURTD && PTR(td, 0x140) == the_cred && PTR(td, 0x148) == the_limit);
    CHECK(cred_refs == 1 && limit_refs == 1 && U32(td, 0x418) == 77);
    PTR(PA, 0x148 + 0) = CURTD;                                             /* proc_plock(p): the proc lock word (p_mtx + mtx_lock) owned by the caller */
    ps5_ki_thread_link(td, PA);
    CHECK(n_link == 1 && last_link_td == td && last_link_p == PA && I32(PA, PS5_TH1_PROC_NUMTHREADS) == 2 && U32(td, 0x400) == 0);
    ps5_ki_thread_lock_flags_(CURTD, 0, "lkl", 0);                          /* thread_lock(td): the caller's own thread lock */
    CHECK(n_lock == 1 && last_lock_td == CURTD && last_lock_opts == 0 && strcmp(last_lock_file, "lkl") == 0 && last_lock_line == 0);
    CHECK(*(void **)(td_locks[1] + 0x18) == CURTD);
    unlock_word(td_locks[1] + 0x18);
    PTR(td, 0) = td_locks[2];
    ps5_ki_thread_lock_flags_(td, 0, "lkl", 0);
    CHECK(n_lock == 2 && last_lock_td == td && *(void **)(td_locks[2] + 0x18) == CURTD);
    unlock_word(td_locks[2] + 0x18);
    CHECK(violations == 0 && uid_count[0] == 1);
    /* the thread exits through the kernel's reaper (unlink, then thread_free): the charge returns */
    {
        int i = idx_of(td);

        slot_linked[i] = 0; I32(PA, PS5_TH1_PROC_NUMTHREADS)--;
        ps5_ki_thread_free(td);
    }
    CHECK(uid_count[0] == 0 && underflows == 0 && violations == 0);
    CHECK(slot_live[idx_of(td)] == 0);

    /* ---- thread_lock_flags_ arguments are forwarded verbatim ---- */
    setup();
    ps5_ki_thread_lock_flags_(CURTD, 0x1234, "file.c", 4242);
    CHECK(last_lock_td == CURTD && last_lock_opts == 0x1234 && strcmp(last_lock_file, "file.c") == 0 && last_lock_line == 4242);
    unlock_word(td_locks[1] + 0x18);

    /* ---- thread_alloc: Sony's UNcharged allocator, pages forwarded ---- */
    setup();
    td = ps5_ki_thread_alloc(6);
    CHECK(td != NULL && n_alloc == 1 && n_alloc_charged == 0 && last_pages == 6 && slot_pages[idx_of(td)] == 6 && uid_count[0] == 0);
    CHECK(ps5_ki_thread_alloc(0) != NULL && last_pages == 0);
    t2 = ps5_ki_thread_alloc(77);
    CHECK(t2 != NULL && last_pages == 77 && slot_pages[idx_of(t2)] == 32);
    fail_nomem = 1;
    CHECK(ps5_ki_thread_alloc(0) == NULL);
    fail_nomem = 0;
    /* kthread_add convention: owner, then TDP_KTHREAD, then free: no credit for the charge that never happened */
    PTR(td, PS5_TH1_TD_PROC) = PA;
    U32(td, PS5_TH1_TD_PFLAGS) |= PS5_TH1_TDP_KTHREAD;
    ps5_ki_thread_free(td);
    CHECK(uid_count[0] == 0 && underflows == 0 && violations == 0);
    /* documented caller contract: without TDP_KTHREAD the free credits a charge nobody made (Sony clamps at 0); the model records it */
    t2 = ps5_ki_thread_alloc(0);
    U32(t2, PS5_TH1_TD_PFLAGS) = 0;
    PTR(t2, PS5_TH1_TD_PROC) = PA;
    ps5_ki_thread_free(t2);
    CHECK(underflows == 1 && violations == 0);

    /* ---- thread_free refusals: the raw entry would fault, the adapter leaks instead ---- */
    setup();
    td = ps5_ki_thread_alloc(0);
    before_print = printed;
    ps5_ki_thread_free(td);                                                 /* td_proc is NULL: refused, nothing called */
    ps5_ki_thread_free(NULL);
    CHECK(n_free == 0 && printed - before_print == 2 && violations == 0 && slot_live[idx_of(td)] == 1);
    CHECK(STAT(free_refused) == 2);
    PTR(td, PS5_TH1_TD_PROC) = PA; U32(td, PS5_TH1_TD_PFLAGS) |= PS5_TH1_TDP_KTHREAD;
    ps5_ki_thread_free(td);                                                 /* now owned: forwarded */
    CHECK(n_free == 1 && last_free_td == td && slot_live[idx_of(td)] == 0 && violations == 0);

    /* thread_free of a thread whose process takes Sony's special charge path: refused unless TDP_KTHREAD skips the credit */
    setup();
    td = ps5_ki_thread_alloc(0);
    PTR(td, PS5_TH1_TD_PROC) = PD; U32(td, PS5_TH1_TD_PFLAGS) = 0;
    before_print = printed;
    ps5_ki_thread_free(td);
    CHECK(n_free == 0 && printed - before_print == 1 && violations == 0 && slot_live[idx_of(td)] == 1);
    U32(td, PS5_TH1_TD_PFLAGS) = PS5_TH1_TDP_KTHREAD;
    ps5_ki_thread_free(td);
    CHECK(n_free == 1 && violations == 0 && slot_live[idx_of(td)] == 0);
    setup();
    td = ps5_ki_thread_alloc(0);                                            /* an info object of another type is the ordinary path */
    PTR(td, PS5_TH1_TD_PROC) = PB; U32(td, PS5_TH1_TD_PFLAGS) = PS5_TH1_TDP_KTHREAD;
    ps5_ki_thread_free(td);
    CHECK(n_free == 1 && violations == 0);

    /* ---- thread_link / thread_cow_get argument order ---- */
    setup();
    td = ps5_ki_thread_alloc(0);
    PTR(PB, 0x148) = CURTD;
    ps5_ki_thread_link(td, PB);
    CHECK(last_link_td == td && last_link_p == PB && PTR(td, PS5_TH1_TD_PROC) == PB && I32(PB, PS5_TH1_PROC_NUMTHREADS) == 1 && violations == 0);
    t2 = ps5_ki_thread_alloc(0);
    ps5_ki_thread_cow_get(t2, CURTD);
    CHECK(last_cow_new == t2 && last_cow_src == CURTD && PTR(t2, 0x140) == the_cred && violations == 0);
    /* the model's own contract check works (guards against a vacuous model): linking without the proc lock is a violation */
    {
        int v = violations;

        PTR(PB, 0x148) = (void *)4;
        ps5_ki_thread_link(t2, PB);
        CHECK(violations == v + 1);
    }

    CHECK(violations == 1);                                                 /* exactly the deliberate one above */
    printf("ps5_ad_thread1_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
