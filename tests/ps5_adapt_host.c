/*
 * ps5_adapt_host.c - host tests of core/target/ps5/ps5_adapt.c against a scripted model of the Sony 10.60 entries (docs/PS5_FIRST_CORE_RUN.md Q1-Q6).
 * The model enforces the survey's contracts and reports every violation: 16 KiB-unit page counts, byte alignment, request bits, descriptor stride,
 * wire counts, the not-zeroed return, whole-group qenter/qremove at 16 KiB-aligned VAs, and the interruptible-sleep priority bit.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_adapt.h"
#include "lkl_keep.h"
#include "ps5_fw_golden.h"

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void *ps5_host_curthread;

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- the model ---- */
#define NDESC 256
static unsigned char *descs;
#define DESC(i) (descs + (i) * ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE))
static int live[NDESC];                 /* 1 = allocated and wired */
static int model_violations, zero_calls, free_calls, unwire_calls, qenter_calls, qremove_calls, sleep_calls;
static unsigned zero_log[NDESC];
static unsigned long long last_va_enter, last_va_remove;
static int last_count_enter, last_count_remove;
static void *last_groups[64];
static int last_sleep_pri; static const void *last_sleep_chan; static void *last_sleep_lock; static long long last_sleep_sbt;
static int next_free;
static int alloc_fail;
static int desc_limit = 64;               /* descriptors the model can hand out in total (NDESC) */
static int last_req;

static int index_of(void *m) { return (int)(((unsigned char *)m - descs) / ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE)); }

static void *m_alloc(void *obj, ps5_u64 pindex, int req, ps5_u64 npages, ps5_u64 low, ps5_u64 high, ps5_u64 align, ps5_u64 boundary, int memattr)
{
    int i;

    (void)pindex;
    if (obj != NULL || (req != (int)ps5_fw(PS5_FW_PS5_CONST_REQ_BLOCK) && req != (int)ps5_fw(PS5_FW_PS5_CONST_REQ_SYSTEM)) || (req & 0x20) == 0 || (req & 0x200) == 0 || (req & 3) == 1) model_violations++;
    last_req = req;
    if (low != 0 || high != ~0ull || boundary != 0 || memattr != (int)ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB)) model_violations++;
    if (align < ps5_fw(PS5_FW_PS5_SIZE_GROUP) || (align & (align - 1))) model_violations++;
    if (npages == 0 || npages > 64) model_violations++;
    if (alloc_fail || next_free + (int)npages > desc_limit) return NULL;
    for (i = 0; i < (int)npages; i++) {
        memset(DESC(next_free + i), 0xA5, ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE));
        *(unsigned short *)(DESC(next_free + i) + ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_FLAGS)) = (next_free + i) % 3 == 0 ? ps5_fw(PS5_FW_PS5_CONST_DESC_PGZERO) : 0;
        *(unsigned int *)(DESC(next_free + i) + 0x58) = 1;
        live[next_free + i] = 1;
    }
    next_free += (int)npages;
    return DESC(next_free - (int)npages);
}
static void m_zero(void *m) { zero_calls++; zero_log[index_of(m)]++; memset((char *)m + 0x70, 0, 8); }
static int m_unwire(void *m, ps5_u32 q)
{
    unsigned *w = (unsigned *)((char *)m + 0x58);

    unwire_calls++;
    if (q != ps5_fw(PS5_FW_PS5_CONST_PQ_NONE) || *w != 1) model_violations++;
    *w = 0;
    return 1;
}
static void m_free(void *m)
{
    free_calls++;
    if (*(unsigned *)((char *)m + 0x58) != 0 || !live[index_of(m)]) model_violations++;     /* freed while wired, or twice */
    live[index_of(m)] = 0;
}
static void m_qenter(ps5_u64 va, void **groups, int count)
{
    qenter_calls++;
    last_va_enter = va;
    last_count_enter = count;
    if (va & 0x3fff || count <= 0 || count > 32) model_violations++;
    memcpy(last_groups, groups, sizeof(void *) * (size_t)count);
}
static void m_qremove(ps5_u64 va, int count)
{
    qremove_calls++;
    last_va_remove = va;
    last_count_remove = count;
    if (va & 0x3fff || count <= 0) model_violations++;
}
static int m_sleep(const void *chan, void *lock, int pri, const char *w, long long sbt, long long pr, int flags)
{
    (void)w; (void)pr; (void)flags;
    sleep_calls++;
    last_sleep_chan = chan; last_sleep_lock = lock; last_sleep_pri = pri; last_sleep_sbt = sbt;
    return 35;                                                    /* EWOULDBLOCK: the timeout */
}

static void bind(void)
{
    struct ps5_raw r = { m_alloc, m_unwire, m_free, m_zero, m_qenter, m_qremove, m_sleep };

    ps5_adapt_bind(&r);
}

int main(void)
{
    struct ps5_adapt_stats st;
    void *m, *ma[64];
    int i;

    CHECK(ps5_fw_bind_golden() == 0);
    descs = calloc(NDESC, ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE));
    CHECK(descs != NULL);
    bind();
    /* ---- page_block_alloc ---- */
    m = ps5_ki_page_block_alloc(4, 16384);                       /* one 16 KiB group */
    CHECK(m == DESC(0) && model_violations == 0);
    CHECK(zero_calls == 0);                                      /* descriptor 0 reports PG_ZERO: not zeroed again */
    m = ps5_ki_page_block_alloc(64 * 4, 16384);                  /* 64 groups = 1 MiB chunk: only 8 fit in the model... */
    CHECK(m == NULL);                                            /* model refuses > 8 pages: counted, no zero, no leak */
    next_free = 0;
    memset(live, 0, sizeof(live));
    zero_calls = 0; model_violations = 0;
    m = ps5_ki_page_block_alloc(8 * 4, 65536);                   /* 8 groups, 64 KiB alignment is passed through */
    CHECK(m == DESC(0) && model_violations == 0);
    for (i = 0; i < 8; i++)
        CHECK(zero_log[i] == (i % 3 == 0 ? 0u : 1u));            /* every descriptor not already zero was zeroed exactly once */
    CHECK(zero_calls == 5);
    ps5_adapt_stats(&st);
    CHECK(st.pages_zeroed == 5 && st.pages_prezeroed >= 3);
    /* 4 KiB and ragged requests are refused without calling Sony */
    {
        int before = next_free;

        CHECK(ps5_ki_page_block_alloc(1, 4096) == NULL);
        CHECK(ps5_ki_page_block_alloc(3, 16384) == NULL);
        CHECK(ps5_ki_page_block_alloc(0, 16384) == NULL);
        CHECK(ps5_ki_page_block_alloc(4, 3 * 16384) == NULL);    /* alignment not a power of two */
        CHECK(next_free == before && model_violations == 0);
    }
    alloc_fail = 1;
    CHECK(ps5_ki_page_block_alloc(4, 16384) == NULL);            /* Sony returns NULL: passed on */
    alloc_fail = 0;
    ps5_adapt_stats(&st);
    CHECK(st.alloc_refused >= 5);

    /* ---- page_block_free ---- */
    ps5_ki_page_block_free(DESC(0), 8 * 4);
    CHECK(unwire_calls == 8 && free_calls == 8 && model_violations == 0);
    for (i = 0; i < 8; i++)
        CHECK(!live[i]);
    ps5_ki_page_block_free(DESC(0), 3);
    ps5_ki_page_block_free(NULL, 4);
    CHECK(unwire_calls == 8 && free_calls == 8);

    /* ---- pmap_qenter / qremove ---- */
    for (i = 0; i < 64; i++)
        ma[i] = DESC(i / 4);
    ps5_ki_pmap_qenter(0x100000, ma, 32);                        /* 8 groups */
    CHECK(qenter_calls == 1 && last_va_enter == 0x100000 && last_count_enter == 8 && model_violations == 0);
    for (i = 0; i < 8; i++)
        CHECK(last_groups[i] == DESC(i));
    qenter_calls = 0;
    ps5_ki_pmap_qenter(0x200000, ma, 64);                        /* 16 groups, still one raw call */
    CHECK(qenter_calls == 1 && last_count_enter == 16);
    {
        void *big[4 * 80];

        for (i = 0; i < 4 * 80; i++)
            big[i] = DESC((i / 4) % NDESC);
        qenter_calls = 0;
        ps5_ki_pmap_qenter(0x400000, big, 4 * 80);               /* 80 groups: split into batches of 32 at consecutive VAs */
        CHECK(qenter_calls == 3 && last_va_enter == 0x400000 + 64ull * 16384 && last_count_enter == 16);
    }
    qenter_calls = 0;
    ps5_ki_pmap_qenter(0x100000 + 4096, ma, 4);                  /* VA not 16 KiB aligned */
    ps5_ki_pmap_qenter(0x100000, ma, 3);                         /* ragged count */
    ps5_ki_pmap_qenter(0x100000, ma, 0);
    ma[5] = DESC(40);
    ps5_ki_pmap_qenter(0x100000, ma, 8);                         /* group 1's frames are two different descriptors */
    CHECK(qenter_calls == 0 && model_violations == 0);
    ps5_ki_pmap_qremove(0x100000, 32);
    CHECK(qremove_calls == 1 && last_va_remove == 0x100000 && last_count_remove == 8 && model_violations == 0);
    ps5_ki_pmap_qremove(0x100000 + 4096, 4);
    ps5_ki_pmap_qremove(0x100000, 6);
    CHECK(qremove_calls == 1);
    ps5_adapt_stats(&st);
    CHECK(st.map_refused == 6);

    /* ---- pause_sbt ---- */
    CHECK(ps5_ki_pause_sbt("lklpause", 4294967ll, 0, 0) == 35);
    CHECK(sleep_calls == 1 && (last_sleep_pri & ps5_fw(PS5_FW_PS5_CONST_PCATCH)) && last_sleep_lock == NULL && last_sleep_sbt == 4294967ll && last_sleep_chan != NULL);
    {
        const void *first = last_sleep_chan;

        ps5_ki_pause_sbt("x", 1, 0, 0);
        CHECK(last_sleep_chan == first);                         /* one private channel, never an address the kernel wakes */
    }

    {   /* the process_exit handler's thread (ps5_teardown_td): a plain timed sleep, no PCATCH (a pending SIGKILL would end every sleep at once); any other thread stays interruptible */
        extern volatile void *ps5_teardown_td;
        static unsigned char exiting[8];

        ps5_host_curthread = exiting;
        ps5_teardown_td = exiting;
        (void)ps5_ki_pause_sbt("x", 1, 0, 0);
        CHECK(!(last_sleep_pri & ps5_fw(PS5_FW_PS5_CONST_PCATCH)));
        ps5_host_curthread = NULL;
        (void)ps5_ki_pause_sbt("x", 1, 0, 0);
        CHECK(last_sleep_pri & ps5_fw(PS5_FW_PS5_CONST_PCATCH));
        ps5_teardown_td = NULL;
        ps5_host_curthread = exiting;
        (void)ps5_ki_pause_sbt("x", 1, 0, 0);
        CHECK(last_sleep_pri & ps5_fw(PS5_FW_PS5_CONST_PCATCH));
        ps5_host_curthread = NULL;
    }

    /* ---- thread_unwind_safe ---- */
    {
        static unsigned char td[0x800];

        ps5_host_curthread = NULL;
        CHECK(ps5_ki_thread_unwind_safe() == 0);
        ps5_host_curthread = td;
        CHECK(ps5_ki_thread_unwind_safe() == 1);
        *(unsigned *)(td + 0x47c) = 1; CHECK(ps5_ki_thread_unwind_safe() == 0); *(unsigned *)(td + 0x47c) = 0;
        *(unsigned *)(td + 0x480) = 1; CHECK(ps5_ki_thread_unwind_safe() == 0); *(unsigned *)(td + 0x480) = 0;
        *(unsigned *)(td + 0x13c) = 1; CHECK(ps5_ki_thread_unwind_safe() == 0); *(unsigned *)(td + 0x13c) = 0;
        *(unsigned *)(td + 0x138) = 1; CHECK(ps5_ki_thread_unwind_safe() == 0); *(unsigned *)(td + 0x138) = 0;
        CHECK(ps5_ki_thread_unwind_safe() == 1);
    }
    /* ---- memory survey: 1 MiB runs (16 descriptors) until refused, then single pages until refused, everything freed, nothing zeroed ---- */
    {
        struct ps5_survey sv;
        int zeros0 = zero_calls, n, wired = 0;

        memset(live, 0, sizeof(live));
        next_free = 0;
        desc_limit = 2 * 64 + 8;                                 /* two 1 MiB runs fit (128), the third does not, then 8 single pages */
        ps5_adapt_survey(ps5_fw(PS5_FW_PS5_CONST_REQ_BLOCK), 256, 64, &sv);
        CHECK(sv.chunk_mib == 2 && sv.block16k == 8 && sv.capped == 0);
        CHECK(zero_calls == zeros0);                             /* a survey never zeroes */
        for (n = 0; n < NDESC; n++)
            wired += live[n];
        CHECK(wired == 0);                                       /* all given back */
        CHECK(last_req == (int)ps5_fw(PS5_FW_PS5_CONST_REQ_BLOCK));
        memset(live, 0, sizeof(live));
        next_free = 0;
        desc_limit = NDESC;
        ps5_adapt_survey(ps5_fw(PS5_FW_PS5_CONST_REQ_SYSTEM), 3, 64, &sv);
        CHECK(sv.chunk_mib == 3 && sv.block16k == 0 && sv.capped == 1 && last_req == (int)ps5_fw(PS5_FW_PS5_CONST_REQ_SYSTEM));
        desc_limit = NDESC;
    }
    CHECK(model_violations == 0);
    printf("ps5_adapt_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
