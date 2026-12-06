/*
 * ps5_adapt.c - see ps5_adapt.h.  Position independent, no libc, no kernel call except through `struct ps5_raw`.
 */
#include "ps5_adapt.h"
#include "ps5_fw.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#ifdef PS5_HOST_TEST
/* The host harnesses (tests/ps5_adapt_host.c, ps5_shim_host.c) define the stand-in for %gs:0 themselves; a host-pointer blob image (tests/ps5_blob_exec_host.py) has none, hence weak. */
__attribute__((weak)) void *ps5_host_curthread;
#endif
static struct ps5_raw raw;
static struct ps5_adapt_stats stats;
static volatile ps5_u32 pause_word;     /* the private wait channel of pause_sbt: nothing ever wakes it, so the pause ends by timeout or signal */

void ps5_adapt_bind(const struct ps5_raw *r)
{
    raw = *r;
}

void ps5_adapt_stats(struct ps5_adapt_stats *out)
{
    PS5_STATS_READ(out, stats);
}

static void *desc(void *first, ps5_u64 k)
{
    return (char *)first + k * ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE);
}

/* Wired, zeroed, physically contiguous, align-aligned run of 4 KiB pages -> first descriptor of ceil(n/4) 16 KiB pages.  Whole groups only:
 * the Sony allocator has no 4 KiB page, so a request that is not a multiple of 4 pages is refused (host_mem.c's single-page step then fails
 * exactly as its contiguous step does, and BOOT fails cleanly).  The allocator never sleeps and zeroes nothing: Q1/Q4 of the BOOT answers. */
void *ps5_ki_page_block_alloc(unsigned long npages4k, unsigned long align_bytes)
{
    ps5_u64 group = ps5_fw(PS5_FW_PS5_SIZE_GROUP);
    ps5_u64 n16, align = align_bytes < group ? group : align_bytes, k;
    void *m;

    if (npages4k == 0 || (npages4k & 3) != 0 || (align & (align - 1)) != 0) {
        PS5_STAT_INC(stats.alloc_refused);
        return 0;
    }
    n16 = npages4k / 4;
    m = raw.alloc_contig(0, 0, ps5_fw(PS5_FW_PS5_CONST_REQ_BLOCK), n16, 0, ~0ull, align, 0,
                         ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB));
    if (m == 0) {
        PS5_STAT_INC(stats.alloc_refused);
        return 0;
    }
    for (k = 0; k < n16; k++) {
        void *d = desc(m, k);

        if (*(volatile ps5_u16 *)((char *)d + ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_FLAGS)) &
            ps5_fw(PS5_FW_PS5_CONST_DESC_PGZERO)) {
            PS5_STAT_INC(stats.pages_prezeroed);
        } else {
            raw.page_zero(d);
            PS5_STAT_INC(stats.pages_zeroed);
        }
    }
    return m;
}

/* Release a run returned by page_block_alloc: unwire (no queue) and free every descriptor once.  Mappings must be gone already. */
void ps5_ki_page_block_free(void *first, unsigned long npages4k)
{
    ps5_u64 n16, k;

    if (first == 0 || npages4k == 0 || (npages4k & 3) != 0) {
        PS5_STAT_INC(stats.alloc_refused);
        lkl_printf("ps5: page_block_free refused first=%p npages=%lu\n", first, npages4k);
        return;
    }
    n16 = npages4k / 4;
    for (k = 0; k < n16; k++) {
        void *d = desc(first, k);

        (void)raw.unwire(d, ps5_fw(PS5_FW_PS5_CONST_PQ_NONE));
        raw.page_free(d);
    }
}

/* pmap_qenter over 4 KiB frames: Sony maps one 16 KiB descriptor as four PTEs at a 16 KiB-aligned VA (count = groups, array = one descriptor
 * pointer per group).  The core passes one entry per 4 KiB frame; the four frames of a group must be the SAME descriptor (PHYS_TO_VM_PAGE of
 * any of its four physical pages), otherwise the request is refused and nothing is mapped. */
void ps5_ki_pmap_qenter(unsigned long long va, void **ma, int count4k)
{
    void *groups[32];
    int total, done = 0, i;

    if (count4k <= 0 || (va & (ps5_fw(PS5_FW_PS5_SIZE_GROUP) - 1)) != 0 || (count4k & 3) != 0) {
        PS5_STAT_INC(stats.map_refused);
        lkl_printf("ps5: pmap_qenter refused va=%llx count=%d\n", va, count4k);
        return;
    }
    total = count4k / 4;
    for (i = 0; i < total; i++)
        if (ma[4 * i] != ma[4 * i + 1] || ma[4 * i] != ma[4 * i + 2] || ma[4 * i] != ma[4 * i + 3]) {
            PS5_STAT_INC(stats.map_refused);
            lkl_printf("ps5: pmap_qenter refused: frames of group %d are not one descriptor\n", i);
            return;
        }
    while (done < total) {
        int n = total - done > 32 ? 32 : total - done, j;

        for (j = 0; j < n; j++)
            groups[j] = ma[4 * (done + j)];
        raw.qenter(va + (unsigned long long)done * ps5_fw(PS5_FW_PS5_SIZE_GROUP), groups, n);
        done += n;
    }
}

void ps5_ki_pmap_qremove(unsigned long long va, int count4k)
{
    if (count4k <= 0 || (va & (ps5_fw(PS5_FW_PS5_SIZE_GROUP) - 1)) != 0 || (count4k & 3) != 0) {
        PS5_STAT_INC(stats.map_refused);
        lkl_printf("ps5: pmap_qremove refused va=%llx count=%d\n", va, count4k);
        return;
    }
    raw.qremove(va, count4k / 4);
}

/* Sony's pause_sbt passes priority 0 to _sleep, so it is never interruptible (BOOT answer Q5).  The core's bounded sleeps must stay killable:
 * sleep on a private channel with PCATCH (0x1000) instead.  Nothing wakes the channel; the pause ends by timeout (EWOULDBLOCK) or a signal. */
volatile void *ps5_teardown_td;          /* set by the process_exit handler (ps5_exit.c): that exiting thread has a pending SIGKILL, so PCATCH sleeps would return at once and the bounded loops
                                          * (which count iterations of 10 ms, not time) would run out in microseconds: its pauses are plain timed sleeps */
static void *curthread(void);

int ps5_ki_pause_sbt(const char *wmesg, long long sbt, long long pr, int flags)
{
    const int pri = (ps5_teardown_td != 0 && ps5_teardown_td == (volatile void *)curthread()) ?
                    0 : ps5_fw(PS5_FW_PS5_CONST_PCATCH);

    return raw.sleep_((const void *)&pause_word, 0, pri, wmesg, sbt, pr, flags);
}

/* The thread's unwind-safety counters (survey Q19): critnest +0x47c, spin count +0x480, pinned +0x13c, interrupt nesting +0x138. */
static void *curthread(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_curthread;
#else
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
#endif
}

int ps5_ki_thread_unwind_safe(void)
{
    const char *td = curthread();

    return td != 0 &&
           *(const volatile ps5_u32 *)(td + ps5_fw(PS5_FW_PS5_OFF_THREAD_TD_PENDING_INTERRUPT)) == 0 &&
           *(const volatile ps5_u32 *)(td + ps5_fw(PS5_FW_PS5_OFF_THREAD_TD_PENDING_TRAP)) == 0 &&
           *(const volatile ps5_u32 *)(td + ps5_fw(PS5_FW_PS5_OFF_THREAD_TD_COPY_GATE_A)) == 0 &&
           *(const volatile ps5_u32 *)(td + ps5_fw(PS5_FW_PS5_OFF_THREAD_TD_COPY_GATE_B)) == 0;
}

/* ---- memory survey ---- */
#define SURVEY_CHUNKS 1024u
#define SURVEY_BLOCKS 262144u         /* 4 GiB of single 16 KiB pages */
static void *survey_chunk[SURVEY_CHUNKS];
static void *survey_block[SURVEY_BLOCKS];

static void survey_free(void *first, ps5_u64 n16)
{
    ps5_u64 k;

    for (k = 0; k < n16; k++) {
        void *d = desc(first, k);

        (void)raw.unwire(d, ps5_fw(PS5_FW_PS5_CONST_PQ_NONE));
        raw.page_free(d);
    }
}

void ps5_adapt_survey(ps5_u32 req, ps5_u32 cap_mib, ps5_u32 cap_single_mib, struct ps5_survey *out)
{
    ps5_u32 cap_blocks = cap_single_mib >= 4096 ? SURVEY_BLOCKS : cap_single_mib * 64;
    const ps5_u32 per_chunk = 1024 * 1024 / ps5_fw(PS5_FW_PS5_SIZE_GROUP);
    ps5_u32 nc = 0, nb = 0, i;

    out->chunk_mib = out->block16k = out->capped = 0;
    out->first_domain = 0xff;
    if (cap_mib > SURVEY_CHUNKS)
        cap_mib = SURVEY_CHUNKS;
    while (nc < cap_mib) {
        void *m = raw.alloc_contig(0, 0, (int)req, per_chunk, 0, ~0ull, ps5_fw(PS5_FW_PS5_SIZE_GROUP),
                                   0, ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB));

        if (m == 0)
            break;
        if (nc == 0)
            out->first_domain = *((volatile ps5_u8 *)m + ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_DOMAIN));
        survey_chunk[nc++] = m;
    }
    if (nc >= cap_mib)
        out->capped = 1;
    else
        while (nb < cap_blocks) {
            void *m = raw.alloc_contig(0, 0, (int)req, 1, 0, ~0ull, ps5_fw(PS5_FW_PS5_SIZE_GROUP),
                                       0, ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB));

            if (m == 0)
                break;
            if (nc == 0 && nb == 0)
                out->first_domain = *((volatile ps5_u8 *)m + ps5_fw(PS5_FW_PS5_OFF_VM_PAGE_DOMAIN));
            survey_block[nb++] = m;
        }
    if (nb >= cap_blocks)
        out->capped = 1;
    out->chunk_mib = nc;
    out->block16k = nb;
    for (i = 0; i < nc; i++)
        survey_free(survey_chunk[i], per_chunk);
    for (i = 0; i < nb; i++)
        survey_free(survey_block[i], 1);
}
