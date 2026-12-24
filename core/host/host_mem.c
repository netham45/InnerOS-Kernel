/*
 * host_mem.c - lkl_host_operations mem_*, shmem_* (LKL RAM), munmap.
 *
 * Plan 2.2.  LKL RAM is allocated from BSD as wired, zeroed, physically
 * contiguous 16 KiB blocks (page_block_alloc: four 4 KiB pages, aligned) and
 * split by the core into independent 4 KiB frames:
 *
 *     lkl_ram_frame[pfn] = { pa, vm_page of the frame, first vm_page of block }
 *
 * The same code runs on the PS5, where the 16 KiB unit is the BSD page
 * (page_block_* is then the memory manager's BSD-backed path).  The unit only
 * matters to the allocator and to release: Linux sees independent 4 KiB frames.
 *
 * KVA. One kva_alloc() reserves RAM + 8 MiB + the target's vmalloc window
 * (+1 page). RAM is mapped contiguously at its base with pmap_qenter (the
 * PS5: 4 KiB PTEs the core writes itself, LKL_TARGET_KMAP, ps5_kmap.c);
 * Linux's VMALLOC_START is (memory_end + 8 MiB) & ~(8 MiB-1), or the
 * host-provided base for donated RAM. CONFIG_LKL_VMALLOC_WINDOW_MB must equal
 * the target's LKL_TARGET_VMALLOC_RESERVE (4 GiB on FreeBSD, 256 MiB on PS5).
 * bootmem_init() uses the pointer returned by shmem_mmap() as memory_start.
 * Hosted vmalloc aliases are maps of those same frames.
 *
 * Ordering.  shmem_init(size) allocates frames (it cannot report failure; a
 * failure makes shmem_mmap return NULL, bootmem BUG_ON()s -> DEAD).
 * lkl_host_mem_release() (RESET / failed BOOT) unmaps, frees blocks and KVA.
 * mem_alloc/mem_free are malloc(M_LKL); no page_alloc/mmap: LKL only uses
 * those without an MMU.
 */
#include "host_internal.h"

unsigned long long host_op_time(void);       /* host_timer.c: monotonic ns (allocation timing) */

#define PAGE_SZ        4096ull
#define BLOCK_SZ       16384ull
#define VMALLOC_WINDOW LKL_TARGET_VMALLOC_RESERVE   /* KVA reserved behind the RAM for hosted vmalloc (the target decides how much of Linux's 4 GiB window is backed) */
#define VMALLOC_SLACK  (8ull << 20)
#define QENTER_BATCH   32u

struct lkl_ram_frame *lkl_ram_frame;
unsigned long lkl_ram_nframes;
lkl_u64 lkl_ram_linear_pa;

#define CHUNK_BLOCKS   64u              /* 1 MiB per page_block_alloc call while it keeps succeeding */
#define RAM_SLOW_NS    10000000ull      /* an allocation call slower than this counts as slow (reclaim scan) */

static u64 ram_size;
static u32 chunk_failed, block_failed;       /* block_failed: shared with host_group_alloc (kernel stacks) via H_LOAD/H_STORE */
static unsigned long *grp_single;          /* 1 bit per 16 KiB group of frames: built from four independent 4 KiB pages */
/* Last shmem_init: time spent in page_block_alloc, for diagnosing a slow BOOT without a memory dump (SNAPSHOT core). */
static struct lkl_host_ram_stats ram_st;
static u64 diag_blocks_done;            /* shmem_init: blocks allocated before the failure */
static u32 diag_step;                   /* shmem_init failure step (0 none) */
static u64 resv_base, resv_size;
static u32 ram_donated_v;                   /* the RAM is donated physical memory (LKL_TARGET_RAM_DONATION): no vm_page, mapped with the target's physical-range mapper */
#define ram_donated   (LKL_TARGET_RAM_DONATION && ram_donated_v)
#define RAM_KVA_ALIGN (8ull << 20)          /* the reservation (RAM first) is 8 MiB aligned on every target: the guest's pages are handed to the GPU server as 16 KiB / 2 MiB pieces of offsets into RAM, a donated
                                             * arena gets 2 MiB leaves where a target allows them, and Linux's vmalloc start rounds to 8 MiB */
static u64 ram_kva;                         /* donated + DMAP view: the kernel address of RAM byte 0 (the DMAP address of the first donated frame); 0 otherwise */
#define RAM_IN_RESV (LKL_TARGET_RAM_DONATION ? ram_in_resv : ram_size)
static u64 ram_in_resv;                     /* bytes of RAM inside the KVA reservation: ram_size, or 0 when RAM is the DMAP */
static u64 resv_raw;                        /* the full kva_alloc range behind the aligned reservation */
static u32 ram_mapped, ram_failed;
static unsigned long *map_bits;            /* 1 bit per page of the reservation: currently mapped */
/* LKL_TARGET_KMAP: 1 bit per page of the reservation whose PTE a LAZY unmap (munmap_lazy) cleared and that no flush has covered yet: another CPU may still translate the address to the old frame.  See stale_flush. */
static unsigned long *stale_bits;
static void *stale_lock;                    /* serialises the flushes (stale_flush): a flush that finds a bit already taken must not return before the invalidation of whoever took it has */
static struct lkl_host_kmap_stats kmap_st;
#define LAZY_MAX_BYTES  (2ull << 20)        /* a lazy unmap stays below one 2 MiB region: the target's KLEAVES leaf removal (a whole region) always takes the synchronous path */
#define STALE_MERGE_PAGES 64u               /* pending runs this close share one all-CPU invalidation: one IPI round costs about as much as invalidating 64 pages on every CPU */

static void
bits_set(u64 first_page, u64 n, int val)
{
    u64 i;

    for (i = first_page; i < first_page + n; i++) {
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
        const unsigned long mask = 1ul << (i % 64);

        if (val)
            __atomic_fetch_or(&map_bits[i / 64], mask, __ATOMIC_RELAXED);
        else
            __atomic_fetch_and(&map_bits[i / 64], ~mask, __ATOMIC_RELAXED);
#else
        if (val)
            map_bits[i / 64] |= 1ul << (i % 64);
        else
            map_bits[i / 64] &= ~(1ul << (i % 64));
#endif
    }
}

static int
qenter_frames(u64 va, u64 first_frame, u64 n)
{
    bits_set((va - resv_base) / PAGE_SZ, n, 1);
    if (LKL_TARGET_KMAP)
        return lkl_target_kmap_frames(va, (unsigned long)first_frame, (unsigned long)n);
    while (n != 0) {
        lki_ptr ma[QENTER_BATCH];
        u32 k = n > QENTER_BATCH ? QENTER_BATCH : (u32)n, i;

        for (i = 0; i < k; i++)
            ma[i] = lkl_ram_frame[first_frame + i].page;
        HK(pmap_qenter)(va, ma, (int)k);
        va += (u64)k * PAGE_SZ;
        first_frame += k;
        n -= k;
    }
    return 0;
}

static void
qremove_range(u64 va, u64 n)
{
    bits_set((va - resv_base) / PAGE_SZ, n, 0);
    if (ram_donated)
        lkl_target_ram_unmap(va, n * PAGE_SZ);
    else if (LKL_TARGET_KMAP)
        lkl_target_kmap_unmap(va, n * PAGE_SZ);
    else
        HK(pmap_qremove)(va, (int)n);
}

/*
 * Lazy kernel-alias unmap.  Linux's vunmap leaves the invalidation of the unmapped range to the caller: vunmap_range, the vmalloc lazy purge (__purge_vmap_area_lazy: the area goes back to the free tree only after its
 * flush), vm_unmap_aliases, vb_free blocks (purged before the VA is reused) and the percpu depopulate all call flush_tlb_kernel_range() after the PTEs are cleared and before the ADDRESS is handed out again
 * (mm/vmalloc.c vunmap_range_noflush: "flush_tlb_kernel_range after it has returned ... and before the addresses are expected to cause a page fault or be re-mapped for something else"; the pages behind it may be
 * reused earlier, and a stale translation of a freed page is never dereferenced: vm_unmap_aliases).  So a lazy unmap (munmap_lazy) only clears the PTE here and marks the page in stale_bits; the all-CPU invalidation is
 * made once per flush_tlb_kernel_range (tlb_flush_kernel) for the marked pages in its range.  A page owes a flush from the moment its PTE is cleared until an invalidation that STARTED after that has returned:
 *   - the bit is set AFTER the PTE is cleared and taken BEFORE the invalidation starts: a flush that takes a bit has therefore seen the clear, which is before its invalidation; a clear that races a flush and is not seen
 *     leaves its bit set for the next one;
 *   - flushes are serialised (stale_lock) from taking the bits to the end of the invalidation: a flush that finds a page's bit gone has waited for the invalidation of the flush that took it, so when ANY flush returns every
 *     page of its range that was pending when it started has been invalidated by an invalidation that began after the page's PTE was cleared (Linux's flush_tlb_kernel_range contract);
 *   - the host never maps a pending page again without flushing it first (host_op_shmem_mmap; Linux never asks), and never releases the RAM with a page pending (lkl_host_mem_release).
 */

/* Invalidate [ext_lo, ext_hi) (page indices of the reservation) on every CPU. */
static void
stale_extent(u64 ext_lo, u64 ext_hi)
{
    if (LKL_TARGET_KMAP)
        lkl_target_kmap_flush(resv_base + ext_lo * PAGE_SZ, (ext_hi - ext_lo) * PAGE_SZ);
    __atomic_fetch_add(&kmap_st.flush_ext, 1, __ATOMIC_RELAXED);
}

/* Flush every page of [lo, hi) (page aligned, inside the reservation) that is pending, and return how many were.  Pending pages less than STALE_MERGE_PAGES apart share one invalidation.  Caller holds stale_lock. */
static u64
stale_flush_locked(u64 lo, u64 hi)
{
    const u64 end = (hi - resv_base) / PAGE_SZ;
    u64 p = (lo - resv_base) / PAGE_SZ, ext_lo = 0, ext_hi = 0, pages = 0;

    while (p < end) {
        const u64 wi = p / 64;
        unsigned long m = ~0ul << (p % 64), got = 0;

        if ((end - 1) / 64 == wi)
            m &= ~0ul >> (63 - ((end - 1) % 64));
        if ((__atomic_load_n(&stale_bits[wi], __ATOMIC_ACQUIRE) & m) != 0)
            got = __atomic_fetch_and(&stale_bits[wi], ~m, __ATOMIC_SEQ_CST) & m;
        while (got != 0) {
            const u64 b = (u64)__builtin_ctzl(got), page = wi * 64 + b;
            const unsigned long zeros = ~(got >> b);
            const u64 run = zeros == 0 ? 64 - b : (u64)__builtin_ctzl(zeros);

            got &= ~((run >= 64 ? ~0ul : (1ul << run) - 1) << b);
            pages += run;
            if (ext_hi != ext_lo && page - ext_hi <= STALE_MERGE_PAGES) {
                ext_hi = page + run;
                continue;
            }
            if (ext_hi != ext_lo)
                stale_extent(ext_lo, ext_hi);
            ext_lo = page;
            ext_hi = page + run;
        }
        p = (wi + 1) * 64;
    }
    if (ext_hi != ext_lo)
        stale_extent(ext_lo, ext_hi);
    return pages;
}

static u64
stale_flush(u64 lo, u64 hi)
{
    u64 pages;

    lkl_host_hlock_lock(stale_lock);
    pages = stale_flush_locked(lo, hi);
    lkl_host_hlock_unlock(stale_lock);
    return pages;
}

/* Is any page of [lo, hi) (page aligned, inside the reservation) pending?  Lock-free. */
static int
stale_pending(u64 lo, u64 hi)
{
    const u64 end = (hi - resv_base) / PAGE_SZ;
    u64 p = (lo - resv_base) / PAGE_SZ;

    while (p < end) {
        const u64 wi = p / 64;
        unsigned long m = ~0ul << (p % 64);

        if ((end - 1) / 64 == wi)
            m &= ~0ul >> (63 - ((end - 1) % 64));
        if ((__atomic_load_n(&stale_bits[wi], __ATOMIC_ACQUIRE) & m) != 0)
            return 1;
        p = (wi + 1) * 64;
    }
    return 0;
}

/* munmap_lazy: clear the PTEs of n pages now, leave the all-CPU invalidation to the flush_tlb_kernel_range that Linux makes before it reuses the address (tlb_flush_kernel).  Targets that have no lazy form, and ranges that
 * could hold a whole 2 MiB leaf, take the synchronous path. */
static void
qremove_range_lazy(u64 va, u64 n)
{
    u64 first = (va - resv_base) / PAGE_SZ, i;

    if (!LKL_TARGET_KMAP || stale_bits == NULL || n * PAGE_SZ >= LAZY_MAX_BYTES) {
        qremove_range(va, n);
        return;
    }
    bits_set(first, n, 0);
    if (lkl_target_kmap_unmap_lazy(va, n * PAGE_SZ) == 0)
        return;                                                 /* no PTE was present: nothing can be cached */
    for (i = first; i < first + n; i++)
        __atomic_fetch_or(&stale_bits[i / 64], 1ul << (i % 64), __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&kmap_st.lazy_pages, n, __ATOMIC_RELAXED);
}

/* Map frames [first_frame, first_frame + n) at va: pmap_qenter of their vm_pages (the PS5: the target's own kernel PTEs), or (donated RAM) the target's run mapper.  0, or -1. */
static int
map_frames(u64 va, u64 first_frame, u64 n)
{
    if (ram_donated) {
        bits_set((va - resv_base) / PAGE_SZ, n, 1);
        return lkl_target_ram_map(va, first_frame * PAGE_SZ, n * PAGE_SZ);
    }
    return qenter_frames(va, first_frame, n);
}

static void
ram_stat_reset(void)
{
    ram_st.alloc_ns = ram_st.max_ns = ram_st.calls = ram_st.slow = ram_st.single_groups = 0;
    chunk_failed = 0;
    H_STORE(&block_failed, 0);
}

static void
ram_stat_note(u64 ns)
{
    ram_st.alloc_ns += ns;
    ram_st.calls++;
    if (ns > ram_st.max_ns)
        ram_st.max_ns = ns;
    if (ns > RAM_SLOW_NS)
        ram_st.slow++;
}

void
lkl_host_ram_stats(struct lkl_host_ram_stats *out)
{
    *out = ram_st;
}

/* Group `b` of the frame table from four independent 4 KiB pages.  0, or -1 with the pages of the incomplete group given back. */
static int
ram_single_group(u64 b)
{
    lki_ptr pg[BLOCK_SZ / PAGE_SZ];
    u32 k;

    for (k = 0; k < BLOCK_SZ / PAGE_SZ; k++) {
        u64 t0 = host_op_time();

        pg[k] = HK(page_block_alloc)(1, PAGE_SZ);
        ram_stat_note(host_op_time() - t0);
        if (pg[k] == NULL) {
            while (k-- != 0)
                HK(page_block_free)(pg[k], 1);
            return -1;
        }
    }
    for (k = 0; k < BLOCK_SZ / PAGE_SZ; k++) {
        struct lkl_ram_frame *f = &lkl_ram_frame[b * 4 + k];

        f->page = pg[k];
        f->pa = *(u64 *)((char *)pg[k] + host_kabi->vm_page_phys_addr);
    }
    grp_single[b / 64] |= 1ul << (b % 64);
    ram_st.single_groups++;
    return 0;
}

/*
 * Headroom probe (LKL_TARGET_RAM_HEADROOM, docs/PS5_MEMORY_PRESSURE_NOTE.md item 3): with the guest's RAM taken, the host must still hand out
 * `headroom` more bytes.  They are allocated in the same 1 MiB steps as the RAM and given back at once; the point is only that BOOT does not take the
 * last free memory of a machine whose kernel (and every other process) allocates from the same pool without a swap to fall back on.  Allocation here
 * never sleeps on the PS5 (the allocator returns NULL), so the probe ends at once either way.  0 = enough, -1 = not enough (nothing kept).
 */
static int
ram_headroom_probe(void)
{
    const u64 want = (LKL_TARGET_RAM_HEADROOM + BLOCK_SZ - 1) / BLOCK_SZ;         /* in 16 KiB blocks */
    struct probe_ent { lki_ptr p; u32 blocks; } *ent;
    u64 got = 0, i, nent = 0, chunks = 0, singles = 0;
    int contiguous = 1;

    if (want == 0)
        return 0;
    ent = host_kmalloc(want * sizeof(*ent), 1);
    if (ent == NULL)
        return -1;
    while (got < want) {
        u32 take = contiguous && want - got >= CHUNK_BLOCKS ? CHUNK_BLOCKS : 1;
        lki_ptr m = HK(page_block_alloc)(take * (BLOCK_SZ / PAGE_SZ), BLOCK_SZ);

        if (m == NULL) {
            if (take != 1) {                    /* no 1 MiB run left: count what single 16 KiB pages can still give, like the RAM ladder */
                contiguous = 0;
                continue;
            }
            break;
        }
        ent[nent].p = m;
        ent[nent].blocks = take;
        nent++;
        got += take;
        if (take == 1)
            singles++;
        else
            chunks++;
    }
    for (i = 0; i < nent; i++)
        HK(page_block_free)(ent[i].p, ent[i].blocks * (BLOCK_SZ / PAGE_SZ));
    host_kfree(ent);
    host_log_printf("lkl-host: RAM headroom probe %s: %lu of %lu MiB allocatable after the guest's %lu MiB (%lu MiB runs, %lu single 16 KiB pages)\n",
                    got == want ? "ok" : "FAILED", (unsigned long)(got * BLOCK_SZ >> 20), (unsigned long)(want * BLOCK_SZ >> 20), (unsigned long)(ram_size >> 20),
                    (unsigned long)chunks, (unsigned long)singles);
    return got == want ? 0 : -1;
}

#if LKL_TARGET_RAM_DONATION
/* The disk device's buffers (core/dev/dev_blk.c), mapped at the tail of the donation's spare: PS5WL_DISK_BUF_MIB of the launcher.  Handed out from the
 * front and never returned one by one: the whole region goes with the guest's RAM. */
#define DEVBUF_BYTES (112ull << 20)
static u64 devbuf_kva, devbuf_used;

/* `keep` = the bytes at the tail already taken.  Returns the tail bytes taken with the region. */
static u64
devbuf_from_spare(u64 keep)
{
    unsigned long long pa = 0, bytes = 0;
    u64 kva;

    devbuf_used = 0;
    if (!lkl_target_stack_region(&pa, &bytes) || bytes < keep + DEVBUF_BYTES || (kva = HK(kva_alloc)(DEVBUF_BYTES)) == 0)
        return keep;
    if (lkl_target_stack_map(kva, pa + bytes - keep - DEVBUF_BYTES, DEVBUF_BYTES) != 0) {
        HK(kva_free)(kva, DEVBUF_BYTES);
        return keep;
    }
    devbuf_kva = kva;
    return keep + DEVBUF_BYTES;
}

void *
lkl_host_devbuf_alloc(unsigned long size)
{
    const u64 n = ((u64)size + PAGE_SZ - 1) & ~(u64)(PAGE_SZ - 1);
    u64 at;

    if (devbuf_kva == 0 || n > DEVBUF_BYTES - devbuf_used)
        return NULL;
    at = devbuf_kva + devbuf_used;
    devbuf_used += n;
    return (void *)(unsigned long)at;
}

/* The GPU device's transfer buffer (core/dev/dev_gpu_virgl.inc): mapped below the disk buffers.  `keep` = the tail bytes taken; returns them with this one. */
static u64 xferbuf_kva;

static u64
xferbuf_from_spare(u64 keep)
{
    unsigned long long pa = 0, bytes = 0;
    u64 kva;

    if (!lkl_target_stack_region(&pa, &bytes) || bytes < keep + LKL_HOST_GPU_XFER_BYTES || (kva = HK(kva_alloc)(LKL_HOST_GPU_XFER_BYTES)) == 0)
        return keep;
    if (lkl_target_stack_map(kva, pa + bytes - keep - LKL_HOST_GPU_XFER_BYTES, LKL_HOST_GPU_XFER_BYTES) != 0) {
        HK(kva_free)(kva, LKL_HOST_GPU_XFER_BYTES);
        return keep;
    }
    xferbuf_kva = kva;
    return keep + LKL_HOST_GPU_XFER_BYTES;
}

int
lkl_host_devbuf_owns(const void *p)
{
    const u64 at = (u64)(unsigned long)p;

    return devbuf_kva != 0 && at >= devbuf_kva && at < devbuf_kva + DEVBUF_BYTES;
}
#endif

/* The GPU device's one transfer buffer (LKL_HOST_GPU_XFER_BYTES): the donation's when it has write-back memory to spare (the DMAP view), else the kernel heap's.  Lives as long as the guest's RAM. */
static void *xferbuf;

void *
lkl_host_gpu_xferbuf(void)
{
    return xferbuf;
}

/* Allocate the frames + KVA of LKL RAM.  0 = done, -1 = failed with everything released (ram_failed set: shmem_mmap refuses). */
static int
ram_alloc(unsigned long size, int probe_headroom)
{
    u64 nblocks, b, pa;
    u32 i, want_single = 0, single_mode = 0, singles_refused = 0;
    int donated;

    ram_failed = 0;
    diag_step = 0;
    diag_blocks_done = 0;
    ram_size = (size + BLOCK_SZ - 1) & ~(BLOCK_SZ - 1);
    nblocks = ram_size / BLOCK_SZ;
    lkl_ram_nframes = ram_size / PAGE_SZ;
    lkl_ram_linear_pa = 0;
    donated = LKL_TARGET_RAM_DONATION && lkl_target_ram_have(ram_size);
    if (!donated) {                         /* donated RAM: the table only when it is not linear (below) */
        lkl_ram_frame = host_kmalloc(lkl_ram_nframes * sizeof(*lkl_ram_frame), 1);
        if (lkl_ram_frame == NULL) {
            diag_step = 1;
            goto fail;
        }
    }
    resv_size = ram_size + VMALLOC_SLACK + VMALLOC_WINDOW + PAGE_SZ;
    if (LKL_TARGET_RAM_DONATION) {
        ram_in_resv = ram_size;
        ram_kva = 0;
    }
    map_bits = host_kmalloc(((resv_size / PAGE_SZ + 63) / 64) * sizeof(unsigned long), 1);
    if (LKL_TARGET_KMAP) {
        stale_bits = host_kmalloc(((resv_size / PAGE_SZ + 63) / 64) * sizeof(unsigned long), 1);
        stale_lock = lkl_host_hlock_alloc();
    }
    grp_single = host_kmalloc(((nblocks + 63) / 64) * sizeof(unsigned long), 1);
    if (map_bits == NULL || grp_single == NULL || (LKL_TARGET_KMAP && (stale_bits == NULL || stale_lock == NULL))) {
        diag_step = 2;
        goto fail;
    }
    /*
     * Allocation granularity and fallback ladder, per 16 KiB group of frames:
     *   1. 1 MiB (64 groups) per page_block_alloc call while that keeps succeeding.  The native 11.4 page_block_alloc must scan physical memory for a
     *      reclaimable run whenever the free lists hold no run (vm_page_reclaim_contig -> vm_phys_scan_contig, one full scan per call): 32768 separate
     *      16 KiB requests on a fragmented 512 MiB boot took ~200 s inside the BOOT lease, so ask for 1 MiB and subdivide (the native free is per page).
     *   2. one 16 KiB-aligned block.
     *   3. four independent 4 KiB pages.  Linux never needs physical contiguity (RAM is mapped page by page into one KVA range, the
     *      projection and the frame table are per 4 KiB), so a fragmented guest must not make BOOT cost or fail by the contiguity of its free memory:
     *      every page costs one cheap allocation, no reclaim scan.  The PS5's memory manager refuses a 4 KiB request (its page is 16 KiB), so there this
     *      step fails exactly as the 16 KiB step did before and BOOT fails cleanly.
     * A chunk or block request that fails once ends that step for the rest of this BOOT (a failed contiguous request is the expensive one), and so
     * does a contiguous request that merely took over RAM_SLOW_NS (see want_single below).
     */
    ram_stat_reset();
    if (donated) {
        /* Donated RAM covers the request: frames are physical addresses only (no vm_page), every group a contiguous, 16 KiB-aligned owner. */
        if (lkl_target_ram_take(ram_size, NULL, lkl_ram_nframes) != 0) {
            diag_step = 6;
            goto fail;
        }
        ram_donated_v = 1;
        host_log_printf("lkl-host: shmem_init ok blocks=%lu from DONATED RAM (no page allocator use)\n", (unsigned long)nblocks);
        nblocks = 0;
        {   /* the DMAP view: RAM needs no kernel mapping at all, the reservation shrinks to Linux's vmalloc window */
            const int dr = lkl_target_ram_direct(ram_size, &ram_kva);

            if (dr < 0) {
                diag_step = 8;
                goto fail;
            }
            if (dr == 0) {
                ram_in_resv = 0;
                resv_size -= ram_size;
                lkl_ram_linear_pa = lkl_target_ram_base();    /* one physical run: no frame table */
                host_log_printf("lkl-host: RAM is the DMAP: kva %llx, vmalloc window reserved separately\n", (unsigned long long)ram_kva);
            } else {
                ram_kva = 0;
                lkl_ram_frame = host_kmalloc(lkl_ram_nframes * sizeof(*lkl_ram_frame), 1);
                if (lkl_ram_frame == NULL) {
                    diag_step = 1;
                    goto fail;
                }
                lkl_target_ram_frames(lkl_ram_frame, lkl_ram_nframes);
            }
        }
#if LKL_TARGET_RAM_DONATION
        host_stack_arena_init(xferbuf_from_spare(devbuf_from_spare(0)));
        xferbuf = (void *)(unsigned long)xferbuf_kva;
#endif
    }
    for (b = 0; b < nblocks;) {
        u32 take = 1, k;
        lki_ptr m = NULL;
        u64 t0, dt = 0;

        /*
         * Slow-but-successful contiguous requests are the other cost of a fragmented host (each one is a reclaim scan: ~190 ms on a 512 MiB guest, linear in
         * the size).  After one, try single pages for the next group: if they work (they do on 14.4/11.4), stay with them for the rest of this BOOT; if the
         * host refuses single pages (PS5) go on with contiguous requests exactly as before.
         */
        if (want_single) {
            want_single = 0;
            if (ram_single_group(b) == 0) {
                single_mode = 1;
                H_STORE(&block_failed, 1);                  /* stacks follow: no more failing/slow block requests this BOOT */
                diag_blocks_done = ++b;
                continue;
            }
            singles_refused = 1;
        }
        if (single_mode) {
            if (ram_single_group(b) != 0) {
                diag_step = 3;
                diag_blocks_done = b;
                goto fail;
            }
            diag_blocks_done = ++b;
            continue;
        }
        if (!chunk_failed && nblocks - b >= CHUNK_BLOCKS) {
            t0 = host_op_time();
            m = HK(page_block_alloc)(CHUNK_BLOCKS * (BLOCK_SZ / PAGE_SZ), BLOCK_SZ);
            dt = host_op_time() - t0;
            ram_stat_note(dt);
            if (m != NULL)
                take = CHUNK_BLOCKS;
            else
                chunk_failed = 1;
        }
        if (m == NULL && !H_LOAD(&block_failed)) {
            t0 = host_op_time();
            m = HK(page_block_alloc)(BLOCK_SZ / PAGE_SZ, BLOCK_SZ);
            dt = host_op_time() - t0;
            ram_stat_note(dt);
            if (m == NULL)
                H_STORE(&block_failed, 1);
        }
        if (m == NULL) {
            if (ram_single_group(b) != 0) {
                diag_step = 3;
                diag_blocks_done = b;
                goto fail;
            }
            single_mode = 1;                                /* contiguous requests just failed: they are not retried */
            diag_blocks_done = ++b;
            continue;
        }
        if (dt > RAM_SLOW_NS && !singles_refused)
            want_single = 1;
        pa = *(u64 *)((char *)m + host_kabi->vm_page_phys_addr);
        for (k = 0; k < take; k++) {
            lki_ptr blk = k == 0 ? m : HK(PHYS_TO_VM_PAGE)(pa + (u64)k * BLOCK_SZ);

            for (i = 0; i < BLOCK_SZ / PAGE_SZ; i++) {
                struct lkl_ram_frame *f = &lkl_ram_frame[(b + k) * 4 + i];

                f->pa = pa + (u64)k * BLOCK_SZ + i * PAGE_SZ;
                f->page = (k == 0 && i == 0) ? m : (i == 0 ? blk : HK(PHYS_TO_VM_PAGE)(f->pa));
            }
        }
        b += take;
        diag_blocks_done = b;
    }
    /* One ring line per BOOT: where a slow BOOT's RAM allocation time went (details in SNAPSHOT core ram_alloc_*). */
    host_log_printf("lkl-host: shmem_init ok blocks=%lu calls=%lu slow=%lu alloc_ms=%lu max_ms=%lu chunk_failed=%u block_failed=%u single_groups=%lu\n",
        (unsigned long)nblocks, (unsigned long)ram_st.calls, (unsigned long)ram_st.slow,
        (unsigned long)(ram_st.alloc_ns / 1000000ull), (unsigned long)(ram_st.max_ns / 1000000ull), chunk_failed, H_LOAD(&block_failed),
        (unsigned long)ram_st.single_groups);
    /* Before the KVA window: a first-time kernel KVA import makes the kernel grow its page tables from the same pool (a failure there is a kernel panic on the
     * PS5, not an errno), so the headroom must be known to exist first. */
    if (probe_headroom && LKL_TARGET_RAM_HEADROOM != 0 && !ram_donated && ram_headroom_probe() != 0) {
        diag_step = 5;
        diag_blocks_done = nblocks;
        goto fail;
    }
    resv_raw = HK(kva_alloc)(resv_size + RAM_KVA_ALIGN);
    if (resv_raw == 0) {
        diag_step = 4;
        diag_blocks_done = nblocks;
        goto fail;
    }
    resv_base = (resv_raw + RAM_KVA_ALIGN - 1) & ~(RAM_KVA_ALIGN - 1);
    if (xferbuf == NULL && (xferbuf = host_kmalloc(LKL_HOST_GPU_XFER_BYTES, 0)) == NULL) {
        diag_step = 1;
        goto fail;
    }
    return 0;
fail:
    host_log_printf("lkl-host: shmem_init(%lu) failed step=%u (1 frames 2 bitmap 3 page_block_alloc 4 kva_alloc 5 headroom) blocks_done=%lu/%lu kva=%lu\n",
        (unsigned long)ram_size, diag_step, (unsigned long)diag_blocks_done, (unsigned long)nblocks, (unsigned long)resv_size);
    ram_failed = 1;
    lkl_host_mem_release();
    ram_failed = 1;
    return -1;
}

/*
 * shmem_init(size) is called by Linux from inside lkl_start_kernel (bootmem_init) and cannot report failure: running out of memory there kills the
 * half-started kernel (shmem_mmap NULL -> BUG_ON -> DEAD).  BOOT therefore reserves the RAM itself BEFORE lkl_start_kernel (lkl_host_ram_reserve, a clean
 * ENOMEM with the core back in its pre-BOOT state); the later shmem_init finds the same frames in place and only checks the size.
 */
void
host_op_shmem_init(unsigned long size)
{
    u64 want = ((u64)size + BLOCK_SZ - 1) & ~(BLOCK_SZ - 1);

    if (lkl_ram_present() || resv_base != 0) {
        if (ram_size != want) {             /* reserved for another size: refuse (shmem_mmap fails) rather than hand out the wrong RAM */
            host_log_printf("lkl-host: shmem_init(%lu) refused: %lu bytes were reserved\n", (unsigned long)want, (unsigned long)ram_size);
            ram_failed = 1;
        }
        return;                             /* already reserved (BOOT) or a second call without release: keep the first */
    }
    (void)ram_alloc(size, 0);
}

int
lkl_host_ram_reserve(lkl_u64 bytes)
{
    if (host_cold())
        return LKL_ENXIO;
    if (lkl_ram_present() || resv_base != 0)
        return LKL_EBUSY;
    return ram_alloc((unsigned long)bytes, 1) == 0 ? 0 : LKL_ENOMEM;     /* BOOT: with the headroom probe (shmem_init, Linux's own late request, has none) */
}

/* Linux's vmalloc window start when RAM is the DMAP (the window is then its own KVA reservation); 0 = use the kernel's formula (RAM end + 8 MiB). */
unsigned long
host_op_vmalloc_base(unsigned long ram_end)
{
    (void)ram_end;
    if (!LKL_TARGET_RAM_DONATION || ram_kva == 0 || resv_base == 0)
        return 0;
    return (unsigned long)resv_base;
}

void *
host_op_shmem_mmap(void *addr, unsigned long pg_off, unsigned long size, enum lkl_prot prot)
{
    u64 va = (u64)(unsigned long)addr;

    (void)prot;                             /* kernel mappings are always RW */
    if (ram_failed || !lkl_ram_present() || resv_base == 0) {
        host_log_printf("lkl-host: shmem_mmap without RAM (failed=%u frames=%u kva=%u size=%lx)\n", ram_failed,
            lkl_ram_present(), resv_base != 0, size);
        return NULL;
    }
    if (!ram_mapped && pg_off == 0 && size == ram_size && LKL_TARGET_RAM_DONATION && ram_kva != 0) {
        ram_mapped = 1;                     /* the DMAP already maps it */
        return (void *)(unsigned long)ram_kva;
    }
    if (!ram_mapped && pg_off == 0 && size == ram_size) {
        if (map_frames(resv_base, 0, ram_size / PAGE_SZ) != 0) {
            host_log_printf("lkl-host: shmem_mmap: the donated RAM could not be mapped\n");
            return NULL;
        }
        ram_mapped = 1;
        return (void *)(unsigned long)resv_base;
    }
    if (!ram_mapped || (va & (PAGE_SZ - 1)) || (pg_off & (PAGE_SZ - 1)) || (size & (PAGE_SZ - 1)) ||
        va < resv_base + RAM_IN_RESV || va + size > resv_base + resv_size ||
        (u64)pg_off + size > ram_size) {
        host_log_printf("lkl-host: shmem_mmap refused addr=%lx pg_off=%lx size=%lx (ram_size=%lx mapped=%u resv=%lx+%lx)\n",
            (unsigned long)va, pg_off, size, (unsigned long)ram_size, ram_mapped, (unsigned long)resv_base, (unsigned long)resv_size);
        return NULL;
    }
    if (stale_bits != NULL && stale_pending(va, va + size) && stale_flush(va, va + size) != 0)
        __atomic_fetch_add(&kmap_st.forced, 1, __ATOMIC_RELAXED);          /* a pending page about to be mapped again: Linux flushes before it reuses an address, so this is a guest path that did not */
    if (map_frames(va, pg_off / PAGE_SZ, size / PAGE_SZ) != 0)
        return NULL;
    return addr;
}

int
host_op_munmap(void *addr, unsigned long size)
{
    u64 va = (u64)(unsigned long)addr;

    if (!ram_mapped || (va & (PAGE_SZ - 1)) || (size & (PAGE_SZ - 1)) ||
        va < resv_base + RAM_IN_RESV || va + size > resv_base + resv_size)
        return -1;
    qremove_range(va, size / PAGE_SZ);
    return 0;
}

/* munmap for the guest's kernel mappings (init_mm: vmalloc, vm_map_ram, per-CPU): the PTEs are cleared before this returns, the other CPUs may keep their cached translations until the guest's next
 * flush_tlb_kernel_range over the range (tlb_flush_kernel), which Linux makes before it reuses the address.  Same checks and result as munmap. */
int
host_op_munmap_lazy(void *addr, unsigned long size)
{
    u64 va = (u64)(unsigned long)addr;

    if (!ram_mapped || (va & (PAGE_SZ - 1)) || (size & (PAGE_SZ - 1)) ||
        va < resv_base + RAM_IN_RESV || va + size > resv_base + resv_size)
        return -1;
    qremove_range_lazy(va, size / PAGE_SZ);
    return 0;
}

/* flush_tlb_kernel_range(start, end): every CPU drops the translations of the pages of [start, end) that a lazy unmap left cached.  Pages outside the reservation, or none pending: no invalidation at all. */
void
host_op_tlb_flush_kernel(unsigned long start, unsigned long end)
{
    u64 lo = start, hi = end, t0, pages;

    if (stale_bits == NULL || resv_base == 0)
        return;
    __atomic_fetch_add(&kmap_st.flush_ops, 1, __ATOMIC_RELAXED);
    if (lo < resv_base)
        lo = resv_base;
    if (hi > resv_base + resv_size)
        hi = resv_base + resv_size;
    if (hi <= lo)
        return;
    lo &= ~(PAGE_SZ - 1);
    hi = (hi + PAGE_SZ - 1) & ~(PAGE_SZ - 1);
    t0 = host_op_time();
    pages = stale_flush(lo, hi);
    if (pages != 0) {
        __atomic_fetch_add(&kmap_st.flush_hits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&kmap_st.flush_pages, pages, __ATOMIC_RELAXED);
        __atomic_fetch_add(&kmap_st.flush_ns, host_op_time() - t0, __ATOMIC_RELAXED);
    }
}

void
lkl_host_kmap_stats(struct lkl_host_kmap_stats *out)
{
    out->lazy_pages = __atomic_load_n(&kmap_st.lazy_pages, __ATOMIC_RELAXED);
    out->flush_ops = __atomic_load_n(&kmap_st.flush_ops, __ATOMIC_RELAXED);
    out->flush_hits = __atomic_load_n(&kmap_st.flush_hits, __ATOMIC_RELAXED);
    out->flush_pages = __atomic_load_n(&kmap_st.flush_pages, __ATOMIC_RELAXED);
    out->flush_ext = __atomic_load_n(&kmap_st.flush_ext, __ATOMIC_RELAXED);
    out->forced = __atomic_load_n(&kmap_st.forced, __ATOMIC_RELAXED);
    out->flush_ns = __atomic_load_n(&kmap_st.flush_ns, __ATOMIC_RELAXED);
}

int
lkl_host_mem_release(void)
{
    u64 i, run_start = 0, run_len = 0, npages;

    if (host_cold())
        return 0;
    if (LKL_TARGET_RAM_DONATION && ram_donated) {
        if (lkl_target_ram_quiesce() != 0)
            return LKL_EBUSY; /* retain every mapping, KVA and frame record */
    }
    if (LKL_TARGET_RAM_DONATION)
        lkl_target_ram_revoke();
#if LKL_TARGET_RAM_DONATION
    if (ram_donated && host_stack_arena_release() != 0)
        return LKL_EBUSY;
#endif
    if (ram_donated && lkl_target_ram_give_back() != 0)
        return LKL_EBUSY;

    if (resv_base != 0 && map_bits != NULL) {
        npages = resv_size / PAGE_SZ;
        for (i = 0; i <= npages; i++) {
            int on = i < npages && (map_bits[i / 64] >> (i % 64)) & 1;

            if (on) {
                if (run_len == 0)
                    run_start = i;
                run_len++;
            } else if (run_len != 0) {
                if (ram_donated)
                    lkl_target_ram_unmap(resv_base + run_start * PAGE_SZ, run_len * PAGE_SZ);
                else if (LKL_TARGET_KMAP)
                    lkl_target_kmap_unmap(resv_base + run_start * PAGE_SZ, run_len * PAGE_SZ);
                else
                    HK(pmap_qremove)(resv_base + run_start * PAGE_SZ, (int)run_len);
                run_len = 0;
            }
        }
    }
    if (resv_base != 0 && stale_bits != NULL)
        (void)stale_flush(resv_base, resv_base + resv_size);   /* lazily unmapped pages Linux had not flushed yet (its last vfree, no purge since): no CPU may keep an alias of a frame that goes back below */
    if (ram_donated)
        lkl_target_ram_unmap_done();                           /* only now: lkl_target_ram_unmap restored each leaf's saved PDE; kva_free below hands the range to Sony */
#if LKL_TARGET_RAM_DONATION
    if (devbuf_kva != 0) {      /* the devices are gone: their teardown precedes this */
        lkl_target_stack_unmap(devbuf_kva, DEVBUF_BYTES);
        HK(kva_free)(devbuf_kva, DEVBUF_BYTES);
        devbuf_kva = devbuf_used = 0;
    }
#endif
    if (xferbuf != NULL) {      /* the GPU device is gone too */
#if LKL_TARGET_RAM_DONATION
        if (xferbuf_kva != 0) {
            lkl_target_stack_unmap(xferbuf_kva, LKL_HOST_GPU_XFER_BYTES);
            HK(kva_free)(xferbuf_kva, LKL_HOST_GPU_XFER_BYTES);
            xferbuf_kva = 0;
        } else
#endif
        {
            host_kfree(xferbuf);
        }
        xferbuf = NULL;
    }
    if (lkl_ram_frame != NULL) {
        for (i = 0; i < lkl_ram_nframes; i += 4) {
            if (lkl_host_ram_group_single(i / 4)) {            /* four independent pages: each is freed on its own */
                u32 k;

                for (k = 0; k < 4; k++)
                    if (lkl_ram_frame[i + k].page != NULL)
                        HK(page_block_free)(lkl_ram_frame[i + k].page, 1);
            } else if (lkl_ram_frame[i].page != NULL) {
                HK(page_block_free)(lkl_ram_frame[i].page, BLOCK_SZ / PAGE_SZ);
            }
        }
        host_kfree(lkl_ram_frame);
        lkl_ram_frame = NULL;
    }
    if (grp_single != NULL) {
        host_kfree(grp_single);
        grp_single = NULL;
    }
    lkl_ram_linear_pa = 0;
    lkl_ram_nframes = 0;
    if (resv_raw != 0)
        HK(kva_free)(resv_raw, resv_size + RAM_KVA_ALIGN);
    if (ram_donated) {
        ram_donated_v = 0;
        ram_kva = 0;
    }
    if (map_bits != NULL) {
        host_kfree(map_bits);
        map_bits = NULL;
    }
    if (stale_bits != NULL) {
        host_kfree(stale_bits);
        stale_bits = NULL;
    }
    if (stale_lock != NULL) {
        lkl_host_hlock_free(stale_lock);
        stale_lock = NULL;
    }
    resv_raw = resv_base = resv_size = ram_size = 0;
    ram_mapped = 0;
    ram_failed = 0;
    return 0;
}

/*
 * One 16 KiB group of four 4 KiB pages for the kernel stacks (host_stack.c): the same fallback ladder as RAM, without the 1 MiB step.  A contiguous,
 * aligned 16 KiB block when the native allocator has one; else (fragmented memory, or after a block request failed and singles worked once in this BOOT)
 * four independent 4 KiB pages.  A stack is mapped into one KVA window page by page, so it never needs physical contiguity.  pg[i] = vm_page of page i; *single = 1 when
 * the pages are independent (host_group_free then releases them one by one).  0, or -1 with nothing allocated.
 */
int
host_group_alloc(lki_ptr pg[4], int *single)
{
    u32 i;

    if (!H_LOAD(&block_failed)) {
        lki_ptr m = HK(page_block_alloc)(BLOCK_SZ / PAGE_SZ, BLOCK_SZ);

        if (m != NULL) {
            u64 pa = *(u64 *)((char *)m + host_kabi->vm_page_phys_addr);

            pg[0] = m;
            for (i = 1; i < BLOCK_SZ / PAGE_SZ; i++)
                pg[i] = HK(PHYS_TO_VM_PAGE)(pa + (u64)i * PAGE_SZ);
            *single = 0;
            return 0;
        }
    }
    for (i = 0; i < BLOCK_SZ / PAGE_SZ; i++) {
        pg[i] = HK(page_block_alloc)(1, PAGE_SZ);
        if (pg[i] == NULL) {
            while (i-- != 0)
                HK(page_block_free)(pg[i], 1);
            return -1;                              /* (a host that refuses single pages keeps trying blocks: no sticky flag) */
        }
    }
    H_STORE(&block_failed, 1);                      /* singles work here and no block was to be had: stop paying for failing block requests this BOOT */
    *single = 1;
    return 0;
}

void
host_group_free(lki_ptr pg[4], int single)
{
    u32 i;

    if (!single) {
        HK(page_block_free)(pg[0], BLOCK_SZ / PAGE_SZ);
        return;
    }
    for (i = 0; i < BLOCK_SZ / PAGE_SZ; i++)
        HK(page_block_free)(pg[i], 1);
}

int
lkl_host_ram_group_single(unsigned long group)
{
    return grp_single != NULL && (grp_single[group / 64] >> (group % 64) & 1ul) != 0;
}

void
host_mem_fini(void)
{
    lkl_host_mem_release();
}

unsigned long
lkl_host_ram_base(void)
{
    /* Where RAM byte 0 is addressable: the DMAP address when RAM is the DMAP (donated + DMAP view: shmem_mmap returned ram_kva, resv_base is then only
     * Linux's vmalloc window), else the start of the KVA reservation.  Every guest address a device or the frame reader checks against
     * [base, base + size) (dev_virtio guest_range_ok, the scanout, FRAME_READ) lives there: with the window base every virtqueue of a DMAP guest was refused
     * (queue_enable -> ready 0, the doorbell silently ignored), g23: virtio-gpu capset timeout and the root disk never read. */
    if (!ram_mapped)
        return 0;
    return (unsigned long)(LKL_TARGET_RAM_DONATION && ram_kva != 0 ? ram_kva : resv_base);
}

unsigned long
lkl_host_ram_size(void)
{
    return (unsigned long)ram_size;
}

void *
host_op_mem_alloc(unsigned long size)
{
    return host_obj_alloc(size, HOST_OBJ_MEM, 0);
}

void
host_op_mem_free(void *p)
{
    /* LKL's free_mem() (halt) passes _memory_start, the shmem_mmap() base, to mem_free() when page_free is not
     * provided.  That is the RAM window, not a registered allocation: it is released by lkl_host_mem_release()
     * after every user (devices, kthreads) is gone. */
    if (p == NULL || (resv_base != 0 && (u64)(unsigned long)p == resv_base) || (ram_kva != 0 && (u64)(unsigned long)p == ram_kva))
        return;                             /* ram_kva: RAM addressed through the DMAP (LKL_TARGET_RAM_DONATION): shmem_mmap returned it as _memory_start, it is not a heap object either */
    host_obj_free(p);
}
