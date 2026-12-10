/*
 * ps5_ram_selftest.c - see ps5_ram_selftest.h.  Position independent, no libc.
 */
#include "ps5_ram_selftest.h"
#include "ps5_ram.h"
#include "ps5_ptpool.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_adapt.h"
#include "ps5_fw.h"
#include "lkl_host.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern struct lkl_kimports lkl_core_imports;

#define DONOR_VA       0x00003f0010000000ull        /* PML4 slot 126, away from the other self-tests; verified unmapped first */
#define DONOR_VA2      0x00003f0090000000ull        /* the 2 MiB aligned block of the stage 2 test */
#define CHUNK_PAGES    256u                         /* 4 KiB pages per page_block_alloc call: 1 MiB */
#define CHUNK_BYTES    (1ull << 20)
#define MAX_CHUNKS     512u
#define MAGIC          0x5053524d44415441ull        /* "PSRMDATA" */
#define TEST_CHUNKS    8u
#define SELF_FRAMES    ((TEST_CHUNKS * CHUNK_BYTES + (2ull << 20)) / 4096)

typedef ps5_u64 __attribute__((may_alias)) u64a;

static unsigned checks, failed_first;

#define CHECK(c, what) \
    do { \
        checks++; \
        if (!(c)) { \
            if (!failed_first) \
                failed_first = checks; \
            lkl_printf("ps5: ramtest FAIL #%u %s\n", checks, what); \
        } \
    } while (0)

static struct {
    void *pmap;
    void *chunk[MAX_CHUNKS];
    ps5_u64 chunk_pa[MAX_CHUNKS];
    unsigned nchunks;
    void *big;                                       /* the 2 MiB aligned block (stage 2) */
    ps5_u64 big_pa;
    int active;
} D;

static struct lkl_ram_frame frames[SELF_FRAMES];

static ps5_u64 rd(const volatile ps5_u64 *p)
{
    return *p;
}

/* Is the first group at va mapped?  (An emptied page-table path stays behind after a removal: only a nonzero PTE counts.) */
static int va_busy(void *pmap, ps5_u64 va)
{
    volatile ps5_u64 *g = ps5_pte_locate(pmap, va);

    return g != 0 && (rd(&g[0]) | rd(&g[1]) | rd(&g[2]) | rd(&g[3])) != 0;
}

static void *desc_of(void *first, unsigned k)
{
    return (char *)first + (ps5_u64)k * ps5_fw(PS5_FW_KABI_SIZE_VM_PAGE);
}

static int resolve_pmap(void *td, ps5_u32 p_vmspace, ps5_u32 vm_pmap, void **pmap_out)
{
    ps5_u64 proc = rd((const volatile ps5_u64 *)((char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC))), vm;
    char *pmap;

    if (!PS5_KPTR_OK(proc))
        return PS5_MEMSELF_NOPMAP;
    vm = rd((const volatile ps5_u64 *)(proc + p_vmspace));
    if (!PS5_KPTR_OK(vm))
        return PS5_MEMSELF_NOPMAP;
    pmap = (char *)(unsigned long)(vm + vm_pmap);
    if (!PS5_KPTR_OK(rd((const volatile ps5_u64 *)(pmap + PS5_PMAP_PML4))))
        return PS5_MEMSELF_NOPMAP;
    *pmap_out = pmap;
    return PS5_MEMSELF_OK;
}

/* Map the block `first` (ngroups descriptors) at va in the donor pmap, group by group.  0, or the groups entered before the failure (+1) so the caller can unwind. */
static int enter_block(void *pmap, ps5_u64 va, void *first, unsigned ngroups)
{
    unsigned k;

    for (k = 0; k < ngroups; k++)
        if (ps5_mm_enter(pmap, va + (ps5_u64)k * PS5_GROUP_BYTES, desc_of(first, k), PS5_ACC_R | PS5_ACC_W, 0) != 0)
            return (int)k + 1;
    return 0;
}

static void donor_free(void)
{
    unsigned i;

    if (!D.active)
        return;
    for (i = 0; i < D.nchunks; i++) {
        (void)ps5_mm_remove(D.pmap, DONOR_VA + (ps5_u64)i * CHUNK_BYTES, DONOR_VA + (ps5_u64)(i + 1) * CHUNK_BYTES);
        ps5_ki_page_block_free(D.chunk[i], CHUNK_PAGES);
    }
    if (D.big != 0) {
        (void)ps5_mm_remove(D.pmap, DONOR_VA2, DONOR_VA2 + (2ull << 20));
        ps5_ki_page_block_free(D.big, 512);
    }
    D.nchunks = 0;
    D.big = 0;
    D.active = 0;
}

/* nchunks 1 MiB chunks at DONOR_VA, optionally the 2 MiB block at DONOR_VA2.  0 = PS5_MEMSELF_OK, else a PS5_MEMSELF_* code (everything undone). */
static ps5_u32 donor_build(void *pmap, unsigned nchunks, int want_big)
{
    unsigned i;

    if (D.active || nchunks == 0 || nchunks > MAX_CHUNKS)
        return PS5_MEMSELF_ALLOC;
    if (va_busy(pmap, DONOR_VA) || va_busy(pmap, DONOR_VA2))
        return PS5_MEMSELF_COLLIDE;
    D.pmap = pmap;
    D.nchunks = 0;
    D.big = 0;
    D.active = 1;
    for (i = 0; i < nchunks; i++) {
        void *c = ps5_ki_page_block_alloc(CHUNK_PAGES, PS5_GROUP_BYTES);

        if (c == 0) {
            lkl_printf("ps5: ramtest: allocator refused chunk %u of %u (MiB)\n", i, nchunks);
            donor_free();
            return PS5_MEMSELF_ALLOC;
        }
        D.chunk[i] = c;
        D.chunk_pa[i] = rd((const volatile ps5_u64 *)((char *)c + ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR)));
        D.nchunks = i + 1;
        if (ps5_ptpool_check(pmap, DONOR_VA + (ps5_u64)i * CHUNK_BYTES, CHUNK_BYTES, 0) != 0) {
            donor_free();
            return PS5_MEMSELF_ENTER;
        }
        if (enter_block(pmap, DONOR_VA + (ps5_u64)i * CHUNK_BYTES, c, CHUNK_PAGES / 4) != 0) {
            donor_free();
            return PS5_MEMSELF_ENTER;
        }
    }
    if (want_big) {
        void *b = ps5_ki_page_block_alloc(512, 2ull << 20);

        if (b != 0 && (rd((const volatile ps5_u64 *)((char *)b + ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR))) & ((2ull << 20) - 1)) == 0) {
            D.big = b;
            D.big_pa = rd((const volatile ps5_u64 *)((char *)b + ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR)));
            if (enter_block(pmap, DONOR_VA2, b, 128) != 0) {
                donor_free();
                return PS5_MEMSELF_ENTER;
            }
        } else if (b != 0) {
            ps5_ki_page_block_free(b, 512);
        }
        if (D.big == 0)
            lkl_printf("ps5: ramtest: no 2 MiB aligned block from the allocator: the large-leaf arena path is not exercised in this run\n");
    }
    return PS5_MEMSELF_OK;
}

/* The ordered donation extents of the donor: the 1 MiB chunks, then the 2 MiB block. */
static unsigned donor_extents(struct ps5_ram_extent *x)
{
    unsigned n = 0;

    x[n].va = DONOR_VA;
    x[n].len = (ps5_u64)D.nchunks * CHUNK_BYTES;
    x[n].sdk_offset = 0;
    x[n].sdk_valid = 0; /* kernel-allocator test frames have no SDK direct-memory offset */
    n++;
    if (D.big != 0) {
        x[n].va = DONOR_VA2;
        x[n].len = 2ull << 20;
        x[n].sdk_offset = 0;
        x[n].sdk_valid = 0;
        n++;
    }
    return n;
}

ps5_u32 ps5_ram_selftest(void *td, ps5_u32 p_vmspace, ps5_u32 vm_pmap)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    struct ps5_ram_extent x[2];
    struct ps5_ram_stats st;
    const struct ps5_ram_run *runs;
    void *pmap = 0, *kp = r->kernel_pmap;
    ps5_u64 total = 0, expect, kraw, base, bad = 0;
    unsigned n, i, nruns = 0;
    int e;
    ps5_u32 rc;

    checks = 0;
    failed_first = 0;
    rc = resolve_pmap(td, p_vmspace, vm_pmap, &pmap);
    if (rc != PS5_MEMSELF_OK)
        return rc;
    /* 1: the kernel pmap object the physical-range mapper is given */
    kraw = rd((const volatile ps5_u64 *)((char *)kp + PS5_PMAP_PML4));
    lkl_printf("ps5: ramtest kernel_pmap=%llx type=%x pml4=%llx lock=%llx\n", (ps5_u64)(unsigned long)kp, *(const volatile ps5_u32 *)((char *)kp + 0x48), kraw,
               rd((const volatile ps5_u64 *)((char *)kp + PS5_PMAP_LOCK_WORD)));
    CHECK(PS5_KPTR_OK(kraw) && *(const volatile ps5_u32 *)((char *)kp + 0x48) == 0, "kernel_pmap: canonical pml4 pointer, native x86 pmap type");
    if (failed_first)
        return PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16);
    {   /* 1b: the page-table pool guard (ps5_ptpool.c): the pool struct as surveyed, a refusal that does not panic */
        struct ps5_ptpool pp;
        const int pr = ps5_ptpool_read(&pp);

        lkl_printf("ps5: ramtest ptpool: read rc %d capacity=%u free=%u%s floor=%u\n", pr, pp.capacity, pp.free, pp.unsure ? " (partial: list not as surveyed)" : "", (unsigned)PS5_PTPOOL_FLOOR);
        if (pr == 0) {
            CHECK(pp.capacity != 0 && pp.free <= pp.capacity && !pp.unsure, "ptpool: struct readable, free list inside the node array");
            CHECK(pp.free == 0 || ps5_ptpool_allow(pp.free) == 12, "ptpool: a request that would leave less than the floor is refused (an errno, not a panic)");
            CHECK(pp.free <= PS5_PTPOOL_FLOOR + 1 || ps5_ptpool_allow(1) == 0, "ptpool: a one-page request is allowed while the pool has room");
        }
    }

    /* 2: the donor */
    rc = donor_build(pmap, TEST_CHUNKS, 1);
    if (rc != PS5_MEMSELF_OK)
        return rc;
    n = donor_extents(x);
    expect = (ps5_u64)D.nchunks * CHUNK_BYTES + (D.big != 0 ? 2ull << 20 : 0);

    /* 3: the donation: the walk accepts plain, writable, write-back, unmanaged 4 KiB-PTE groups; the kernel's page allocator memory is accepted only with the test flag */
    e = ps5_ram_donate(pmap, x, n, 0, &total);
    CHECK(e == 1, "the same pages are refused without the test flag (they are kernel-allocator memory)");
    e = ps5_ram_donate(pmap, x, n, PS5_RAM_F_OWN_PAGES, &total);
    CHECK(e == 0 && total == expect, "donation accepted");
    runs = ps5_ram_runs(&nruns);
    for (i = 0; i < nruns; i++)
        lkl_printf("ps5: ramtest run %u: pa=%llx bytes=%llx\n", i, runs[i].pa, runs[i].bytes);
    CHECK(nruns >= 1 && nruns <= D.nchunks + 1, "run table");
    CHECK(lkl_target_ram_have((unsigned long)expect) && !lkl_target_ram_have((unsigned long)expect + 16384), "have() covers exactly what was donated");
    e = ps5_ram_donate(pmap, x, n, PS5_RAM_F_OWN_PAGES, &total);
    CHECK(e == 17, "a second donation of the same pages is an overlap");

    /* 4: take: the frame table lists the donated physical frames in order, no vm_page */
    CHECK(lkl_target_ram_take((unsigned long)expect, frames, (unsigned long)(expect / 4096)) == 0, "take");
    for (i = 0; i < D.nchunks; i++) {
        unsigned j;

        for (j = 0; j < CHUNK_PAGES; j++)
            if (frames[(ps5_u64)i * CHUNK_PAGES + j].pa != D.chunk_pa[i] + (ps5_u64)j * 4096 || frames[(ps5_u64)i * CHUNK_PAGES + j].page != 0)
                bad++;
    }
    if (D.big != 0)
        for (i = 0; i < 512; i++)
            if (frames[(ps5_u64)D.nchunks * CHUNK_PAGES + i].pa != D.big_pa + (ps5_u64)i * 4096)
                bad++;
    CHECK(bad == 0, "frame table = the donated physical frames");
    CHECK(!lkl_target_ram_have(16384) && ps5_ram_return() == 16, "RAM taken: not available, not returnable");

    /* 5: the arena: physical-range mapper into kva_alloc'ed kernel VA (2 MiB aligned base), data checked both ways through the DMAP */
    kraw = lkl_core_imports.kva_alloc(expect + (2ull << 20));
    CHECK(kraw != 0, "kva_alloc");
    if (kraw != 0) {
        base = (kraw + (2ull << 20) - 1) & ~((2ull << 20) - 1);
        e = lkl_target_ram_map(base, 0, expect);
        CHECK(e == 0, "arena map");
        if (e == 0) {
            ps5_u64 g;

            bad = 0;
            for (g = 0; g < expect / PS5_GROUP_BYTES; g++) {
                const ps5_u64 off16 = g * PS5_GROUP_BYTES;
                const ps5_u64 pa = frames[off16 / 4096].pa;

                *(volatile u64a *)(base + off16) = MAGIC ^ g;
                if (*(volatile u64a *)r->dmap(pa) != (MAGIC ^ g))
                    bad++;
                *(volatile u64a *)((char *)r->dmap(pa) + 8) = ~(MAGIC ^ g);
                if (*(volatile u64a *)(base + off16 + 8) != ~(MAGIC ^ g))
                    bad++;
            }
            CHECK(bad == 0, "data written through the arena is the data in the physical frame, and back");
            lkl_printf("ps5: ramtest arena base=%llx bytes=%llx groups=%llu mismatches=%llu\n", base, expect, expect / PS5_GROUP_BYTES, bad);
            lkl_target_ram_unmap(base, expect);
        }
        lkl_core_imports.kva_free(kraw, expect + (2ull << 20));
    }
    e = lkl_target_ram_give_back();
    CHECK(e == 0, "give_back requires no GPU loans");
    if (e != 0)
        return PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16);
    CHECK(ps5_ram_return() == 0, "return after give_back");
    ps5_ram_stats_get(&st);
    CHECK(st.nruns == 0 && st.total == 0 && st.taken == 0, "table empty");
    donor_free();
    lkl_printf("ps5: ramtest done: %u checks, first failure #%u (maps=%u unmaps=%u)\n", checks, failed_first, st.maps, st.unmaps);
    return failed_first ? (PS5_MEMSELF_CHECK | (failed_first << 8) | (checks << 16)) : (PS5_MEMSELF_OK | (checks << 16));
}

ps5_u32 ps5_ram_selfdonate(void *td, ps5_u32 p_vmspace, ps5_u32 vm_pmap, unsigned mib)
{
    struct ps5_ram_extent x[2];
    void *pmap = 0;
    ps5_u64 total = 0;
    ps5_u32 rc;
    int e;

    if (mib == 0 || mib > MAX_CHUNKS)
        return PS5_MEMSELF_ALLOC;
    rc = resolve_pmap(td, p_vmspace, vm_pmap, &pmap);
    if (rc != PS5_MEMSELF_OK)
        return rc;
    rc = donor_build(pmap, mib, 0);
    if (rc != PS5_MEMSELF_OK)
        return rc;
    (void)donor_extents(x);
    e = ps5_ram_donate(pmap, x, 1, PS5_RAM_F_OWN_PAGES, &total);
    if (e != 0 || total != (ps5_u64)mib * CHUNK_BYTES) {
        lkl_printf("ps5: selfdonate: donation errno %d total=%llx\n", e, total);
        donor_free();
        return PS5_MEMSELF_CHECK | (1u << 8);
    }
    lkl_printf("ps5: selfdonate: %u MiB donated from this process's own mapping, BOOT will take its RAM from it\n", mib);
    ps5_ram_set_donor_free(ps5_ram_selfdonate_end);          /* the process-exit handler returns the table after its HALT and then frees these pages */
    return PS5_MEMSELF_OK;
}

void ps5_ram_selfdonate_end(void)
{
    int e;

    if (!D.active)
        return;
    e = ps5_ram_return();
    lkl_printf("ps5: selfdonate end: return errno %d\n", e);
    if (e != 0)
        return;                                     /* a guest still holds the frames: the pages and their mappings stay (freeing them would hand the guest's RAM back to the kernel) */
    donor_free();
}
