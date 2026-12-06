/*
 * ps5_adapt.h - adapters from the core's FreeBSD-11-shaped imports to the Sony 10.60 call shapes (docs/PS5_FIRST_CORE_RUN.md, "BOOT questions: answered").
 *
 * Each adapter wraps ONE raw kernel entry reached through `struct ps5_raw` (bound by ps5_tables.c as text base + raw offset; bound to mocks by
 * tests/ps5_adapt_host.c).  An adapter never guesses: when a request cannot be expressed in the Sony shape (a 4 KiB page request, an unaligned
 * mapping) it refuses by returning the import's own failure value and writing one ring line, and it calls nothing.
 */
#ifndef PS5_ADAPT_H
#define PS5_ADAPT_H

#include "ps5_abi.h"


struct ps5_raw {
    void *(*alloc_contig)(void *obj, ps5_u64 pindex, int req, ps5_u64 npages, ps5_u64 low, ps5_u64 high, ps5_u64 align, ps5_u64 boundary,
                          int memattr);
    int (*unwire)(void *m, ps5_u32 queue);
    void (*page_free)(void *m);
    void (*page_zero)(void *m);
    void (*qenter)(ps5_u64 va, void **groups, int count);
    void (*qremove)(ps5_u64 va, int count);
    int (*sleep_)(const void *chan, void *lock, int pri, const char *wmesg, long long sbt, long long pr, int flags);
};

void ps5_adapt_bind(const struct ps5_raw *raw);                  /* tests bind mocks; ps5_tables_build binds base + raw */

/* kimports-shaped adapters (lkl_kimports.h signatures). */
void *ps5_ki_page_block_alloc(unsigned long npages4k, unsigned long align_bytes);
void ps5_ki_page_block_free(void *first, unsigned long npages4k);
void ps5_ki_pmap_qenter(unsigned long long va, void **ma, int count4k);
void ps5_ki_pmap_qremove(unsigned long long va, int count4k);
int ps5_ki_pause_sbt(const char *wmesg, long long sbt, long long pr, int flags);
int ps5_ki_thread_unwind_safe(void);

/* Memory survey (stage flag PS5_STAGE_F_MEMSURVEY): how much the allocator hands out in class `req` before it answers NULL: 1 MiB runs first, then single 16 KiB pages, capped at cap_mib; everything is
 * given back before the function returns, nothing is zeroed.  Diagnostic only. */
struct ps5_survey {
    ps5_u32 chunk_mib;          /* 1 MiB runs obtained */
    ps5_u32 block16k;           /* single 16 KiB pages obtained after the first refused 1 MiB run */
    ps5_u32 capped;             /* 1: stopped at the cap, not at a refusal */
    ps5_u32 first_domain;       /* byte +0x6b of the first descriptor obtained (the page's vm domain, Ps5Mem's note), 0xff when nothing was obtained */
};
void ps5_adapt_survey(ps5_u32 req, ps5_u32 cap_mib, ps5_u32 cap_single_mib, struct ps5_survey *out);   /* cap_mib: 1 MiB runs (<= 1024); cap_single_mib: single 16 KiB pages (<= 4096 MiB) */

/* Counters (diagnostics, read by the stage code and the host tests). */
struct ps5_adapt_stats {
    ps5_u32 alloc_refused;      /* page_block_alloc requests that were not whole 16 KiB groups, or Sony returned NULL */
    ps5_u32 map_refused;        /* qenter/qremove requests that were not granule-aligned groups of one descriptor */
    ps5_u32 pages_zeroed;
    ps5_u32 pages_prezeroed;
};
void ps5_adapt_stats(struct ps5_adapt_stats *out);

#ifdef PS5_HOST_TEST
extern void *ps5_host_curthread;        /* the thread `%gs:0` stands for in the host harness */
#endif

#endif
